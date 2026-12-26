// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>

#include "common/types.h"

namespace Common {

/// PERF-SGT-516 (SHADGT_RECORDERS): how many threads are asked to record GT7's long passes together. 1: one, as ever.
inline u32 RecordersAsked() noexcept {
    static const u32 asked = [] {
        const char* const env = std::getenv("SHADGT_RECORDERS");
        const unsigned long value = env && *env ? std::strtoul(env, nullptr, 10) : 1;
        return u32(value < 1 ? 1 : value > 64 ? 64 : value);
    }();
    return asked;
}

} // namespace Common