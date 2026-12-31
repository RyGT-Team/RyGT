// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>

#include "common/types.h"

namespace Native {

/// Whether CPU code may read the range.
bool Readable(const void* address, size_t size);
/// NAT-106: how many bytes from the start of the range the CPU can read.
u64 ReadablePrefix(const void* address, u64 size);
/// Memory leaves the readable cache after an unmap, remap, or guest protection change.
void ForgetReadable(u64 address, u64 size);

} // namespace Native
