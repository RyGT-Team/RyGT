// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdlib>

#include "common/types.h"
#include "common/vr_switch.h"

namespace Common {

/// Set before the first draw is recorded: there is one recorder although more were asked for (another card, a switch: the log says which).
inline std::atomic<bool> recorders_refused{};

/// PERF-SGT-516 (SHADGT_RECORDERS): how many threads are asked to record a game's long passes together. 1: one, as ever, and always in a
/// headset: what goes by this number (ObjectViews, RepeatDrawsOn) stays as it is there.
inline u32 RecordersAsked() noexcept {
    static const u32 asked = [] {
        const char* const env = std::getenv("SHADGT_RECORDERS");
        const unsigned long value = env && *env ? std::strtoul(env, nullptr, 10) : 1;
        if (value < 2 || VrAsked()) return 1u;
        return u32(value > 64 ? 64 : value);
    }();
    return asked;
}

} // namespace Common