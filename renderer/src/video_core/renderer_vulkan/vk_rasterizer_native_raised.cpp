// FIX-SGT-562: pictures of several samples behind a draw's colours, for graphics cards that cannot
// draw into a depth with more samples than its colours. GT7's PS4 Pro mode does that (2 samples of
// depth, 1 of colour): in the mirrors of a car seen from inside, for one. NVIDIA and AMD have an
// extension for it, Intel's Arc has none. There the pipeline takes the depth's samples for
// everything (vk_pipeline_cache_keys.cpp), and the game's pictures had one: not allowed in Vulkan,
// and an RTX 4070 without its extension lost the device in GT7's cockpit view (a write to address
// 0).
#include "video_core/host_shaders/fs_tri_vert.h"
#include "video_core/host_shaders/ms_image_blit_frag.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

namespace {
constexpr size_t MaxRaisedSets = 32;

bool Said(std::atomic<u32>& times) {
    return times.fetch_add(1, std::memory_order_relaxed) < 5;
}
} // namespace

vk::Pipeline NativeRenderer::RaisedSeed(vk::Format format, vk::SampleCountFlagBits samples) {
    auto& p = raised_pictures;
    for (const auto& seed : p.seeds) {
        if (seed.format == format && seed.samples == samples) {
            return *seed.pipeline;
        }
    }
    const vk::Device vk_device = r.instance.GetDevice();
    if (!p.layout) {
        const vk::DescriptorSetLayoutBinding binding{
            .binding = 0,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };
        auto [set_result, set_layout] = vk_device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = 1,
            .pBindings = &binding,
        });
        if (set_result != vk::Result::eSuccess) {
            return {};
        }
        auto [layout_result, layout] = vk_device.createPipelineLayoutUnique(
            {.setLayoutCount = 1, .pSetLayouts = &*set_layout});
        if (layout_result != vk::Result::eSuccess) {
            return {};
        }
        p.set_layout = std::move(set_layout);
        p.layout = std::move(layout);
    }
    const auto vertex = CompileSPV(FS_TRI_VERT, vk_device);
    const auto fragment = CompileSPV(MS_IMAGE_BLIT_FRAG, vk_device);
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex, .module = vertex, .pName = "main"},
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment, .module = fragment, .pName = "main"},
    };
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineInputAssemblyStateCreateInfo assembly{
        .topology = vk::PrimitiveTopology::eTriangleList};
    const vk::PipelineViewportStateCreateInfo viewports{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo raster{.polygonMode = vk::PolygonMode::eFill,
                                                          .cullMode = vk::CullModeFlagBits::eNone,
                                                          .lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo multisampling{.rasterizationSamples = samples};
    const vk::PipelineColorBlendAttachmentState blend{
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA};
    const vk::PipelineColorBlendStateCreateInfo blending{.attachmentCount = 1,
                                                         .pAttachments = &blend};
    const std::array dynamic{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo dynamics{.dynamicStateCount = u32(dynamic.size()),
                                                      .pDynamicStates = dynamic.data()};
    const vk::PipelineRenderingCreateInfo rendering{.colorAttachmentCount = 1,
                                                    .pColorAttachmentFormats = &format};
    auto [result, pipeline] =
        vk_device.createGraphicsPipelineUnique({}, vk::GraphicsPipelineCreateInfo{
                                                       .pNext = &rendering,
                                                       .stageCount = u32(stages.size()),
                                                       .pStages = stages.data(),
                                                       .pVertexInputState = &vertex_input,
                                                       .pInputAssemblyState = &assembly,
                                                       .pViewportState = &viewports,
                                                       .pRasterizationState = &raster,
                                                       .pMultisampleState = &multisampling,
                                                       .pColorBlendState = &blending,
                                                       .pDynamicState = &dynamics,
                                                       .layout = *p.layout,
                                                   });
    vk_device.destroyShaderModule(vertex);
    vk_device.destroyShaderModule(fragment);
    if (result != vk::Result::eSuccess) {
        return {};
    }
    return *p.seeds.emplace_back(format, samples, std::move(pipeline)).pipeline;
}

u16 NativeRenderer::RaisedSetFor(const std::array<vk::Format, 8>& formats, u32 width, u32 height,
                                 u32 samples) {
    auto& sets = raised_pictures.sets;
    for (size_t i = 0; i < sets.size(); ++i) {
        const auto& set = sets[i];
        if (set.formats == formats && set.width == width && set.height == height &&
            set.samples == samples) {
            return u16(i + 1);
        }
    }
    if (sets.size() == MaxRaisedSets) {
        return 0;
    }
    const vk::Device vk_device = r.instance.GetDevice();
    const auto count = static_cast<vk::SampleCountFlagBits>(samples);
    RaisedPictures::Set set{
        .formats = formats, .width = width, .height = height, .samples = samples};
    for (size_t i = 0; i < formats.size(); ++i) {
        const vk::Format format = formats[i];
        if (format == vk::Format::eUndefined) {
            continue;
        }
        constexpr vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eColorAttachment;
        const auto answer = r.instance.GetPhysicalDevice().getImageFormatProperties(
            format, vk::ImageType::e2D, vk::ImageTiling::eOptimal, usage, {});
        if (answer.result != vk::Result::eSuccess || !(answer.value.sampleCounts & count) ||
            !RaisedSeed(format, count)) {
            return 0;
        }
        const vk::ImageCreateInfo image_ci{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent{width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = count,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = usage,
            .initialLayout = vk::ImageLayout::eUndefined,
        };
        Native::Rhi::ImageDesc desc{};
        desc.format = Native::Rhi::FormatFromVk(static_cast<u32>(format));
        desc.width = width;
        desc.height = height;
        desc.samples = samples;
        desc.usage = Native::Rhi::ImageUsageColorTarget;
        desc.name = "colour with the depth's samples";
        desc.render_target = true; // FIX-SGT-542
        set.images[i] = Native::Rhi::CreateVulkanImage(
            *device, static_cast<const VkImageCreateInfo&>(image_ci), desc);
        if (!set.images[i]) {
            return 0;
        }
        auto [result, view] = vk_device.createImageViewUnique({
            .image = vk::Image{Handle<VkImage_T>(set.images[i]->NativeHandle())},
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        });
        if (result != vk::Result::eSuccess) {
            return 0;
        }
        set.views[i] = std::move(view);
    }
    sets.push_back(std::move(set));
    LOG_WARNING(Render_Vulkan,
                "FIX-SGT-562: colours of {}x{} with the depth's {} samples (set {}, frame {})",
                width, height, samples, sets.size(), frame);
    return u16(sets.size());
}

[[gnu::noinline]] u16 NativeRenderer::PrepareRaised(Targets& targets,
                                                    const GraphicsPipeline& pipeline) {
    auto& state = targets.state;
    state.raised = 0;
    const u32 samples = pipeline.GetGraphicsKey().num_samples;
    // The pipeline decides, as with the wet road's mirror: it draws the depth's samples, and a
    // colour has fewer.
    if (samples <= 1 || !targets.depth || !targets.depth->image ||
        targets.depth->image->Desc().samples != samples) {
        return 0;
    }
    std::array<vk::Format, 8> formats{};
    bool any = false, can = state.num_layers == 1;
    for (u32 i = 0; i < state.num_color_attachments; ++i) {
        const auto* const color = targets.colors[i];
        if (!color || !color->image || !state.color_attachments[i].image_view ||
            color->image->Desc().samples == samples) {
            continue;
        }
        any = true;
        formats[i] = targets.color_formats[i];
        can &= color->image->Desc().samples == 1 && formats[i] != vk::Format::eUndefined &&
               vk::componentNumericFormat(formats[i], 0) != std::string_view{"UINT"} &&
               vk::componentNumericFormat(formats[i], 0) != std::string_view{"SINT"};
    }
    if (!any) {
        return 0;
    }
    const u16 id = can ? RaisedSetFor(formats, state.width, state.height, samples) : u16{0};
    if (id == 0) {
        // Such a draw may cost the device: its depth is drawn, its colours are not.
        static std::atomic<u32> logged{};
        if (Said(logged)) {
            LOG_ERROR(
                Render_Vulkan,
                "FIX-SGT-562: colours of {}x{}, {} layers, first of {}, cannot have the depth's {} "
                "samples: not drawn",
                state.width, state.height, state.num_layers, vk::to_string(formats[0]), samples);
        }
        for (u32 i = 0; i < state.num_color_attachments; ++i) {
            state.color_attachments[i].image_view = nullptr;
        }
        return 0;
    }
    state.raised = id;
    const u16 smooth = u16(samples | RaisedFlag);
    state.smooth = smooth;
    // In the pass that is open they hold what it has drawn; before a new one, what the game's
    // pictures hold.
    Stream& s = Begin();
    if (s.rendering && s.render == state) {
        return smooth;
    }
    GlobalBarrier(); // whatever wrote the game's pictures; also ends the open pass
    device->RecordPendingImageInit(*s.list);
    auto& p = raised_pictures;
    const auto& set = p.sets[id - 1];
    bool seeded = false;
    for (u32 i = 0; i < state.num_color_attachments; ++i) {
        const auto& cb = state.color_attachments[i];
        if (!set.views[i] || cb.is_clear) {
            continue;
        }
        const vk::RenderingAttachmentInfo color{
            .imageView = *set.views[i],
            .imageLayout = vk::ImageLayout::eGeneral,
            .loadOp = vk::AttachmentLoadOp::eDontCare,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        const vk::Rect2D area{{0, 0}, {state.width, state.height}};
        s.cmd.beginRendering(vk::RenderingInfo{.renderArea = area,
                                               .layerCount = 1,
                                               .colorAttachmentCount = 1,
                                               .pColorAttachments = &color});
        s.cmd.bindPipeline(vk::PipelineBindPoint::eGraphics,
                           RaisedSeed(formats[i], vk::SampleCountFlagBits(samples)));
        s.cmd.setViewport(
            0, vk::Viewport{0.0f, 0.0f, float(state.width), float(state.height), 0.0f, 1.0f});
        s.cmd.setScissor(0, area);
        const vk::DescriptorImageInfo image{.imageView = cb.image_view,
                                            .imageLayout = vk::ImageLayout::eGeneral};
        s.cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *p.layout, 0,
                                   vk::WriteDescriptorSet{
                                       .dstBinding = 0,
                                       .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eSampledImage,
                                       .pImageInfo = &image,
                                   });
        s.cmd.draw(3, 1, 0, 0);
        s.cmd.endRendering();
        seeded = true;
    }
    if (seeded) {
        GlobalBarrier();
        // They bound a pipeline and a set of their own.
        s.dynamic.Invalidate();
        s.pipelines.Invalidate();
        s.so_known = false;
        s.vertex_state_known = false;
    }
    return smooth;
}

void NativeRenderer::AttachRaised(const RenderState& state,
                                  std::span<vk::RenderingAttachmentInfo> colors) noexcept {
    const auto& set = raised_pictures.sets[state.raised - 1];
    for (size_t i = 0; i < colors.size(); ++i) {
        if (!set.views[i] || !colors[i].imageView) {
            continue;
        }
        colors[i].resolveMode = vk::ResolveModeFlagBits::eAverage;
        colors[i].resolveImageView = colors[i].imageView;
        colors[i].resolveImageLayout = colors[i].imageLayout;
        colors[i].imageView = *set.views[i];
        colors[i].imageLayout = vk::ImageLayout::eGeneral;
    }
}

} // namespace Vulkan
