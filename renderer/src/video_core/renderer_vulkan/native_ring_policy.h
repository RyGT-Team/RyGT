// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace Vulkan {
// Diagnostic A/B alternates only in diagnostic builds.
constexpr bool NativeRingWindow(bool diagnostics, bool compare, std::uint64_t window) {
    return !diagnostics || !compare || window % 2 != 0;
}

constexpr bool NativeBeginAheadAllowed(bool intel, bool worker, bool has_list,
                                       bool ring_available) {
    return !intel && !worker && !has_list && !ring_available;
}
}
