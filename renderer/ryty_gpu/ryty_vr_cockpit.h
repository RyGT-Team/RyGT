// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "common/types.h"

/// FEAT-GT7-1290 (SHADGT_GT7_HIDE_DRIVER=1, SHADGT_GT7_HIDE_WHEEL=1, both off by default, GT7 1.73): the player's driver and steering wheel
/// are left out, in a headset and on a monitor, for those who have their own in front of them.
///
/// The driver: each car's update (0x1ea0000) hands the driver's drawing (0x2199050) whether to show them, the game's own switch
/// (script command setDriverVisibility). The wheel has no such switch, but it is a joint of its own in the car's interior: 0x2273cd0 turns
/// it, and afterwards it is put far below the road. Both calls get the same address in the car (+0x43a0), and that tells which driver is
/// the player's.
///
/// That is the way outside a race. A race turns the wheel from its cars' own update, 0x2179710, for every car,
/// and draws the drivers through 0x217e1e0. Both are told the car's number, and the game's objects say which number is the player's.
/// 0x217e1e0 also loads the driver step by step, and the race waits for that: without it a race never got past its loading screen.
/// So it runs, and tells which driver is the player's; 0x217e490, which only puts a finished driver among the things to draw, is left out.
/// Its first call for a driver also reports them ready (+0xe04), so that one is let through.
namespace Vulkan::RytyVr::Cockpit {

using Steer = void(PS4_SYSV_ABI*)(u8* cars, s32 index, u8* pose, u32 inverted, float scale);
using Pose = void(PS4_SYSV_ABI*)(u8* interior, const float* turn, const float* place, u32 inverted, void* more, float angle, float scale);
using Driver = void(PS4_SYSV_ABI*)(u8* driver, void* a, void* b, void* c, u8* pose, void* d, u64 skip, u64 visible);
using RaceCar = u64(PS4_SYSV_ABI*)(u8* look, u8* car, u8* part, u8* view, const s32* how, u8** scene, float time);
using Draw = void(PS4_SYSV_ABI*)(u8* model, void* a, void* b, void* c, void* d, void* e, void* f);
using RaceDriver = void(PS4_SYSV_ABI*)(u8* driver, void* place, u64 car, void* c, void* d, void* e, void* f, void* g);
inline RaceCar g_race_car{};       ///< the game's
inline RaceDriver g_race_driver{}; ///< the game's
inline Draw g_draw{};              ///< the game's
inline Steer g_steer{};   ///< the game's
inline Pose g_pose{};     ///< the game's
inline Driver g_driver{}; ///< the game's
inline bool g_hide_driver = false, g_hide_wheel = false;
inline bool (*g_shown)() = nullptr; ///< test builds: both are shown for now
inline std::atomic<u64> g_drivers_hidden{}, g_wheels_hidden{};

inline bool On(const char* name) {
    const char* const env = std::getenv(name);
    return env && env[0] == '1';
}

inline s64 Now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline thread_local u8* t_pose = nullptr;       ///< the car whose interior this thread poses
inline std::atomic<u8*> g_player{};             ///< the car whose interior was posed last
inline std::atomic<s64> g_player_at{};          ///< and when: an address of a car that is gone must not hide another's driver
inline constexpr size_t kJoint = 0x50, kRest = 0x1c, kPlace = 0x3c;
inline std::array<float, 20> g_joint{};         ///< the wheel's joint as first seen, for the log
inline std::atomic<bool> g_joint_seen{};

inline thread_local s32 t_race = -1; ///< the number of the race car this thread updates
inline std::atomic<u8*> g_player_model{};    ///< the player's driver, as their drawing knows them
inline std::atomic<s64> g_player_model_at{}; ///< and when they were last seen
inline s32 (*g_player_number)() = nullptr; ///< reads the player's car's number from the game's objects, -1: nobody drives (a replay)
inline std::atomic<u64> g_race_cars{}, g_race_drivers{}, g_poses{}, g_draws{}; ///< calls

/// The player's car in the race; asked again ten times a second.
inline bool IsPlayer(s32 car) {
    static std::atomic<s32> player{-1};
    static std::atomic<s64> asked{};
    const s64 now = Now();
    if (s64 last = asked.load(std::memory_order_relaxed); now - last >= 100 && asked.compare_exchange_strong(last, now)) {
        player.store(g_player_number(), std::memory_order_relaxed);
    }
    return car >= 0 && car == player.load(std::memory_order_relaxed);
}

inline u64 PS4_SYSV_ABI RaceCarHook(u8* look, u8* car, u8* part, u8* view, const s32* how, u8** scene, float time) {
    ++g_race_cars;
    const s32 before = t_race;
    t_race = *how;
    const u64 result = g_race_car(look, car, part, view, how, scene, time);
    t_race = before;
    return result;
}

inline void PS4_SYSV_ABI RaceDriverHook(u8* driver, void* place, u64 car, void* c, void* d, void* e, void* f, void* g) {
    ++g_race_drivers;
    if (IsPlayer(s32(car))) {
        u8* model = nullptr;
        std::memcpy(&model, driver + 8, 8);
        g_player_model = model;
        g_player_model_at = Now();
    }
    g_race_driver(driver, place, car, c, d, e, f, g);
}

inline void PS4_SYSV_ABI DrawHook(u8* model, void* a, void* b, void* c, void* d, void* e, void* f) {
    ++g_draws;
    if (model && model == g_player_model.load(std::memory_order_relaxed) && Now() - g_player_model_at.load(std::memory_order_relaxed) < 500 &&
        model[0xe04] && !(g_shown && g_shown())) {
        ++g_drivers_hidden;
        return;
    }
    g_draw(model, a, b, c, d, e, f);
}

inline void PS4_SYSV_ABI SteerHook(u8* cars, s32 index, u8* pose, u32 inverted, float scale) {
    u8* const before = t_pose;
    t_pose = pose;
    g_steer(cars, index, pose, inverted, scale);
    t_pose = before;
}

inline void PS4_SYSV_ABI PoseHook(u8* interior, const float* turn, const float* place, u32 inverted, void* more, float angle, float scale) {
    g_pose(interior, turn, place, inverted, more, angle, scale);
    ++g_poses;
    if (t_pose) {
        g_player = t_pose;
        g_player_at = Now();
    } else if (!IsPlayer(t_race)) {
        return; // another car's, or not a car on the road
    }
    if (!g_hide_wheel) return;
    s8 joint = -1;
    u8* joints = nullptr;
    std::memcpy(&joint, interior + 0x18, 1), std::memcpy(&joints, interior + 0xd18, 8);
    if (joint < 0 || !joints) return;
    u8* const wheel = joints + size_t(joint) * kJoint;
    if (!g_joint_seen.load(std::memory_order_relaxed)) {
        std::memcpy(g_joint.data(), wheel, kJoint);
        g_joint_seen.store(true, std::memory_order_release);
    }
    std::array<float, 3> at;
    std::memcpy(at.data(), wheel + kRest, 12);
    if (!(g_shown && g_shown())) {
        at[1] -= 1000.0f;
        ++g_wheels_hidden;
    }
    std::memcpy(wheel + kPlace, at.data(), 12);
}

inline void PS4_SYSV_ABI DriverHook(u8* driver, void* a, void* b, void* c, u8* pose, void* d, u64 skip, u64 visible) {
    if (pose == g_player.load(std::memory_order_relaxed) && Now() - g_player_at.load(std::memory_order_relaxed) < 500 && !(g_shown && g_shown())) {
        visible = 0;
        ++g_drivers_hidden;
    }
    g_driver(driver, a, b, c, pose, d, skip, visible);
}

} // namespace Vulkan::RytyVr::Cockpit
