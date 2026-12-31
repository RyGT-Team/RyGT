// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FIX-GT7-997: a pixel shader of ours in place of one of the game's with SHADGT_BINDLESS=1. Everything lies in the one heap
// (vk_bindless_heap.h); the slots are in the pixel stage's table, whose place is in the push constants (PushData::BindlessTableByte):
// two rows, then four words a buffer (slot, first byte, size, 3), then a word a picture and a sampler.
// AT(n): the word of what binding n is with descriptor sets. RytyVr::OnHeap puts the true number in.
// VR_HEAP=1: the shader's constants are a buffer of the heap; 2: the game's shader reads its flattened constants by their address, which
// lies in the first row (EmitContext::DefineFlatConstants).
#extension GL_EXT_nonuniform_qualifier : require // (arrays without a size; every index here is the same for the whole draw)
#if VR_HEAP == 2
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer HeapConstants { uint data[]; };
#endif

layout(push_constant) uniform Push {
    layout(offset = 32) uvec2 heap_table; // window, byte in it
};
layout(set = 0, binding = 0) uniform texture2D heap_pictures[];
layout(set = 0, binding = 2) uniform sampler heap_samplers[];
#if VR_HEAP == 1
layout(set = 0, binding = 3, std430) readonly buffer HeapBuffer { uint data[]; } heap_buffers[];
#endif
layout(set = 0, binding = 4, std140) uniform HeapWindow { uvec4 data[4096]; } heap_windows[];

uint HeapWord(uint word) {
    return heap_windows[heap_table.x].data[(heap_table.y >> 4) + (word >> 2)][word & 3u];
}
#define AT(binding) HeapWord(0x5eed0000u + binding)

#if VR_HEAP == 2
float C(uint index) {
    return uintBitsToFloat(HeapConstants(uvec2(HeapWord(8u), HeapWord(9u))).data[index]);
}
#else
float C(uint index) { // the first buffer's; past its end 0, as in the game's shaders
    return index * 4u + 4u <= HeapWord(10u) ? uintBitsToFloat(heap_buffers[HeapWord(8u)].data[(HeapWord(9u) >> 2) + index]) : 0.0;
}
#endif
