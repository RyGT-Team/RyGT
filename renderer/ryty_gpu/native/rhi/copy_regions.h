// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <span>
#include "ryty_gpu/native/rhi/rhi.h"

namespace Native::Rhi {

/// FIX-SGT-517: the first region of a copy that reaches outside the image, or null when all lie inside. Such a copy writes to
/// memory that is not the image's: the device is lost ("write invalid"). A block-compressed level may be copied up to the
/// edge of its last block.
inline const BufferImageCopy* RegionOutside(const ImageDesc& image, std::span<const BufferImageCopy> regions) {
    const u32 format = static_cast<u32>(image.format); // a VkFormat
    const u32 block = format >= 131 && format <= 156 ? 4 : format >= 157 && format <= 184 ? 12 : 1; // BC and ETC2/EAC; ASTC
    const u32 mips = std::max(image.mips, 1u);
    const u32 layers = image.dim == ImageDim::D3 ? 1 : std::max(image.layers, 1u);
    const std::array<u32, 3> size{image.width, image.height, image.dim == ImageDim::D3 ? image.depth : 1};
    for (const BufferImageCopy& region : regions) {
        bool inside = region.mip < mips && region.layers != 0 && u64(region.base_layer) + region.layers <= layers;
        for (u32 axis = 0; inside && axis < 3; ++axis) {
            const u32 level = std::max(size[axis] >> region.mip, 1u);
            const u64 edge = axis == 2 ? level : (u64(level) + block - 1) / block * block;
            inside = region.offset[axis] >= 0 && u64(region.offset[axis]) + region.extent[axis] <= edge;
        }
        if (!inside) return &region;
    }
    return nullptr;
}

} // namespace Native::Rhi
