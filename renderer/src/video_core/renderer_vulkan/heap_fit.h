// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <span>
#include <unordered_map>

#include "common/types.h"

namespace Vulkan {

/// FIX-GT7-951: whether each of a SPIR-V module's resources is of the kind that the bindless heap (vk_bindless_heap.h, the only set then)
/// has at its place: sampled images at 0, storage images at 1, samplers at 2, storage buffers at 3, uniform buffers at 4. One that is not
/// reads another kind's descriptor: a picture's as an address, for one, which can hang the card. True where nothing is bound.
inline bool FitsHeap(std::span<const u32> code) {
    if (code.size() <= 5 || code[0] != 0x07230203) return false;
    enum Kind : u32 { Sampled, Storage, Sampler, Buffer, Window, Other };
    struct Type {
        u32 op = 0, inner = 0, sampled = 0;
    };
    std::unordered_map<u32, Type> types;
    std::unordered_map<u32, u32> sets, bindings;
    std::unordered_map<u32, bool> old_buffers; // BufferBlock: a storage buffer of class Uniform
    for (size_t at = 5; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at) return false;
        const auto word = [&](u32 i) { return i < words ? code[at + i] : 0u; };
        switch (op) {
        case 71: // OpDecorate
            if (word(2) == 34) sets[word(1)] = word(3);
            if (word(2) == 33) bindings[word(1)] = word(3);
            if (word(2) == 3) old_buffers[word(1)] = true;
            break;
        case 25: // OpTypeImage
            types[word(1)] = {op, 0, word(7)};
            break;
        case 26: // OpTypeSampler
        case 27: // OpTypeSampledImage
        case 30: // OpTypeStruct
            types[word(1)] = {op};
            break;
        case 28: // OpTypeArray
        case 29: // OpTypeRuntimeArray
            types[word(1)] = {op, word(2)};
            break;
        case 32: // OpTypePointer
            types[word(1)] = {op, word(3)};
            break;
        case 59: { // OpVariable
            const u32 id = word(2), storage = word(3);
            if (storage != 0 && storage != 2 && storage != 12) break; // UniformConstant, Uniform, StorageBuffer
            u32 of = types[word(1)].inner;
            while (types[of].op == 28 || types[of].op == 29) of = types[of].inner;
            const Type& type = types[of];
            Kind kind = Other;
            if (type.op == 25) kind = type.sampled == 2 ? Storage : Sampled;
            else if (type.op == 26) kind = Sampler;
            else if (type.op == 30) kind = storage == 12 || old_buffers.contains(of) ? Buffer : Window;
            const auto set = sets.find(id), binding = bindings.find(id);
            if (set == sets.end() || binding == bindings.end() || set->second != 0 || binding->second != u32(kind)) return false;
            break;
        }
        case 54: // OpFunction: what is bound was named before
            return true;
        default:
            break;
        }
        at += words;
    }
    return true;
}

} // namespace Vulkan
