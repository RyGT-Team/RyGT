// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdlib>

#include "common/types.h"

/// PERF-GT7-1160 (SHADGT_VR_FOLD_PASS; on with NVIDIA): GT7 ends the eyes' pass some twenty times a picture for a few draws that write the depth only, or the
/// colour without the motion, and then goes on in it. Such a draw stays in the open pass: its pipeline has no format where the pass has a picture
/// it does not know, and its write masks are 0 there. Vulkan allows that with VK_EXT_dynamic_rendering_unused_attachments (vkCmdDraw 08911, 08963).
namespace Vulkan::PassFold {

/// Unset or empty: on where it has been tried, NVIDIA's own driver. With others the extension may change the key their stored pipelines are
/// named by (vkGetPipelineKeyKHR), and all would be compiled again.
constexpr bool WantedBy(const char* env, bool nvidia) noexcept {
    return env && *env ? *env != '0' : nvidia;
}
/// The device asks, for GT7 with a headset only (Instance::IsUnusedAttachmentsOn).
inline bool Wanted(bool nvidia) noexcept {
    return WantedBy(std::getenv("SHADGT_VR_FOLD_PASS"), nvidia);
}

enum class Fit : u32 {
    DepthOnly,    ///< fits: none of its colour slots has a picture
    Fewer,        ///< fits: some of the pass's colours
    Cleared,      ///< fits: the same pictures; the pass began with a clear
    Fits = Cleared,
    NoPass,       ///< none is open, or nobody noted what it draws into
    Clears,       ///< the draw's own pass would begin with a clear
    OtherDepth,   ///< or another layout of it, or none
    OtherShape,   ///< size, layers, shading rates, smoothing
    More,         ///< it has a colour the open pass lacks, or another one
    Formats,      ///< its pipeline could write a slot that has no picture of its own, or has a format there
    Samples,
    Reads,        ///< a barrier is due, or it reads what the pass draws into
    Counting,     ///< an occlusion count is open or not copied yet
    Tessellated,  ///< our tessellation ends passes itself
    Special,      ///< feedback, interface, writes to buffers, shader objects
    Count
};
constexpr bool DoesFit(Fit fit) noexcept {
    return fit <= Fit::Fits;
}

/// The eyes' own pictures; mirrors, cubes and the wet road's are smaller, shadows have other layers.
template <typename State>
constexpr bool OfEyes(const State& state) noexcept {
    return state.num_layers == 2 && state.width >= 1024 && state.height >= 1024;
}

/// Whether a draw whose own pass would be `draw` can go on in `open`. `writes[slot]`: its pipeline has a format or a write mask there.
template <typename State>
Fit Of(const State& open, const State& draw, const std::array<bool, 8>& writes) noexcept {
    const auto &now = open.depth_stencil_attachment, &own = draw.depth_stencil_attachment;
    if (own.depth_clear || own.stencil_clear) return Fit::Clears;
    for (u32 i = 0; i < draw.num_color_attachments; ++i) {
        if (draw.color_attachments[i].is_clear) return Fit::Clears;
    }
    if (!own.image_view || now.image_view != own.image_view || now.image_layout != own.image_layout || now.has_depth != own.has_depth ||
        now.has_stencil != own.has_stencil) {
        return Fit::OtherDepth;
    }
    if (open.width != draw.width || open.height != draw.height || open.num_layers != draw.num_layers || open.full_detail != draw.full_detail ||
        open.smooth != 0 || draw.smooth != 0) {
        return Fit::OtherShape;
    }
    if (draw.num_color_attachments > open.num_color_attachments) return Fit::More;
    u32 pictures = 0, all = 0;
    for (u32 i = 0; i < open.num_color_attachments; ++i) {
        const auto& there = open.color_attachments[i];
        all += bool(there.image_view);
        if (i < draw.num_color_attachments && draw.color_attachments[i].image_view) {
            const auto& mine = draw.color_attachments[i];
            if (mine.image_view != there.image_view || mine.image_layout != there.image_layout) return Fit::More;
            ++pictures;
        } else if (writes[i]) {
            return Fit::Formats;
        }
    }
    return pictures == all ? Fit::Cleared : pictures == 0 ? Fit::DepthOnly : Fit::Fewer;
}

/// A draw went on in a pass that began with a clear. Its own pass would have been noted without one, and so must this one be from now on: else a
/// later draw with the first one's targets and its clear looks like the same pass, and its clear is lost. Whether there was one.
template <typename State>
constexpr bool ForgetClears(State& open) noexcept {
    bool had = false;
    for (u32 i = 0; i < open.num_color_attachments; ++i) {
        auto& color = open.color_attachments[i];
        had |= bool(color.is_clear);
        color.is_clear = 0;
        color.clear_value = {};
    }
    auto& depth = open.depth_stencil_attachment; // (its is_clear shares the memory of has_depth)
    had |= depth.depth_clear || depth.stencil_clear;
    depth.depth_clear = depth.stencil_clear = false;
    depth.clear_value = {};
    return had;
}

} // namespace Vulkan::PassFold
