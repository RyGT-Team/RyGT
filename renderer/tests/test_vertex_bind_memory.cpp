// SPDX-FileCopyrightText: Copyright 2026 RyGT
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>
#include "video_core/renderer_vulkan/vertex_bind_memory.h"

namespace {

vk::Buffer MakeBuffer(u64 value) {
    return vk::Buffer{reinterpret_cast<VkBuffer>(value)};
}

constexpr auto Index16 = vk::IndexType::eUint16;
constexpr auto Index32 = vk::IndexType::eUint32;

} // namespace

TEST(VertexBindMemory, TheSameIndicesAreBoundOnceInAList) {
    Vulkan::VertexBindMemory memory;
    EXPECT_FALSE(memory.Know());
    EXPECT_TRUE(memory.TakeIndices(MakeBuffer(1), 64, Index16));
    EXPECT_TRUE(memory.Know());
    EXPECT_FALSE(memory.TakeIndices(MakeBuffer(1), 64, Index16));
    EXPECT_TRUE(memory.TakeIndices(MakeBuffer(2), 64, Index16));
    EXPECT_TRUE(memory.TakeIndices(MakeBuffer(2), 128, Index16));
    EXPECT_TRUE(memory.TakeIndices(MakeBuffer(2), 128, Index32));
    EXPECT_FALSE(memory.TakeIndices(MakeBuffer(2), 128, Index32));
}

// FIX-SGT-538: a list that starts with a draw without indices, then draws the last list's.
TEST(VertexBindMemory, ANewListBindsIndicesAfterADrawWithoutAny) {
    Vulkan::VertexBindMemory memory;
    memory.Know();
    EXPECT_TRUE(memory.TakeIndices(MakeBuffer(1), 64, Index16));

    memory.vertex_state_known = false; // the next list
    EXPECT_FALSE(memory.Know());       // a draw without indices
    EXPECT_TRUE(memory.Know());        // the indexed one
    EXPECT_TRUE(memory.TakeIndices(MakeBuffer(1), 64, Index16));
}

// The same for vertex buffers, after a draw that has none.
TEST(VertexBindMemory, ANewListForgetsVertexBuffers) {
    Vulkan::VertexBindMemory memory;
    memory.Know();
    memory.vertex_buffers.push_back(MakeBuffer(1));
    memory.vertex_offsets.push_back(64);
    memory.vertex_sizes.push_back(256);
    memory.vertex_strides.push_back(16);
    memory.vertex_layout = 3;
    EXPECT_TRUE(memory.Know());
    EXPECT_EQ(memory.vertex_buffers.size(), 1u); // kept within a list

    memory.vertex_state_known = false;
    EXPECT_FALSE(memory.Know());
    EXPECT_TRUE(memory.vertex_buffers.empty());
    EXPECT_TRUE(memory.vertex_offsets.empty());
    EXPECT_TRUE(memory.vertex_sizes.empty());
    EXPECT_TRUE(memory.vertex_strides.empty());
    EXPECT_EQ(memory.vertex_layout, 0u);
}

// A repeated draw binds its indices without asking Know() first.
TEST(VertexBindMemory, IndicesAreBoundWhileNothingIsKnown) {
    Vulkan::VertexBindMemory memory;
    memory.Know();
    EXPECT_TRUE(memory.TakeIndices(MakeBuffer(1), 64, Index16));
    memory.vertex_state_known = false;
    EXPECT_TRUE(memory.TakeIndices(MakeBuffer(1), 64, Index16));
}
