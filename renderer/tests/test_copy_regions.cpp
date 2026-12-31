// SPDX-License-Identifier: GPL-2.0-or-later

#include <vector>
#include <gtest/gtest.h>
#include "ryty_gpu/native/rhi/copy_regions.h"

using namespace Native::Rhi;

namespace {
std::vector<BufferImageCopy> Levels(u32 width, u32 height, u32 mips, u32 layers = 1) {
    std::vector<BufferImageCopy> out;
    for (u32 m = 0; m < mips; ++m) {
        out.push_back({.mip = m, .layers = layers, .extent = {std::max(width >> m, 1u), std::max(height >> m, 1u), 1}});
    }
    return out;
}
ImageDesc Picture(u32 width, u32 height, u32 mips, u32 format = 100) { // R32_SFLOAT
    return {.format = static_cast<Format>(format), .width = width, .height = height, .mips = mips};
}
} // namespace

TEST(CopyRegions, APictureTakesItsOwnLevels) {
    EXPECT_EQ(RegionOutside(Picture(512, 256, 10), Levels(512, 256, 10)), nullptr);
    EXPECT_EQ(RegionOutside(Picture(1, 1, 1), Levels(1, 1, 1)), nullptr);
    EXPECT_EQ(RegionOutside(Picture(100, 60, 6, 145), Levels(100, 60, 6)), nullptr); // BC7
}

// GT7 lost the device with these ten levels.
TEST(CopyRegions, TenLevelsDoNotFitASmallerImage) {
    const auto levels = Levels(512, 256, 10);
    EXPECT_EQ(RegionOutside(Picture(64, 20, 1), levels), &levels[0]);
    EXPECT_EQ(RegionOutside(Picture(512, 256, 1), levels), &levels[1]);
    EXPECT_EQ(RegionOutside(Picture(512, 128, 10), levels), &levels[0]);
}

TEST(CopyRegions, LayersAndDepth) {
    ImageDesc image = Picture(64, 64, 1);
    image.layers = 4;
    EXPECT_EQ(RegionOutside(image, Levels(64, 64, 1, 4)), nullptr);
    EXPECT_NE(RegionOutside(image, Levels(64, 64, 1, 5)), nullptr);
    ImageDesc volume = Picture(30, 17, 1);
    volume.dim = ImageDim::D3;
    volume.depth = 16;
    std::vector<BufferImageCopy> slices{{.extent = {30, 17, 16}}};
    EXPECT_EQ(RegionOutside(volume, slices), nullptr);
    slices[0].offset[2] = 1;
    EXPECT_NE(RegionOutside(volume, slices), nullptr);
}

TEST(CopyRegions, OnlyBlocksReachPastTheEdge) {
    std::vector<BufferImageCopy> one{{.extent = {8, 8, 1}}};
    EXPECT_EQ(RegionOutside(Picture(6, 6, 1, 145), one), nullptr);
    EXPECT_NE(RegionOutside(Picture(6, 6, 1), one), nullptr);
}
