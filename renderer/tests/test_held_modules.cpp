// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/held_modules.h"

// FIX-SGT-609
TEST(HeldModules, OneNoLibraryNeedsGoesAtOnce) {
    Vulkan::HeldModules<int> held;
    EXPECT_TRUE(held.LetGo(1));
    held.Hold(2);
    EXPECT_TRUE(held.LetGo(1));
}

TEST(HeldModules, GoesWithItsLastLibrary) {
    Vulkan::HeldModules<int> held;
    held.Hold(1);
    held.Hold(1);
    EXPECT_FALSE(held.LetGo(1)) << "a link may still read it";
    EXPECT_FALSE(held.Release(1));
    EXPECT_TRUE(held.Release(1)) << "destroyed once, here";
    EXPECT_TRUE(held.LetGo(1)) << "the handle is another shader's now";
}

TEST(HeldModules, StaysWhileItIsInUseElsewhere) {
    Vulkan::HeldModules<int> held;
    held.Hold(1);
    EXPECT_FALSE(held.Release(1)) << "its pipeline cache entry still has it";
    held.Hold(1);
    EXPECT_FALSE(held.LetGo(1));
    EXPECT_TRUE(held.Release(1));
}
