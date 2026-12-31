// REFACTOR-SGT-308: Rasterizer's draws, dispatches, flushes and submission, moved from vk_rasterizer.cpp.
#include "common/diagnostics.h"
#include "ryty_gpu/ryty_replay_record.h"
#include "common/read_once.h"
#include "common/recorder_mutex.h"
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


namespace {


} // namespace


#ifdef RYTY_GPU
#endif



#ifdef RYTY_GPU
bool Rasterizer::JoinNext(u32 index_offset) { // PERF-GT7-837
    if (host_markers_enabled || !native->JoinNext(index_offset)) {
        return false;
    }
    if (auto& draws = Common::GetWorkCounters().draws; Common::RecorderMutex::On()) {
        draws.store(draws.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    } else {
        ++draws;
    }
    return true;
}
#endif

void Rasterizer::Draw(bool is_indexed, u32 index_offset, bool world_hud) {
    RENDERER_TRACE;
#ifdef RYGT_REPLAY
    ReplayTest::Slow(ReplayTest::Stage::Recorder); // DIAG-SGT-522
#ifndef RYGT_REPLAY_TRAIN
    const auto& at_hand = liverpool->DrawRegs();
    const auto& first_colour = at_hand.color_buffers[0];
    const bool to_colour = first_colour && (at_hand.color_target_mask.raw & 0xf) != 0;
    const ReplayRecord::Flight::DrawTime draw_time{to_colour ? first_colour.Address() : 0, at_hand.depth_buffer.DepthValid() ? at_hand.depth_buffer.DepthAddress() : 0,
                                                    to_colour ? first_colour.Pitch() << 16 | first_colour.Height() : at_hand.depth_buffer.Pitch() << 16 | at_hand.depth_buffer.Height(),
                                                    to_colour ? first_colour.NumSamples() : at_hand.depth_buffer.NumSamples()};
#endif
#endif
    if (auto& draws = *draw_counter; Common::RecorderMutex::On()) { // (PERF-SGT-516)
        // PERF-GT7-722: one thread draws at a time; a locked count would wait for the last draw's stores.
        draws.store(draws.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    } else {
        ++draws;
    }
    Common::PhaseTimer native_total_timer{Common::Phase::DrawTotal};
    native->Draw(is_indexed, index_offset, nullptr, world_hud); // NAT-100
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    ++*draw_counter; // (PERF-SGT-516)
    // NAT-161: GT Sport has no indirect draws; GT7 draws its GPU-driven vegetation and
    // ground cover (and their depth prepass and shadow passes) with DRAW_INDEX_INDIRECT,
    // with arguments compute shaders write just before.
    const NativeRenderer::IndirectDraw indirect{
        .address = arg_address + offset,
        .stride = stride,
        .max_count = max_count,
        .count_address = count_address,
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    native->Draw(is_indexed, 0, &indirect);
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;
    ++Common::GetWorkCounters().dispatches;
    Common::PhaseTimer native_total_timer{Common::Phase::DispatchTotal};
    native->DispatchDirect(); // NAT-100
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    ++Common::GetWorkCounters().dispatches;
    Common::PhaseTimer native_total_timer{Common::Phase::DispatchTotal};
    native->DispatchIndirect(address, offset, size); // NAT-100
}

u64 Rasterizer::Flush() {
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    scheduler.Finish();
}

static void RecheckTonemapConstants() {
    for (auto& check : g_tonemap_checks) {
        if (check.checks_left == 0) {
            continue;
        }
        --check.checks_left;
        const auto* now = reinterpret_cast<const u32*>(check.address);
        u32 changed{};
        for (u32 i = 0; i < check.used.size(); ++i) {
            changed += now[i] != check.used[i];
        }
        LOG_WARNING(Render_Vulkan,
                    "Tonemap constants recheck {} at {:#x} (pass {}): {} dwords changed; "
                    "used [4..7]={:08x} {:08x} {:08x} {:08x} [47]={:08x}, now [4..7]={:08x} "
                    "{:08x} {:08x} {:08x} [47]={:08x}",
                    check.id, check.address, 2 - check.checks_left, changed, check.used[4],
                    check.used[5], check.used[6], check.used[7], check.used[47], now[4], now[5],
                    now[6], now[7], now[47]);
    }
    std::erase_if(g_tonemap_checks, [](const auto& check) { return check.checks_left == 0; });
}

void Rasterizer::WhenGpuDone(Common::UniqueFunction<void>&& func) {
    scheduler.DeferPriorityOperation(std::move(func));
}

void Rasterizer::OnSubmit() {
    RecheckTonemapConstants();
    texture_cache.ReleaseFinishedReadbacks();
    buffer_cache.ReleaseFinishedAsyncReadbacks();
    // GDS readbacks not taken by a deferred fence complete once this submission executes.
    if (auto async_readbacks = buffer_cache.TakePendingAsyncReadbacks(); !async_readbacks.empty()) {
        scheduler.DeferPriorityOperation([this, async_readbacks = std::move(async_readbacks)] {
            buffer_cache.CompleteAsyncReadbacks(async_readbacks);
        });
    }
    buffer_cache.TickFrame();
    ProcessDownloadsTimed(DrainSource::Submit);
    texture_cache.RunGarbageCollector();
    pipeline_cache.TrimUnusedPipelines();
    runtime.TickFrame();
}

void Rasterizer::OnFence(DrainSource source) {
    ProcessDownloadsTimed(source);
}

void Rasterizer::FinishForGds() {
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now();
#endif
    scheduler.Finish();
#ifndef NDEBUG
    RecordDrain(DrainSource::GdsStore, start);
#endif
}

void Rasterizer::ProcessDownloadsTimed(DrainSource source) {
    if (!texture_cache.HasPendingReadbacks()) {
        texture_cache.ProcessDownloadImages();
        return;
    }
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now();
#endif
    texture_cache.ProcessDownloadImages();
#ifndef NDEBUG
    RecordDrain(source, start);
#endif
}

void Rasterizer::RecordDrain(DrainSource source, std::chrono::steady_clock::time_point start) {
#ifndef NDEBUG
    // DIAG-016: synchronous GPU drains per source, reported every 2 seconds.
    const auto now = std::chrono::steady_clock::now();
    auto& stats = drain_stats;
    if (stats.window_start == std::chrono::steady_clock::time_point{}) {
        stats.window_start = now;
    }
    const u32 index = static_cast<u32>(source);
    ++stats.count[index];
    stats.total_us[index] +=
        std::chrono::duration_cast<std::chrono::microseconds>(now - start).count();
    if (now - stats.window_start < std::chrono::seconds{2}) {
        return;
    }
    static constexpr std::array names = {"submit",    "gfx_eos",         "gfx_eop",  "gfx_write",
                                         "asc_write", "asc_release_mem", "gds_store"};
    std::string summary;
    for (u32 i = 0; i < names.size(); ++i) {
        if (stats.count[i] != 0) {
            summary += fmt::format(" {}={}/{:.1f}ms", names[i], stats.count[i],
                                   stats.total_us[i] / 1000.0);
        }
    }
    LOG_WARNING(Render_Vulkan, "GPU drains in {:.1f} s (count/total):{}",
                std::chrono::duration<double>(now - stats.window_start).count(), summary);
    stats = {};
    stats.window_start = now;
#endif
}

} // namespace Vulkan
