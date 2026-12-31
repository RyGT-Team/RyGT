// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Vulkan {

/// The native renderer is the only one (PERF-SGT-590 took the old one out).
constexpr bool NativeModeRequested() {
    return true;
}

} // namespace Vulkan
