// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstdlib>
#include "common/types.h"
#include "common/vr_switch.h"

namespace Shader {

/// PERF-SGT-546 (SHADGT_WIDE_CONSTANTS, off by default; bindless only): four constants that lie together are read at once. GT7's
/// shaders read theirs in rows of 4, 8 or 16 words, which arrive here as reads of a word each, and NVIDIA's compiler does not join
/// them. Bits: 1 the flattened user data (no check: the place is known here), 2 the game's own constant buffers (one check of
/// place and bounds for the four; not in loops, where it cost more than it saved). Own shader store. After the wide loads of
/// driveclub-recomp (GPL-2.0, c50f4df) by MoonFuji.
inline u32 WideConstants() {
    const char* const env = std::getenv("SHADGT_WIDE_CONSTANTS");
    const u32 asked = env && *env ? u32(std::strtoul(env, nullptr, 10)) & 3 : 0u;
    // In a headset the user data lie twice behind each other, the second at any word (PERF-GT7-714).
    return Common::VrAsked() ? asked & 2 : asked;
}
/// SHADGT_WIDE_CONSTANTS_LEAST: how many of four words a block has to read for that (4: all of them).
inline u32 WideConstantsLeast() {
    const char* const env = std::getenv("SHADGT_WIDE_CONSTANTS_LEAST");
    return env && *env ? std::clamp(u32(std::strtoul(env, nullptr, 10)), 1u, 4u) : 4u;
}

} // namespace Shader