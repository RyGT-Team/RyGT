// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <type_traits>

#include "shader_recompiler/resource.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view.h"

namespace VideoCore {

/// A picture as a T#, a target or a display buffer names it (the texture cache's until PERF-SGT-590).
enum class ImageUse : u32 {
    Texture,
    Storage,
    RenderTarget,
    DepthTarget,
    VideoOut,
};

struct ImageDesc {
    ImageInfo info;
    ImageViewInfo view_info;
    ImageUse type{ImageUse::Texture};

    ImageDesc() = default;
    ImageDesc(const AmdGpu::Image& image, const Shader::ImageResource& desc)
        : info{image, desc}, view_info{image, desc},
          type{desc.is_written ? ImageUse::Storage : ImageUse::Texture} {}
    ImageDesc(const AmdGpu::ColorBuffer& buffer, AmdGpu::CbDbExtent hint)
        : info{buffer, hint}, view_info{buffer}, type{ImageUse::RenderTarget} {}
    ImageDesc(const AmdGpu::DepthBuffer& buffer, AmdGpu::DepthView view,
              AmdGpu::DepthControl ctl, VAddr htile_address, AmdGpu::CbDbExtent hint,
              bool write_buffer = false)
        : info{buffer, view.NumSlices(), htile_address, hint, write_buffer},
          view_info{buffer, view, ctl}, type{ImageUse::DepthTarget} {}
    ImageDesc(const Libraries::VideoOut::BufferAttributeGroup& group, VAddr cpu_address)
        : info{group, cpu_address}, type{ImageUse::VideoOut} {}
};
static_assert(std::is_trivially_destructible_v<ImageDesc>);

} // namespace VideoCore
