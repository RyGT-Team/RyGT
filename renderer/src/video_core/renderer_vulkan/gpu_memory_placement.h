// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Vulkan {

/// FIX-SGT-291 (VRAM-SHARED-001): an integrated GPU whose device-local memory is a small
/// fraction of what the driver lets the process allocate is a unified-memory device with a
/// carve-out: the device-local heaps are the carve-out, and the big heap that is not device-local
/// is where the GPU's memory really is. AMD's APUs on Windows report two 256 MB device-local heaps
/// (driver budget 243 MB each) and a 15 GB heap that is not device-local. GT7 filled the carve-out
/// with 3.1 GB of images and buffers, the driver then refused allocations of 60 KB and more
/// (VK_ERROR_OUT_OF_DEVICE_MEMORY from vkCreateImage/vkCreateBuffer), and the renderer stopped at
/// NAT-100 with 13 GB of that big heap unused. On such a device GPU resources are allocated from
/// the shared heap; on a discrete card, and on an integrated GPU whose one device-local heap is
/// most of the budget (Intel), placement stays as it was.
constexpr bool UsesSharedMemoryHeaps(bool integrated, u64 device_local_bytes, u64 total_bytes) {
    return integrated && device_local_bytes != 0 && device_local_bytes < total_bytes / 4;
}

} // namespace Vulkan
