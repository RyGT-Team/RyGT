// REFACTOR-SGT-308: private to the vk_rasterizer*.cpp files (not vk_rasterizer_native*). The
// includes and the file-local helpers those files share, moved here from vk_rasterizer.cpp; what
// was in an anonymous namespace there is in RasterizerShared, and its functions and variables are
// inline so every file uses one instance of each.
#pragma once

#include "ryty_gpu/native/ordered_timing.h"
#include "common/debug_environment.h"
#include "common/game_title.h"
#include "common/geometry_trace.h"
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(_M_X64) || defined(__x86_64__)
#include <xmmintrin.h>
#endif
#include <filesystem>
#include <array>
#include <map>
#include <mutex>
#include <deque>
#include <fstream>
#include <optional>
#include <xxhash.h>
#include <unordered_map>
#include <unordered_set>
#include <boost/container/small_vector.hpp>
#include <fmt/ranges.h>
#include "common/debug.h"
#include "common/mapping_writeback_gate.h"
#include "common/diagnostics.h"
#include "common/path_util.h"
#include "common/perf_monitor.h"
#include "ryty_gpu/native/slow_call_trace.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/guest_hash.h"
#include "core/memory.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderdoc.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/depth_min_offset.h"
#include "video_core/renderer_vulkan/vk_ui_hires.h"
#include "video_core/renderer_vulkan/depth_attachment.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/resource_binding.h"
#include "video_core/renderer_vulkan/stencil_reference.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "shader_recompiler/direct_learning.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/pipeline_owner.h"
#include "video_core/renderer_vulkan/draw_selection_identity.h"
#include "video_core/renderer_vulkan/native_fence_batch.h"
#include "common/elf_info.h"
#ifdef RYTY_GPU
#include "ryty_gpu/native/image_registry.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#endif
#include "video_core/amdgpu/draw_pipe.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image_descriptor.h"
#include "video_core/texture_cache/image_view.h"
#ifdef RYTY_GPU
#include "ryty_gpu/ryty_ghost.h"
#endif

namespace Vulkan {

#ifdef RYTY_GPU
bool RytyGtsMenuCaptureAvailable(); // ryty_game_patch.cpp
#endif

/// Copies guest memory for a diagnostic; false where it is not readable. Ryty's guarded copy
/// (the game may have released the memory), or the emulator's own mapping check first.
inline bool ReadGuestMemory(void* dest, VAddr address, u64 size) {
#ifdef RYTY_GPU
    return Core::RytyMemory::GuardedCopy(dest, reinterpret_cast<const void*>(address), size);
#else
    auto* memory = Core::Memory::Instance();
    for (VAddr at = address; at < address + size;) {
        const VAddr area_end = memory->MappedAreaEnd(at, address + size);
        if (area_end <= at) {
            return false;
        }
        at = area_end;
    }
    std::memcpy(dest, reinterpret_cast<const void*>(address), size);
    return true;
#endif
}
inline namespace RasterizerShared {

/// FIX-SGT-115: set while the command thread selects a pipeline ahead. The recorder binds such a
/// selection's flattened buffers without their sources (PERF-061, InstallDrawStages), so no word
/// the walks read is copied again (FlatSourcesMayChange).
inline thread_local bool t_selecting_ahead = false;
} // namespace RasterizerShared

extern std::atomic<u64> g_prepared_frames; // DIAG-137, vk_presenter.cpp
extern std::atomic<u64> g_defer_readbacks; // DIAG-068
extern std::atomic<u64> g_defer_address;
extern std::atomic<u64> g_defer_order;
extern std::atomic<u64> g_defer_unflushed; // D5

#ifdef RYTY_GPU
bool RytyGtsInRace(); // FIX-110, ryty_game_patch.cpp
#else
// FIX-110 asks Ryty's game patch whether a race project runs; the emulator has no game patch,
// so it never knows of one.
inline bool RytyGtsInRace() {
    return false;
}
#endif

#ifdef RYTY_GPU
// FIX-419-GTS (follows shadgt7's fence batching): GT7's two labels its job threads spin on are
// never batched. GT7 only: the addresses are GT7's. GAME-001 decides (its own serial and name test
// never matched under Ryty, whose serial was GT Sport's for both games, so the exemption shadgt7
// always had was off in the unified renderer).
inline bool Gt7SpunLabel(VAddr address) {
    static const bool gt7 = Common::IsGt7();
    return gt7 && ((address >= 0x102046a3f0 && address < 0x102046a400) ||
                   (address >= 0x10200004e0 && address < 0x1020000500));
}

inline s64 NativeFenceBatchInterval() {
    static const s64 interval = [] {
        const char* value = std::getenv("SHADGT_NATIVE_FENCE_BATCH_MS");
        if (!value || !*value) {
            // PERF-GT7-308: GT7 in a headset waits on its compute answers one after the other.
            const char* vr = std::getenv("SHADGT_VR");
            if (vr && vr[0] == '1' && Common::IsGt7()) value = "0.25";
        }
        return NativeFenceBatchNs(value ? value : "");
    }();
    return interval;
}

// FIX-SGT-273: in native mode a fence held for the GPU (D5) is submitted at once, as with
// SHADGT_DIRECT_HOLD_FLUSH=1 (DIAG-134). Held labels written between draws used to ride the next
// submit, and an end-of-pipe fence within the batch interval of the last one the one after: on
// a slow GPU (Radeon 610M, AI cars on screen: 100-400 ms a frame) that was the next frame's, so
// GT7 saw the label a whole GPU frame late. It frees the memory of its HUD text behind such
// labels; with the overhead driver names on it ran short and left strings out for 1 to 28
// frames: the standings' names, the timer, the pause menu's labels. Submitted 2 ms of
// recording later instead, a label still waited for the GPU work recorded after it (on that GPU
// 50 ms and more of a car pass), and batched by the fence interval the names still dropped out.
// Sent at once every time, it cost the RTX 4070 5.8% of its frames in a heavy replay stretch
// (about 10,000 more submits a second; in-run A/B). So by default it is on only while frames
// are slow: the flip interval, averaged, above 50 ms (off again below 33 ms), where the
// GPU runs a frame or more behind and the labels are late enough to matter. With 100 ms the
// 610M at a 640x360 scene (frames at 50 to 65 ms) still dropped the names.
// SHADGT_HELD_LABEL_FLUSH=0: as before; 1 (default): while frames are slow; 3: always;
// =2: always on and off by turns every 2 s, with flips and submits counted by arm every 10 s
// (pricing within one run).
inline int HeldLabelMode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_HELD_LABEL_FLUSH");
        if (env && env[0] >= '0' && env[0] <= '3') return env[0] - '0';
        return 1;
    }();
    return mode;
}

inline std::atomic<bool> g_held_slow_frames{false};

inline u32 HeldLabelAbArm() { // 0: the "on" arm, 1: the "off" arm
    const s64 ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
    return u32((ns / 2'000'000'000) & 1);
}

inline std::array<std::atomic<u64>, 2> g_held_ab_submits{};

inline bool HeldLabelFlushNow() {
    const int mode = HeldLabelMode();
    return mode == 3 || (mode == 1 && g_held_slow_frames.load(std::memory_order_relaxed)) ||
           (mode == 2 && HeldLabelAbArm() == 0);
}
#endif
} // namespace Vulkan
