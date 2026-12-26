// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: what ryty-replay.exe (ryty_gpu/tools/replay.cpp) asks of the renderer. It plays work for the renderer without the
// game, so that one recorder and several can be compared. Built only with the CMake option RYGT_REPLAY; no package has it.

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "common/logging/log.h"
#include "core/guest_hash.h"
#include "ryty_gpu/gt7_late_frames.h"
#include "ryty_gpu/ryty_replay_record.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Libraries::GnmDriver {
void ReplaySetQueue(u32 gnm_vqid, u32 next); // gnmdriver.cpp
}
namespace Core::RytyMemory {
void SetReplayImage(VAddr base, u64 size); // ryty_core_shims.cpp
}

namespace Vulkan {

void RytyReplaySetSignals(bool in_race, bool running, bool on_track, bool idle_demo); // ryty_game_patch.cpp

/// The recorder's: what waits to go back to the game's memory goes now, small pictures included. Then the card finishes.
void NativeRenderer::ReplayDrain() {
    {
        std::scoped_lock lock{mutex};
        for (auto* const entry : frame_writebacks) {
            if (std::ranges::find(writebacks, entry) == writebacks.end()) writebacks.push_back(entry);
        }
        frame_writebacks.clear();
        if (!writebacks.empty()) {
            Begin();
            GlobalBarrier();
        }
    }
    r.scheduler.Finish();
    if (Semaphore* const lanes = r.scheduler.lanes_timeline.load(std::memory_order_acquire)) {
        lanes->Wait(lanes->CurrentTick() - 1);
    }
}

/// Programs that would run for ever on what a recording does not hold (what the card made in the pictures before).
bool NativeRenderer::ReplayLeavesOut(u64 program) {
    static const std::vector<u64> programs = [] {
        std::vector<u64> list;
        const char* const env = std::getenv("RYTY_REPLAY_LEAVE_OUT");
        for (const char* at = env ? env : ""; *at;) {
            char* end = nullptr;
            const u64 value = std::strtoull(at, &end, 16);
            if (end == at) break;
            list.push_back(value);
            at = *end == ',' ? end + 1 : "";
        }
        return list;
    }();
    return !programs.empty() && std::ranges::find(programs, program) != programs.end();
}

} // namespace Vulkan

namespace {

template <typename Condition>
bool WaitUntil(std::chrono::steady_clock::time_point end, Condition&& condition) {
    while (!condition()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(std::chrono::microseconds{50});
    }
    return true;
}

} // namespace

extern "C" {

__declspec(dllexport) int RytyReplayVersion() {
    return 1;
}

/// Where the game's own image would lie. Before the first other call into the renderer.
__declspec(dllexport) void RytyReplaySetImage(u64 base, u64 size) {
    Core::RytyMemory::SetReplayImage(base, size);
}

/// What only the game's patched code tells, before each picture. Without it the renderer takes the ways of the menus.
__declspec(dllexport) void RytyReplaySetState(int in_race, int running, int on_track, int ahead) {
    Vulkan::RytyReplaySetSignals(in_race != 0, running != 0, on_track != 0, false);
    Vulkan::Gt7LateFrames::ReplayNext(ahead != 0);
}

/// Until everything handed in is decoded, recorded and done on the card, and is back in memory. 0, or what is not done in time.
__declspec(dllexport) int RytyReplayDrain(u32 limit_ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds{limit_ms};
    if (!liverpool) return 1;
    if (!WaitUntil(end, [] { return liverpool->IsGpuIdle(); })) {
        LOG_ERROR(Render, "DIAG-SGT-522: the command thread is not through: {}", liverpool->ReplayWhatStands());
        return 2;
    }
    auto* const rasterizer = liverpool->GetRasterizer();
    if (!rasterizer || !rasterizer->Native()) return 3;
    liverpool->SendCommand<true>([rasterizer] { rasterizer->Native()->ReplayDrain(); });
    if (!WaitUntil(end, [rasterizer] { return !rasterizer->DeferredFencesPending(); })) {
        LOG_ERROR(Render, "DIAG-SGT-522: labels are not written");
        return 4;
    }
    return 0;
}

/// Of the game's memory, also where the renderer has closed pages.
__declspec(dllexport) u64 RytyReplayHashMemory(u64 address, u64 size) {
    return Core::RytyMemory::HashGuestMemory(address, size);
}


/// The command processor's registers of a recording (File::Kind::Registers). Only after RytyReplayDrain. 1: they are of another
/// build of the renderer.
__declspec(dllexport) int RytyReplaySetRegisters(const u8* data, u64 size) {
    if (!liverpool) return 1;
    u64 bytes = 0;
    liverpool->ReplayState([&](void*, u64 part) { bytes += part; });
    if (bytes != size) return 1;
    liverpool->ReplayState([&](void* to, u64 part) {
        std::memcpy(to, data, part);
        data += part;
    });
    liverpool->ReplayStateChanged();
    return 0;
}

/// The word of a mapped compute queue's ring the next sceGnmDingDong begins at.
__declspec(dllexport) void RytyReplaySetQueue(u32 queue, u32 next) {
    Libraries::GnmDriver::ReplaySetQueue(queue, next);
}

__declspec(dllexport) int RytyReplayQueueIdle(u32 queue) {
    return liverpool && liverpool->ReplayQueueIdle(queue) ? 1 : 0;
}

/// As Ctrl+F9 in the game. 1: a picture will be recorded.
__declspec(dllexport) int RytyReplayAsk() {
    return Vulkan::ReplayRecord::Ask() ? 1 : 0;
}

} // extern "C"