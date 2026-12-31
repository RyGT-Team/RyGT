// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstring>

#include "common/types.h"

/// FEAT-GT7-1198: what the headset's counter shows with SHADGT_VR_FPS=2, put here by the threads that know it. The sums only ever go up.
namespace Vulkan::RytyVr::Stats {

inline std::atomic<bool> g_wanted{};          ///< the card's time stamps are taken only then
inline std::atomic<u64> g_card_ns{};          ///< the graphics queue at work, without what two lists share and the gaps between them
inline std::atomic<u64> g_recorder_ns{};      ///< the recorder at work, the busiest of the processor's threads
inline std::atomic<u32> g_card_load{}, g_card_mhz{}; ///< the driver's own, once a second; 0: not known
inline std::atomic<u32> g_cpu_load{}, g_cpu_mhz{};   ///< of the whole processor, and its fastest core's clock

/// Where the own car is, for the log: from the game's own telemetry packet.
inline std::atomic<float> g_x{}, g_z{}, g_speed{}; ///< metres, metres a second
inline std::atomic<u32> g_lap{};
inline void Place(const u8* packet) {
    float x, z, speed;
    u16 lap;
    std::memcpy(&x, packet + 0x04, 4), std::memcpy(&z, packet + 0x0c, 4), std::memcpy(&speed, packet + 0x4c, 4), std::memcpy(&lap, packet + 0x74, 2);
    g_x.store(x, std::memory_order_relaxed), g_z.store(z, std::memory_order_relaxed), g_speed.store(speed, std::memory_order_relaxed), g_lap.store(lap, std::memory_order_relaxed);
}

} // namespace Vulkan::RytyVr::Stats
