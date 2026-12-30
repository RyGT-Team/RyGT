// SPDX-FileCopyrightText: Copyright 2026 RyGT
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <utility>
#include <boost/container/static_vector.hpp>
#include <vulkan/vulkan.hpp> // vk_common.h first, where that is used

#include "common/types.h"

namespace Vulkan {

/// OPT-005: the vertex input layout, vertex buffers and index buffer last recorded in a command
/// list (the same ones are not recorded again).
struct VertexBindMemory {
    /// Cleared where a list starts, or something else bound its own: the rest may not be bound now.
    bool vertex_state_known = false;
    boost::container::static_vector<vk::VertexInputBindingDescription2EXT, 32> input_bindings;
    boost::container::static_vector<vk::VertexInputAttributeDescription2EXT, 32> attributes;
    boost::container::static_vector<vk::Buffer, 32> vertex_buffers;
    boost::container::static_vector<vk::DeviceSize, 32> vertex_offsets;
    boost::container::static_vector<vk::DeviceSize, 32> vertex_sizes;
    boost::container::static_vector<vk::DeviceSize, 32> vertex_strides;
    u32 vertex_layout = 0; ///< FEAT-SGT-090: input_bindings and attributes are this one (0: ?)
    vk::Buffer index_buffer{};
    u64 index_offset = 0;
    vk::IndexType index_type = vk::IndexType::eUint32;

    /// Called by a draw about to record its own; returns whether the rest was known.
    /// FIX-SGT-538 (RyGT #149): what was not known is forgotten here. A draw without indices (or
    /// without vertex buffers) records none, so the ones of the list before stayed, and counted as
    /// this list's from then on: the next draw with the same ones didn't bind them, and drew with
    /// nothing bound. An RX 580 hung on that.
    bool Know() {
        const bool known = std::exchange(vertex_state_known, true);
        if (!known) {
            vertex_buffers.clear();
            vertex_offsets.clear();
            vertex_sizes.clear();
            vertex_strides.clear();
            vertex_layout = 0;
            index_buffer = vk::Buffer{};
        }
        return known;
    }

    /// Whether these indices are to be bound; notes them as bound if so.
    bool TakeIndices(vk::Buffer buffer, u64 offset, vk::IndexType type) {
        if (vertex_state_known && index_buffer == buffer && index_offset == offset &&
            index_type == type) {
            return false;
        }
        index_buffer = buffer;
        index_offset = offset;
        index_type = type;
        return true;
    }
};

} // namespace Vulkan
