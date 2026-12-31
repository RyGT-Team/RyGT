#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {

/// The card's page for sparse buffers, as a shift (64 KB: 16). Stored shader translations hold it, so it stays as the old
/// buffer cache asked for it, though no sparse buffer is made any more.
static u32 SparsePageShift(const Instance& instance) {
    constexpr u64 Smallest = 16_KB;
    const vk::BufferCreateInfo probe = {
        .flags = vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = u64{1} << 32,
        .usage = vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
                 vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
                 vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
                 vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    const u64 alignment = instance.GetDevice().getBufferMemoryRequirements({.pCreateInfo = &probe}).memoryRequirements.alignment;
    const u64 page = Common::AlignUp(std::max(alignment, Smallest), alignment);
    ASSERT_MSG(std::popcount(page) == 1, "Sparse page of {} bytes is not a power of 2", page);
    return std::bit_width(page) - 1;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      direct_memory{VideoCore::DirectMemory::Enabled() && instance_.IsExternalMemoryHostSupported()
                        ? std::make_unique<VideoCore::DirectMemory>(instance_, scheduler_)
                        : nullptr},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, SparsePageShift(instance_)},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()}
#ifdef RYTY_GPU
      , temporalDlss{instance, scheduler, runtime}
#endif
{
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);
    scheduler.StartPerfMonitor();

    // FIX-188: on Intel Arc (#65) the native work is spliced and barriers flushed when the
    // session ends, before the submit callback (the scheduler ends it first there).
    const auto end_session = [this] {
#ifdef RYTY_GPU
        native->SubmitAsync(); // FEAT-GT7-300: before the graphics work that comes after it
        native->Splice(); // NAT-100: native work recorded so far runs in this submission
#endif
        runtime.FlushBarriers();
    };
    if (instance.Intel().session) {
        scheduler.SetSessionCallback(end_session);
    }
    scheduler.SetSubmitCallback([this, end_session](Vulkan::SubmitInfo& info) {
        if (!instance.Intel().session) {
            end_session();
        }
#ifdef RYTY_GPU
        native->WaitForAsync(info);
#endif
    });

    // PERF-084: Vulkan calls on a command thread. -DisablePerf 97 makes them here as before.
    if (Common::PerfFeatureEnabled(97)) {
        scheduler.EnableCommandThread();
    }
#ifdef RYTY_GPU
    native = std::make_unique<NativeRenderer>(*this); // NAT-100
#endif
}

Rasterizer::~Rasterizer() = default;
} // namespace Vulkan
