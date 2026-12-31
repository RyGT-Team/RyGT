// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// DIAG-SGT-522 (RYTY_REPLAY_BOXES=<folder>, RYTY_REPLAY_BOXES_AT=<picture>,<count>, ryty-replay only): where each draw of a few pictures of a
// flight puts its vertices, written by the card itself (transform feedback), and the depth pictures its passes leave behind. For counting how
// many draws that show nothing could have been told from their bounds. One recorder, with RYTY_REPLAY_PIXELS. The files hold what the game
// drew: they stay on the PC they were made on.
#pragma once
#ifdef RYGT_REPLAY
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan::ReplayBoxes {

inline const char* Folder() {
    static const char* const folder = std::getenv("RYTY_REPLAY_BOXES");
    return folder;
}

/// The shader with its position written to transform feedback buffer 0; false: it has none, or it is no vertex's.
inline bool Patch(std::span<const u32> code, std::vector<u32>& out) {
    if (!Folder() || code.size() < 6) return false;
    size_t capabilities = 0, entries = 0, decorated = 0;
    u32 entry = 0, position = 0;
    bool output = false;
    for (size_t at = 5; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || at + words > code.size()) return false;
        if (op == 17) capabilities = at + words;
        if (op == 15) {
            if (code[at + 1] != 0 && code[at + 1] != 2) return false; // Vertex, TessellationEvaluation
            entry = code[at + 2], entries = at + words;
        }
        if (op == 71 && words == 4 && code[at + 2] == 11 && code[at + 3] == 0) position = code[at + 1], decorated = at + words;
        if (op == 59 && position != 0 && code[at + 2] == position) output = code[at + 3] == 3;
        if (op == 54) break; // the first function
        at += words;
    }
    if (!capabilities || !entries || !decorated || !output) return false;
    out.assign(code.begin(), code.begin() + capabilities);
    out.insert(out.end(), {2u << 16 | 17, 53});                                 // OpCapability TransformFeedback
    out.insert(out.end(), code.begin() + capabilities, code.begin() + entries);
    out.insert(out.end(), {3u << 16 | 16, entry, 11});                          // OpExecutionMode Xfb
    out.insert(out.end(), code.begin() + entries, code.begin() + decorated);
    out.insert(out.end(), {4u << 16 | 71, position, 35, 0, 4u << 16 | 71, position, 36, 0, 4u << 16 | 71, position, 37, 16}); // Offset, XfbBuffer, XfbStride
    out.insert(out.end(), code.begin() + decorated, code.end());
    return true;
}

struct Place {
    u64 at, size; ///< in `Memory`
    u64 number;   ///< of the draw, or of the draws before a depth picture
    u64 frame;
    vk::Viewport view;
    u32 kind;     ///< 0: a draw, 1: a depth picture
    u32 state;    ///< topology | cull << 8 | front << 10 | func << 12 | kill << 16 | z from -1 << 17 | no z clip << 18 | tessellated << 19
    u32 width, height;
    u64 program;
    s32 cut_x, cut_y;
    u32 cut_width, cut_height;
};
static_assert(sizeof(Place) == 96);

struct Memory {
    static constexpr u64 Size = 1536ull << 20;
    vk::Buffer buffer{};
    u8* bytes = nullptr;
    u64 used = 0, first_frame = 0;
    bool failed = false;
    vk::Image depth{}; ///< of the open pass, if it wrote into it
    std::vector<Place> places;
};
inline Memory g_memory;

inline bool Now(u64 frame, vk::PhysicalDevice card, vk::Device device) {
    if (!Folder()) return false;
    auto& m = g_memory;
    static const std::pair<u64, u64> when = [] {
        const char* const env = std::getenv("RYTY_REPLAY_BOXES_AT");
        unsigned long long from = 40, count = 3;
        if (env) (void)std::sscanf(env, "%llu,%llu", &from, &count);
        return std::pair<u64, u64>{from, count};
    }();
    if (m.first_frame == 0) m.first_frame = frame;
    if (m.failed || frame < m.first_frame + when.first || frame >= m.first_frame + when.first + when.second) return false;
    if (m.bytes) return true;
    m.failed = true;
    const auto [made, buffer] = device.createBuffer({.size = Memory::Size, .usage = vk::BufferUsageFlagBits::eTransformFeedbackBufferEXT | vk::BufferUsageFlagBits::eTransferDst});
    if (made != vk::Result::eSuccess) return false;
    const auto needs = device.getBufferMemoryRequirements(buffer);
    const auto kinds = card.getMemoryProperties();
    constexpr auto wanted = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent | vk::MemoryPropertyFlagBits::eHostCached;
    for (u32 kind = 0; kind < kinds.memoryTypeCount; ++kind) {
        if (!(needs.memoryTypeBits >> kind & 1) || (kinds.memoryTypes[kind].propertyFlags & wanted) != wanted) continue;
        const auto [got, memory] = device.allocateMemory({.allocationSize = needs.size, .memoryTypeIndex = kind});
        if (got != vk::Result::eSuccess || device.bindBufferMemory(buffer, memory, 0) != vk::Result::eSuccess) return false;
        const auto [mapped, pointer] = device.mapMemory(memory, 0, VK_WHOLE_SIZE);
        if (mapped != vk::Result::eSuccess) return false;
        m.buffer = buffer, m.bytes = static_cast<u8*>(pointer);
        std::memset(m.bytes, 0xff, Memory::Size); // not a number: nothing was written there
        m.failed = false;
        std::fprintf(stderr, "[boxes] from picture %llu on\n", (unsigned long long)frame);
        return true;
    }
    return false;
}
inline std::optional<u64> Take(u64 size) {
    auto& m = g_memory;
    const u64 at = (m.used + 255) & ~u64{255};
    if (at + size > Memory::Size) return std::nullopt;
    m.used = at + size;
    return at;
}
/// The open pass has ended; `draws` so far.
template <typename Cmd>
void PassEnded(const Cmd& cmd, u64 frame, u64 draws, u32 width, u32 height) {
    auto& m = g_memory;
    const vk::Image depth = std::exchange(m.depth, vk::Image{});
    if (!depth || width != 1920 || height != 1080) return;
    const auto at = Take(u64{width} * height * 4);
    if (!at) return;
    m.places.push_back({*at, u64{width} * height * 4, draws, frame, {}, 1, 0, width, height, 0, 0, 0, 0, 0});
    cmd.Invoke([=, buffer = m.buffer](vk::CommandBuffer list) {
        const vk::MemoryBarrier2 all{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                     .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
        const vk::BufferImageCopy copy{.bufferOffset = *at, .imageSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1}, .imageExtent = {width, height, 1}};
        list.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &all});
        list.copyImageToBuffer(depth, vk::ImageLayout::eGeneral, buffer, copy);
        list.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &all});
    });
}
/// The card is through with everything.
inline void Tell() {
    auto& m = g_memory;
    if (!m.bytes) return;
    const auto write = [](const char* name, const void* bytes, size_t size) {
        if (std::FILE* const out = std::fopen((std::string{Folder()} + "/" + name).c_str(), "wb")) std::fwrite(bytes, 1, size, out), std::fclose(out);
    };
    write("places.bin", m.places.data(), m.places.size() * sizeof(Place));
    write("positions.bin", m.bytes, m.used);
    std::fprintf(stderr, "[boxes] %zu draws and depth pictures, %llu MB\n", m.places.size(), (unsigned long long)(m.used >> 20));
}

} // namespace Vulkan::ReplayBoxes
#endif