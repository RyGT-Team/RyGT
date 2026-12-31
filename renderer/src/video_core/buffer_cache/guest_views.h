// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace VideoCore {

/// The base of the guest view (allocation) holding the address, or 0.
VAddr GuestViewBase(VAddr address);
/// The end of that view (walked up to max_size), or 0.
VAddr GuestViewEnd(VAddr base, u64 max_size);

} // namespace VideoCore
