// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-521 (SHADGT_LIGHT_LOG=1): GT7's own exposure on a monitor, in the log with the time of day beside GAME-006's lines
// on pauses: the gain in use, the one aimed at, the light seen. Where the game reads its exposure's limit it has its
// post-effects at hand (ryty_vr.cpp, DarkGain); their address is noted there. A thread of ours reads the rest. All addresses are
// those of update 1.71 (ryty_vr_places.h has 1.73's).

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <span>
#include <thread>

#include <windows.h>

#include "common/game_title.h"
#include "core/memory.h"
#include "ryty_gpu/gt7_late_frames.h"
#include "ryty_gpu/native/entry_hook.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_places.h"

namespace Vulkan::Gt7ExposureLog {
namespace {

using RytyVr::Places::At;

struct Seen {
    float gain, aim, slow, mixed, seen, limit;
};

bool Read(const u8* effects, Seen& now, std::array<float, 32>& around) {
    const auto copy = [](void* to, const u8* from, size_t size) { return Core::RytyMemory::GuardedCopy(to, from, size); };
    const u8* eye{}; // the adaptation
    if (!copy(&now.gain, effects + 0x2e50, 4) || !copy(&eye, effects + 0x1938, 8) || !eye || !copy(around.data(), eye + 0x410, sizeof(around))) {
        return false;
    }
    const auto at = [&](u32 offset) { return around[(offset - 0x410) / 4]; };
    now.aim = at(0x434), now.slow = at(0x444), now.mixed = at(0x454), now.seen = at(0x464), now.limit = at(0x478);
    return true;
}

void Watch(std::atomic<u8*>* place) {
    Seen told{};
    auto told_at = std::chrono::steady_clock::now() - std::chrono::hours{1}, all_at = told_at;
    u32 lines = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
        const u8* const effects = place->exchange(nullptr); // set anew with every picture: their memory is there now
        Seen now{};
        std::array<float, 32> around{};
        if (!effects || !Read(effects, now, around)) continue;
        const auto time = std::chrono::steady_clock::now();
        const auto differs = [](float a, float b) { return std::abs(a - b) > 0.03f * std::max(std::abs(a), std::abs(b)); };
        const bool changed = differs(now.gain, told.gain) || differs(now.aim, told.aim) || differs(now.seen, told.seen);
        if ((!changed && time - told_at < std::chrono::seconds{1}) || ++lines > 60000) continue;
        SYSTEMTIME day;
        GetLocalTime(&day);
        std::fprintf(stderr, "[exposure] %02u:%02u:%02u.%03u gain %.4g aim %.4g seen %.4g mixed %.4g slow %.4g limit %.4g\n", day.wHour, day.wMinute,
                     day.wSecond, day.wMilliseconds, now.gain, now.aim, now.seen, now.mixed, now.slow, now.limit);
        told = now, told_at = time;
        if (time - all_at > std::chrono::seconds{20}) { // (the places in the adaptation were found in 1.71)
            all_at = time;
            std::fprintf(stderr, "[exposure] adaptation from +0x410:");
            for (const float value : around) std::fprintf(stderr, " %.4g", value);
            std::fprintf(stderr, "\n");
        }
    }
}

} // namespace

void Install(u8* exe_base) {
    const char* const env = std::getenv("SHADGT_LIGHT_LOG");
    if (!env || env[0] != '1' || !Common::IsGt7() || RytyVr::Requested() || RytyVr::Places::Running() == RytyVr::Places::Update::None) {
        return;
    }
    constexpr u64 kLimit = 0x1bffc56, kAfter = 0x1bffc5d;
    static constexpr std::array<u8, 7> most{0xc4, 0xc1, 0x7a, 0x10, 0x44, 0x24, 0x30}; // vmovss xmm0, [r12 + 0x30]
    u8* const game = exe_base + Native::kEbootToExe;
    const std::span<const u8> bytes = RytyVr::Places::Bytes(kLimit, most);
    if (bytes.size() != most.size() || std::memcmp(game + At(kLimit), bytes.data(), bytes.size()) != 0) {
        std::fprintf(stderr, "[patch] DIAG-SGT-521: the exposure's limit is not where it is known, not logged\n");
        return;
    }
    static Native::NearCode code{exe_base};
    u8* const cave = code.Alloc(128);
    if (!cave) return;
    auto* const place = new (cave) std::atomic<u8*>{};
    u8* at = cave + 64; // away from the value, which changes
    const u8* const start = at;
    const auto put = [&](std::span<const u8> what) { for (const u8 b : what) *at++ = b; };
    const auto rel = [&](const u8* to) {
        const s32 distance = s32(to - (at + 4));
        std::memcpy(at, &distance, 4);
        at += 4;
    };
    put(std::array<u8, 3>{0x48, 0x89, 0x1d}), rel(cave); // mov [place], rbx; the flags stay, the game tests them behind it
    put(bytes);
    *at++ = 0xe9, rel(game + At(kAfter));
    FlushInstructionCache(GetCurrentProcess(), cave, 128);
    u8* const patched = game + At(kLimit);
    DWORD old = 0;
    if (!VirtualProtect(patched, most.size(), PAGE_EXECUTE_READWRITE, &old)) return;
    std::array<u8, 7> jump{0xe9, 0, 0, 0, 0, 0x90, 0x90};
    const s32 distance = s32(start - (patched + 5));
    std::memcpy(jump.data() + 1, &distance, 4);
    std::memcpy(patched, jump.data(), jump.size());
    VirtualProtect(patched, most.size(), old, &old);
    FlushInstructionCache(GetCurrentProcess(), patched, most.size());
    std::thread{Watch, place}.detach();
    std::fprintf(stderr, "[patch] DIAG-SGT-521 applied: GT7's exposure goes to the log\n");
}

} // namespace Vulkan::Gt7ExposureLog