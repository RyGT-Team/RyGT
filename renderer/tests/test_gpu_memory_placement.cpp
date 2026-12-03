// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/gpu_memory_placement.h"

namespace {
constexpr u64 MB(u64 megabytes) {
    return megabytes << 20;
}
} // Anonymous namespace

// FIX-SGT-291 (VRAM-SHARED-001): where GPU resources go, from the memory heaps.
TEST(GpuMemoryPlacement, AmdApuUsesTheSharedHeap) {
    // GT7's crash: two 256 MB device-local heaps, a 15.8 GB heap that is not device-local.
    EXPECT_TRUE(Vulkan::UsesSharedMemoryHeaps(true, MB(512), MB(15487)));
}

TEST(GpuMemoryPlacement, IntelIgpuKeepsItsOneHeap) {
    // One device-local heap that is most of the budget: nothing to gain from moving.
    EXPECT_FALSE(Vulkan::UsesSharedMemoryHeaps(true, MB(7936), MB(8000)));
}

TEST(GpuMemoryPlacement, DiscreteCardKeepsVideoMemory) {
    // A discrete card's device-local heap is its video memory; the other heap is over PCIe.
    EXPECT_FALSE(Vulkan::UsesSharedMemoryHeaps(false, MB(6144), MB(6144)));
}

TEST(GpuMemoryPlacement, IgpuWithNoDeviceLocalHeapIsLeftAlone) {
    EXPECT_FALSE(Vulkan::UsesSharedMemoryHeaps(true, 0, MB(8000)));
}

TEST(GpuMemoryPlacement, SharedHeapsNeedTheCarveOutToBeUnderAQuarter) {
    EXPECT_FALSE(Vulkan::UsesSharedMemoryHeaps(true, MB(2500), MB(10000)));
    EXPECT_TRUE(Vulkan::UsesSharedMemoryHeaps(true, MB(2400), MB(10000)));
}
