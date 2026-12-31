// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef RYGT_OPENXR

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <span>
#include <utility>

#include "ryty_gpu/ryty_vr_ab.h"
#include "ryty_gpu/ryty_vr_fill.h"
#include "video_core/host_shaders/vr_blend_move_comp.h"
#include "video_core/host_shaders/vr_blend_show_comp.h"
#include "video_core/host_shaders/vr_fill_keep_comp.h"
#include "video_core/host_shaders/vr_fill_move_comp.h"
#include "video_core/host_shaders/vr_fill_show_comp.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan::RytyVr::Fill {
namespace {

struct Program {
    vk::DescriptorSetLayout sets;
    vk::PipelineLayout layout;
    vk::Pipeline pipeline;
};
constexpr auto kSampled = vk::DescriptorType::eSampledImage, kGathered = vk::DescriptorType::eCombinedImageSampler, kStored = vk::DescriptorType::eStorageImage;

bool Make(vk::Device device, Program& program, std::span<const u32> code, std::span<const vk::DescriptorType> types, u32 push) {
    static const vk::Sampler nearest = device.createSampler({.addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge, .addressModeW = vk::SamplerAddressMode::eClampToEdge}).value;
    std::array<vk::DescriptorSetLayoutBinding, 12> bindings;
    for (u32 i = 0; i < types.size(); ++i) bindings[i] = {i, types[i], 1, vk::ShaderStageFlagBits::eCompute, types[i] == kGathered ? &nearest : nullptr};
    const vk::DescriptorSetLayoutCreateInfo set_info{.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = static_cast<u32>(types.size()), .pBindings = bindings.data()};
    const vk::ShaderModule module = CompileSPV(code, device);
    if (module && device.createDescriptorSetLayout(&set_info, nullptr, &program.sets) == vk::Result::eSuccess) {
        const vk::PushConstantRange range{vk::ShaderStageFlagBits::eCompute, 0, push};
        const vk::PipelineLayoutCreateInfo layout_info{.setLayoutCount = 1, .pSetLayouts = &program.sets, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
        if (device.createPipelineLayout(&layout_info, nullptr, &program.layout) == vk::Result::eSuccess) {
            const vk::ComputePipelineCreateInfo info{.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = program.layout};
            (void)device.createComputePipelines({}, 1, &info, nullptr, &program.pipeline);
        }
    }
    device.destroyShaderModule(module);
    if (!program.pipeline) std::fprintf(stderr, "[vr] PERF-GT7-930: a program for made-up pictures could not be built\n");
    return bool(program.pipeline);
}

void Drop(VmaAllocator allocator, vk::Device device, Image& image) {
    if (image.view) device.destroyImageView(vk::ImageView{image.view});
    if (image.image) vmaDestroyImage(allocator, image.image, image.memory);
    image = {};
}
bool Make(VmaAllocator allocator, vk::Device device, Image& image, u32 side, VkFormat format, VkImageUsageFlags more = 0) {
    const VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                 .imageType = VK_IMAGE_TYPE_2D,
                                 .format = format,
                                 .extent = {side, side, 1},
                                 .mipLevels = 1,
                                 .arrayLayers = 2,
                                 .samples = VK_SAMPLE_COUNT_1_BIT,
                                 .tiling = VK_IMAGE_TILING_OPTIMAL,
                                 .usage = VK_IMAGE_USAGE_STORAGE_BIT | more};
    const VmaAllocationCreateInfo own{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .priority = Vulkan::TargetMemoryPriority};
    if (vmaCreateImage(allocator, &info, &own, &image.image, &image.memory, nullptr) != VK_SUCCESS) {
        image = {};
        return false;
    }
    const auto [result, view] = device.createImageView({.image = vk::Image{image.image},
                                                        .viewType = vk::ImageViewType::e2DArray,
                                                        .format = static_cast<vk::Format>(format),
                                                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 2}});
    if (result != vk::Result::eSuccess) {
        Drop(allocator, device, image);
        return false;
    }
    image.view = view;
    return true;
}

void Bind(vk::CommandBuffer commands, const Program& program, std::span<const vk::DescriptorType> types, std::span<const VkImageView> views, const void* push, u32 bytes) {
    std::array<vk::DescriptorImageInfo, 12> images;
    std::array<vk::WriteDescriptorSet, 12> writes;
    for (u32 i = 0; i < views.size(); ++i) {
        images[i] = {.imageView = vk::ImageView{views[i]}, .imageLayout = vk::ImageLayout::eGeneral};
        writes[i] = {.dstBinding = i, .descriptorCount = 1, .descriptorType = types[i], .pImageInfo = &images[i]};
    }
    commands.bindPipeline(vk::PipelineBindPoint::eCompute, program.pipeline);
    commands.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, program.layout, 0, static_cast<u32>(views.size()), writes.data());
    commands.pushConstants(program.layout, vk::ShaderStageFlagBits::eCompute, 0, bytes, push);
}
void ToWrite(vk::CommandBuffer commands, std::span<const VkImage> images) { // what they held is gone
    std::array<vk::ImageMemoryBarrier2, 4> barriers;
    for (size_t i = 0; i < images.size(); ++i) {
        barriers[i] = {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                       .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eAllTransfer,
                       .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite | vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eTransferWrite,
                       .oldLayout = vk::ImageLayout::eUndefined,
                       .newLayout = vk::ImageLayout::eGeneral,
                       .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                       .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                       .image = vk::Image{images[i]},
                       .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 2}};
    }
    commands.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = static_cast<u32>(images.size()), .pImageMemoryBarriers = barriers.data()});
}
void ThenRead(vk::CommandBuffer commands) {
    const vk::MemoryBarrier2 all{.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eAllTransfer,
                                 .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite | vk::AccessFlagBits2::eTransferWrite,
                                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eAllTransfer,
                                 .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite | vk::AccessFlagBits2::eTransferRead};
    commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &all});
}

using Vec4 = std::array<float, 4>;
Vec4 Pixels(const Eye& eye, const Part& part, u32 side) { // tangents of a pixel: xy + zw * pixel
    const auto [left, right, up, down] = eye.tangents;
    return {left + (right - left) * (part.x - 0.5f / part.zoom_x), up + (down - up) * (part.y - 0.5f / part.zoom_y),
            (right - left) / part.zoom_x / static_cast<float>(side), (down - up) / part.zoom_y / static_cast<float>(side)};
}
Vec4 Times(const Vec4& a, const Vec4& b) {
    return {a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1], a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
            a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3], a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
}
std::array<float, 3> Turned(const Vec4& q, const std::array<float, 3>& v) {
    const Vec4 out = Times(Times(q, {v[0], v[1], v[2], 0.0f}), {-q[0], -q[1], -q[2], q[3]});
    return {out[0], out[1], out[2]};
}

constexpr std::array kKeepTypes{kSampled, kSampled, kSampled, kSampled, kGathered, kStored, kStored, kSampled, kGathered};
constexpr std::array kMoveTypes{kStored, kStored, kStored, kStored, kStored, kStored};
constexpr std::array kShowTypes{kStored, kStored, kStored, kStored, kStored, kStored, kStored, kStored};
constexpr std::array kBlendTypes{kStored, kStored, kStored, kStored, kStored, kStored, kStored, kStored, kStored, kStored, kStored, kStored};
struct KeepPush {
    struct {
        Vec4 now, before, turn, wide, move;
    } eyes[2];
    float motion_scale[2], nearest, farthest;
    u32 drops, is_wide, near_goes, none;
    Vec4 hidden;
    float jitter[2];
    std::array<u32, 4> color; // four single ones in the shader
};
static_assert(offsetof(KeepPush, color) == 216);
struct MovePush {
    Vec4 eyes[2], shift[2]; // the shader aligns them: `steps` comes last
    float steps;
};
struct BlendMovePush {
    Vec4 eyes[2], shift[2], onto[2], turn[2];
    float steps;
};
/// PERF-GT7-969, HeadLate() in ryty_vr.cpp: every picture goes by where the head is.
const bool kHeadLate = [] {
    const char* const env = std::getenv("SHADGT_VR_HEAD_LATE");
    return env && env[0] == '1';
}();
struct ShowPush {
    Vec4 in_wide, panels{};
    u32 paint;
};
struct BlendShowPush {
    Vec4 in_wide, panels;
    u32 paint, has_last;
    float share, ahead;
    std::array<Vec4, 2> eyes;
    u32 no_strips;
};
static_assert(sizeof(BlendShowPush) == 84);

std::atomic<bool> g_no_blends{}; // PERF-GT7-1170: its programs could not be built
struct Programs {
    Program keep, move, show, blend_move, blend_show;
    bool ready = false, blends = false;
};
const Programs& Built(vk::Device device) { // by whichever thread is first
    static std::once_flag once;
    static Programs all;
    std::call_once(once, [&] {
        all.ready = Make(device, all.keep, VR_FILL_KEEP_COMP, kKeepTypes, sizeof(KeepPush)) && Make(device, all.move, VR_FILL_MOVE_COMP, kMoveTypes, sizeof(MovePush)) &&
                    Make(device, all.show, VR_FILL_SHOW_COMP, kShowTypes, sizeof(ShowPush));
        if (all.ready && WithNext()) { // PERF-GT7-1170; without them it goes on from the last picture alone
            all.blends = Make(device, all.blend_move, VR_BLEND_MOVE_COMP, kMoveTypes, sizeof(BlendMovePush)) && Make(device, all.blend_show, VR_BLEND_SHOW_COMP, kBlendTypes, sizeof(BlendShowPush));
            g_no_blends = !all.blends;
        }
    });
    return all;
}

struct Own {
    Image came, gone, clean, made;
    u32 side = 0;
};
std::mutex g_own_mutex;
std::array<std::array<Own, 2>, 4> g_own; // the headset's thread waits for each picture, so one set does; the second is a check's; the others (PERF-GT7-1170): the same for the earlier picture of two, without `made`
bool MakeOwn(VmaAllocator allocator, vk::Device device, Own& own, u32 side, bool with_made = true) {
    if (own.side == side) return true;
    for (Image* const one : {&own.came, &own.gone, &own.clean, &own.made}) Drop(allocator, device, *one);
    own.side = 0;
    if (!Make(allocator, device, own.came, side, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_TRANSFER_DST_BIT) || !Make(allocator, device, own.gone, side, VK_FORMAT_R32_UINT) ||
        !Make(allocator, device, own.clean, side, VK_FORMAT_R8G8B8A8_UNORM) || (with_made && !Make(allocator, device, own.made, side, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_SRC_BIT))) {
        return false;
    }
    own.side = side;
    return true;
}
void Clear(vk::CommandBuffer commands, const Own& own) {
    const std::array<VkImage, 4> written{own.came.image, own.gone.image, own.clean.image, own.made.image};
    ToWrite(commands, std::span{written}.first(own.made.image ? 4 : 3));
    const vk::ClearColorValue none{.uint32 = std::array<u32, 4>{}};
    const vk::ImageSubresourceRange whole{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 2};
    commands.clearColorImage(vk::Image{own.came.image}, vk::ImageLayout::eGeneral, none, whole);
}
/// `side`: a view's pixels; `wide_side`: the wide one's.
ShowPush ShowOf(const Kept& kept, u32 v, u32 side, u32 wide_side, const Shift& shift, bool paint) {
    const Part& part = kept.views[v].part;
    const float wide = static_cast<float>(wide_side), across = wide / static_cast<float>(side);
    ShowPush push{.paint = paint};
    for (u32 e = 0; e < 2 && shift.follow; ++e) {
        constexpr float kPanelsAway = 2.5f; // metres, from how far apart the two eyes see them (GT7 1.73)
        const Vec4 one = Pixels(kept.eyes[e], part, side);
        for (u32 i = 0; i < 2; ++i) {
            const float goes = -shift.eyes[e][i] / (kPanelsAway + shift.eyes[e][2]) / one[2 + i];
            push.panels[e * 2 + i] = std::abs(goes) < 0.25f ? 0.0f : goes;
        }
    }
    if (v != 0) push.in_wide = {wide * (part.x - 0.5f / part.zoom_x), wide * (part.y - 0.5f / part.zoom_y), across / part.zoom_x, across / part.zoom_y};
    return push;
}

} // namespace

#ifdef RYGT_VR_DEV
namespace {
constexpr u32 kParts = 3, kRing = 8;
struct PartTimes { // the thread that replays the commands
    vk::QueryPool pool;
    std::array<u32, kParts> at{};
    std::array<std::array<bool, kRing>, kParts> used{};
    std::array<double, kParts> sum{}, most{};
    std::array<u32, kParts> count{};
} g_times;
u32 Query(u32 part) { return (part * kRing + g_times.at[part]) * 2; }
} // namespace
void TimeFrom(VkDevice device_, VkCommandBuffer list, u32 part) {
    const vk::Device device{device_};
    PartTimes& t = g_times;
    if (!t.pool) t.pool = device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = kParts * kRing * 2}).value;
    t.at[part] = (t.at[part] + 1) % kRing;
    std::array<u64, 2> ticks{};
    if (std::exchange(t.used[part][t.at[part]], true) && device.getQueryPoolResults(t.pool, Query(part), 2, sizeof(ticks), ticks.data(), sizeof(u64), vk::QueryResultFlagBits::e64) == vk::Result::eSuccess) {
        const double ms = double(ticks[1] - ticks[0]) * 1e-6; // (this card's ticks are nanoseconds)
        t.sum[part] += ms, t.most[part] = std::max(t.most[part], ms), ++t.count[part];
        if (part == 2 && t.count[2] == 900) {
            std::fprintf(stderr, "[vr] PERF-GT7-930: of the card a picture: copies %.3f and %.3f ms, kept %.3f ms (at most %.2f %.2f %.2f)\n", t.sum[0] / std::max(t.count[0], 1u), t.sum[1] / std::max(t.count[1], 1u),
                         t.sum[2] / t.count[2], t.most[0], t.most[1], t.most[2]);
            t.sum = t.most = {}, t.count = {};
        }
    }
    const vk::CommandBuffer commands{list};
    commands.resetQueryPool(t.pool, Query(part), 2);
    commands.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, t.pool, Query(part));
}
void TimeTo(VkCommandBuffer list, u32 part) {
    vk::CommandBuffer{list}.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, g_times.pool, Query(part) + 1);
}
#else
void TimeFrom(VkDevice, VkCommandBuffer, u32) {}
void TimeTo(VkCommandBuffer, u32) {}
#endif

void Prepare(VkDevice device) {
    (void)Built(device);
}
bool On() {
    return Wanted() && (Ab::Side('t') || g_checked.load(std::memory_order_relaxed));
}
bool Blends() {
    return WithNext() && !g_no_blends.load(std::memory_order_relaxed) && On() && Ab::Side('G');
}

void Keep(VmaAllocator allocator, VkDevice device_, VkCommandBuffer list, const Inputs& in, Kept& kept, const Kept* before, const std::array<Eye, 2>& eyes, const Part& sharp, u64 steps) {
    const vk::Device device{device_};
    const vk::CommandBuffer commands{list};
    const Programs& programs = Built(device);
    kept.ready = kept.lies = false;
    kept.from = 0;
    if (!programs.ready) return;
    kept.eyes = eyes, kept.steps = steps;
    // The game's motion is from the picture drawn before to this one.
    const bool known = before && before != &kept && before->lies && steps > before->steps && steps - before->steps <= 4;
    std::array<VkImage, 4> written{};
    for (u32 v = 0; v < 2; ++v) {
        const Inputs::View& from = in.views[v];
        Kept::View& to = kept.views[v];
        if (!from.depth || !from.motion || !from.whole || !from.scene || !from.stencil || from.side == 0) return;
        if (to.side != from.side) { // the picture is drawn anew: the card and the headset are done with it
            Drop(allocator, device, to.way), Drop(allocator, device, to.under);
            to.side = 0;
            if (!Make(allocator, device, to.way, from.side, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT) || !Make(allocator, device, to.under, from.side, VK_FORMAT_R8G8B8A8_UNORM)) return;
            to.side = from.side;
            std::scoped_lock lock{g_own_mutex};
            if (g_own[0][v].side == 0) (void)MakeOwn(allocator, device, g_own[0][v], from.side); // now, not in the middle of a refresh
            if (programs.blends && g_own[2][v].side == 0) (void)MakeOwn(allocator, device, g_own[2][v], from.side, false);
        }
        to.part = v == 0 ? Part{} : sharp;
        written[v * 2] = to.way.image, written[v * 2 + 1] = to.under.image;
    }
    const vk::MemoryBarrier2 drawn{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                   .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                   .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                   .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead | vk::AccessFlagBits2::eShaderStorageRead};
    commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &drawn});
    TimeFrom(device_, list, 2);
    ToWrite(commands, written);
    for (u32 v = 0; v < 2; ++v) {
        const Kept::View& to = kept.views[v];
        const bool same = known && before->views[v].side == to.side;
        const Kept& then = same ? *before : kept;
        KeepPush push{};
        for (u32 e = 0; e < 2; ++e) {
            const Eye &now = eyes[e], &was = then.eyes[e];
            const Vec4 back{-now.turned[0], -now.turned[1], -now.turned[2], now.turned[3]};
            const auto move = Turned(back, {was.at[0] - now.at[0], was.at[1] - now.at[1], was.at[2] - now.at[2]});
            push.eyes[e] = {Pixels(now, to.part, to.side), Pixels(was, then.views[v].part, to.side), Times(back, was.turned), Pixels(was, then.views[0].part, then.views[0].side),
                            {move[0], move[1], move[2], same ? 1.0f / static_cast<float>(steps - then.steps) : 0.0f}};
        }
        push.motion_scale[0] = 0.5f * (eyes[0].tangents[1] - eyes[0].tangents[0]); // both eyes' views are as wide and high
        push.motion_scale[1] = -0.5f * (eyes[0].tangents[3] - eyes[0].tangents[2]);
        push.nearest = in.nearest, push.farthest = in.farthest, push.drops = in.drops, push.is_wide = v == 0, push.near_goes = in.near_goes;
        const float side = static_cast<float>(to.side), edge = kHeadLate ? 0.12f : 0.06f; // the sharp view's soft edge, and room for what comes from there (PERF-GT7-969: from further)
        const float half_x = 0.5f / sharp.zoom_x * (1.0f - 2.0f * edge), half_y = 0.5f / sharp.zoom_y * (1.0f - 2.0f * edge);
        push.hidden = {side * (sharp.x - half_x), side * (sharp.y - half_y), side * (sharp.x + half_x), side * (sharp.y + half_y)};
        const Inputs::View& from = in.views[v];
        push.jitter[0] = from.jitter[0], push.jitter[1] = from.jitter[1];
        push.color = in.color;
        // (Without one before, any image in its place: 1 / steps is 0, so nothing goes anywhere.)
        const std::array<VkImageView, 9> views{from.depth, from.motion, from.whole, from.scene, then.views[v].way.view, to.way.view, to.under.view, from.stencil, then.views[0].way.view};
        Bind(commands, programs.keep, kKeepTypes, views, &push, sizeof(push));
        commands.dispatch((to.side + 7) / 8, (to.side + 7) / 8, 2);
    }
    ThenRead(commands);
    TimeTo(list, 2);
    kept.lies = true;
    kept.ready = known;
    kept.from = known ? before->steps : 0;
}

bool MakeUp(VmaAllocator allocator, VkDevice device_, VkCommandBuffer list, const Kept& kept, const std::array<VkImageView, 2>& last, u32 steps, const Shift& shift, bool paint, std::array<VkImage, 2>& made, u32 set) {
    const vk::Device device{device_};
    const vk::CommandBuffer commands{list};
    const Programs& programs = Built(device);
    if (!(steps == 0 ? kept.lies : kept.ready) || !programs.ready) return false; // by the head alone: how far off things are is enough
    std::scoped_lock lock{g_own_mutex};
    std::array<Own, 2>& own = g_own[set];
    for (u32 v = 0; v < 2; ++v) {
        if (!last[v] || kept.views[v].side == 0 || !MakeOwn(allocator, device, own[v], kept.views[v].side)) return false;
    }
    for (const Own& one : own) Clear(commands, one);
    ThenRead(commands);
    for (u32 v = 0; v < 2; ++v) {
        MovePush push{.steps = static_cast<float>(steps)};
        for (u32 e = 0; e < 2; ++e) {
            push.eyes[e] = Pixels(kept.eyes[e], kept.views[v].part, own[v].side);
            push.shift[e] = {shift.eyes[e][0], shift.eyes[e][1], shift.eyes[e][2], shift.follow ? 1.0f : 0.0f};
        }
        const std::array<VkImageView, 6> views{kept.views[v].way.view, own[v].came.view, own[v].gone.view, last[v], kept.views[v].under.view, own[v].clean.view};
        Bind(commands, programs.move, kMoveTypes, views, &push, sizeof(push));
        commands.dispatch((own[v].side + 7) / 8, (own[v].side + 7) / 8, 2);
    }
    ThenRead(commands);
    for (u32 v = 0; v < 2; ++v) {
        const ShowPush push = ShowOf(kept, v, own[v].side, own[0].side, shift, paint);
        const std::array<VkImageView, 8> views{kept.views[v].way.view, own[v].came.view, own[v].gone.view, last[v], kept.views[v].under.view, own[v].made.view, own[v].clean.view, own[0].made.view};
        Bind(commands, programs.show, kShowTypes, views, &push, sizeof(push));
        commands.dispatch((own[v].side + 7) / 8, (own[v].side + 7) / 8, 2);
        made[v] = own[v].made.image;
        ThenRead(commands);
    }
    return true;
}

bool Blend(VmaAllocator allocator, VkDevice device_, VkCommandBuffer list, const Between& next, const Between* last, bool paint, std::array<VkImage, 2>& made, u32 set, bool* used_last) {
    const vk::Device device{device_};
    const vk::CommandBuffer commands{list};
    const Programs& programs = Built(device);
    if (!programs.blends || !next.kept || !next.kept->ready) return false;
    std::scoped_lock lock{g_own_mutex};
    std::array<Own, 2>&own = g_own[set], &own_last = g_own[set + 2];
    for (u32 v = 0; v < 2; ++v) {
        if (!next.picture[v] || next.kept->views[v].side == 0 || !MakeOwn(allocator, device, own[v], next.kept->views[v].side)) return false;
    }
    bool has_last = last && last->kept && last->kept->ready;
    const float back = std::max(-next.steps, 0.0f), on = last ? std::max(last->steps, 0.0f) : 0.0f;
    const float share = has_last && back + on > 0.0f ? back / (back + on) : 0.0f; // PERF-GT7-1172: of the earlier one
    for (u32 v = 0; v < 2 && has_last; ++v) {
        has_last = last->picture[v] && last->kept->views[v].side == own[v].side && MakeOwn(allocator, device, own_last[v], own[v].side, false);
    }
    if (used_last) *used_last = has_last;
    for (u32 v = 0; v < 2; ++v) {
        Clear(commands, own[v]);
        if (has_last) Clear(commands, own_last[v]);
    }
    ThenRead(commands);
    const auto move = [&](const Between& from, const Own& to, u32 v) {
        const Kept::View& view = from.kept->views[v];
        BlendMovePush push{.steps = from.steps};
        for (u32 e = 0; e < 2; ++e) {
            push.eyes[e] = Pixels(from.kept->eyes[e], view.part, to.side);
            push.shift[e] = {from.shift.eyes[e][0], from.shift.eyes[e][1], from.shift.eyes[e][2], from.shift.follow ? 1.0f : 0.0f};
            push.onto[e] = Pixels(next.kept->eyes[e], next.kept->views[v].part, to.side);
            push.turn[e] = from.turn[e];
        }
        const std::array<VkImageView, 6> views{view.way.view, to.came.view, to.gone.view, from.picture[v], view.under.view, to.clean.view};
        Bind(commands, programs.blend_move, kMoveTypes, views, &push, sizeof(push));
        commands.dispatch((to.side + 7) / 8, (to.side + 7) / 8, 2);
    };
    for (u32 v = 0; v < 2; ++v) {
        move(next, own[v], v);
        if (has_last) move(*last, own_last[v], v);
    }
    ThenRead(commands);
    for (u32 v = 0; v < 2; ++v) {
        const Kept::View& view = next.kept->views[v];
        const ShowPush one = ShowOf(*next.kept, v, own[v].side, own[0].side, next.shift, paint);
        const BlendShowPush push{one.in_wide, one.panels, one.paint, has_last, share, back, {Pixels(next.kept->eyes[0], view.part, own[v].side), Pixels(next.kept->eyes[1], view.part, own[v].side)}, next.no_strips};
        const Own& other = has_last ? own_last[v] : own[v]; // (without the earlier picture any in its place: it is not read)
        const VkImageView other_way = has_last ? last->kept->views[v].way.view : view.way.view;
        const std::array<VkImageView, 12> views{view.way.view, own[v].came.view, own[v].gone.view, next.picture[v], view.under.view, own[v].made.view,
                                                own[v].clean.view, own[0].made.view, other.came.view, other.gone.view, other.clean.view, other_way};
        Bind(commands, programs.blend_show, kBlendTypes, views, &push, sizeof(push));
        commands.dispatch((own[v].side + 7) / 8, (own[v].side + 7) / 8, 2);
        made[v] = own[v].made.image;
        ThenRead(commands);
    }
    return true;
}

} // namespace Vulkan::RytyVr::Fill

#endif // RYGT_OPENXR
