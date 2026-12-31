// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

/// DIAG-SGT-522 (RYTY_REPLAY_JOBS=<file>, the replay's build only): when each of the main recorder's jobs was queued, begun and done, from
/// which guest queue and of what kind, and the chunks of the shared passes on every recorder. Written once, after some pictures of a flight.
#if defined(RYGT_REPLAY) && !defined(RYGT_REPLAY_TRAIN)
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <intrin.h>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"

namespace AmdGpu::JobLog {

struct Row {
    u64 pushed, begin, end;
    u64 what; ///< a compute job's program; a chunk's draws
    u32 frame;
    s16 queue; ///< a chunk: that stage
    char kind; ///< c compute, d draw, s shared pass, l label, o other, # chunk
    u8 lane;   ///< 1: the fast lane; a chunk: its recorder
};
constexpr u32 Rows = 1u << 18;
struct Log {
    std::array<std::array<Row, Rows>, 2> jobs{}; ///< by number: the pipe's, the fast lane's
    std::array<Row, Rows> chunks{};
    std::atomic<u32> used{};
    u32 first_frame{};
    bool written{};
};
inline const char* const g_file = std::getenv("RYTY_REPLAY_JOBS");
inline const std::unique_ptr<Log> g_log = g_file ? std::make_unique<Log>() : nullptr;
inline Row g_next{.kind = 'o'}; ///< the command thread's
inline std::atomic<bool> g_on{};

inline void Kind(char kind, int queue, u64 what = 0) noexcept {
    g_next.kind = kind, g_next.queue = s16(queue), g_next.what = what;
}
inline void Pushed(u32 lane, u64 number) noexcept {
    if (!g_log) return;
    Row row = g_next;
    g_next.kind = 'o', g_next.what = 0;
    row.pushed = __rdtsc(), row.lane = u8(lane);
    g_log->jobs[lane][number % Rows] = row;
}
inline u64 Now() noexcept {
    return g_log ? __rdtsc() : 0;
}
inline void Ran(u32 lane, u64 number, u64 begin) noexcept {
    if (!g_log) return;
    Row& row = g_log->jobs[lane][number % Rows];
    row.begin = begin, row.end = __rdtsc();
}
inline void Chunk(u32 who, u32 draws, u64 begin) noexcept {
    if (!g_log || !g_on.load(std::memory_order_relaxed)) return;
    if (const u32 at = g_log->used.fetch_add(1, std::memory_order_relaxed); at < Rows) {
        g_log->chunks[at] = {.pushed = 0, .begin = begin, .end = __rdtsc(), .what = draws, .frame = g_next.frame, .kind = '#', .lane = u8(who)};
    }
}
/// The command thread, at a new picture.
inline void Frame(u32 frame, int queue) noexcept {
    if (!g_log || g_log->written) return;
    g_next.frame = frame, g_next.queue = s16(queue);
    if (!Vulkan::NativeRenderer::ReplayQuiet()) return;
    if (g_log->first_frame == 0) g_log->first_frame = frame;
    g_on.store(true, std::memory_order_relaxed);
    if (frame < g_log->first_frame + 120) return;
    g_log->written = true;
    if (std::FILE* const file = std::fopen(g_file, "wb")) {
        for (const auto& jobs : g_log->jobs) std::fwrite(jobs.data(), sizeof(Row), jobs.size(), file);
        std::fwrite(g_log->chunks.data(), sizeof(Row), g_log->chunks.size(), file);
        std::fclose(file);
        std::fprintf(stderr, "[jobs] written, pictures %u to %u\n", g_log->first_frame, frame);
    }
}

} // namespace AmdGpu::JobLog
#define JOB_LOG(...) ::AmdGpu::JobLog::__VA_ARGS__
#define JOB_LOG_NOW() ::AmdGpu::JobLog::Now()
#else
#define JOB_LOG(...) ((void)0)
#define JOB_LOG_NOW() u64{0}
#endif