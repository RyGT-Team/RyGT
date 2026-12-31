// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/types.h"

namespace Vulkan::RytyVr {

/// PERF-GT7-1155: whether a shader's flat words are read through its flat pointer only: made in main from the two words of its
/// table row, the pointer used by nothing but the access chains (looked at by the caller) and the words by nothing else.
inline bool OnlyThroughThePointer(std::span<const u32> code, const std::unordered_set<u32>& made, size_t pointer_at, size_t prologue, u32 wide_type,
                                  const std::unordered_map<u32, size_t>& widened, const std::unordered_map<u32, size_t>& sums) {
    if (made.size() != 1 || pointer_at < prologue || wide_type == 0 || (code[pointer_at] >> 16) != 4) return false;
    // address = lo | hi << 32
    const auto sum = sums.find(code[pointer_at + 3]);
    if (sum == sums.end() || (code[sum->second] & 0xffff) != 197 || code[sum->second + 1] != wide_type) return false;
    const auto low = widened.find(code[sum->second + 3]), shift = sums.find(code[sum->second + 4]);
    if (low == widened.end() || shift == sums.end() || (code[shift->second] & 0xffff) != 196) return false;
    const auto high = widened.find(code[shift->second + 3]);
    if (high == widened.end()) return false;
    const u32 words[2] = {code[low->second + 3], code[high->second + 3]}, pointer = *made.begin();
    for (size_t at = 5; at < code.size(); at += code[at] >> 16) {
        const u32 size = code[at] >> 16, op = code[at] & 0xffff;
        if (op == 113 && at != low->second && at != high->second && (code[at + 3] == words[0] || code[at + 3] == words[1])) return false;
        if (op < 54 || op == 71 || op == 72 || at == pointer_at || op == 65 || op == 66) continue; // names, types, constants, decorations
        // (Literal numbers in here can only refuse a shader for nothing.)
        for (u32 i = 1; i < size; ++i) if (code[at + i] == pointer) return false;
    }
    return true;
}

// PERF-GT7-714: GT7 draws nearly every mesh twice in a row, for the left and the right eye, and only a few numbers of the
// flat words are others: which eye, and where its camera is. The recorder puts the second draw into the first as more
// instances; here each shader reads its words by the eye. A pixel shader takes the eye from the layer it draws into, a
// vertex shader from the instance's number, if the draw says it is one for both (its first instance has bit 30 set).
// PERF-GT7-1155 (by_address): with bindless a stage has no descriptor for its flat words. Main's first block makes a pointer
// from the address in the draw's table ("flat_constants", PERF-SGT-478) and every read goes through it, so the eye's
// distance is added to that one address. Those reads are not checked against the row's size. A shader that takes its words
// any other way too (through the row, or in a function of its own) is left as it was, and its draws are not joined.
inline u32 EyesPatchCode(std::span<const u32> code, std::vector<u32>& out, bool by_address, u32 both_eyes) {
    constexpr u32 kHeader = 5;
    if (code.size() <= kHeader || code[0] != 0x07230203) return 0;
    u32 model = ~0u, entry = 0, u32_type = 0, input_pointer = 0, layer_in = 0, layer_out = 0, instance = 0;
    size_t entry_at = 0, first_type = 0, functions = 0, prologue = 0, first_memory = 0;
    bool layer_capable = false;
    std::unordered_set<u32> flats, layers, made; // made: the flat pointer
    std::unordered_map<u32, u32> numbers, pointee; // constant: value; pointer type: to
    std::unordered_set<u32> plain; // 32 bit types
    struct Read { size_t at; u32 index; };
    std::vector<Read> reads;
    std::vector<size_t> instances;
    u32 wide_type = 0;           // the 64 bit number an address is
    u32 row_reader = 0;          // a function that reads the words through the row
    size_t pointer_at = 0;       // where the flat pointer is made
    std::unordered_map<u32, size_t> widened, sums; // UConvert: where; or and shift of 64 bits: where
    u32 function = 0, most = 0;
    bool opened = false;
    for (size_t at = kHeader; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at) return 0;
        const u32* const w = &code[at];
        if (first_type == 0 && op >= 19 && op <= 39) first_type = at;
        switch (op) {
        case 14: first_memory = at; break;
        case 17: layer_capable |= w[1] == 2 || w[1] == 69; break;
        case 15:
            if (model != ~0u) return 0;
            model = w[1], entry = w[2], entry_at = at;
            if (model != 0 && model != 4) return 0;
            break;
        case 5: // OpName
            if (words == 5 && std::memcmp(w + 2, "srt_flatbuf", 12) == 0) flats.insert(w[1]);
            if (by_address && words == 6 && std::memcmp(w + 2, "flat_constants", 15) == 0) made.insert(w[1]), flats.insert(w[1]);
            if (by_address && words == 5 && std::memcmp(w + 2, "read_const", 11) == 0) row_reader = w[1]; // often there, seldom called
            break;
        case 71:
            if (words == 4 && w[2] == 11) {
                if (w[3] == 9) layers.insert(w[1]);
                if (w[3] == 43) instance = w[1];
                if (w[3] == 4425) return 0; // the first instance's number as it is
            }
            break;
        case 21: if (w[2] == 64 && w[3] == 0) wide_type = w[1]; if (w[2] == 32) { plain.insert(w[1]); if (w[3] == 0) u32_type = w[1]; } break;
        case 22: if (w[2] == 32) plain.insert(w[1]); break;
        case 32:
            pointee[w[1]] = w[3];
            if (w[2] == 1 && w[3] == u32_type && u32_type != 0) input_pointer = w[1];
            break;
        case 43: if (words == 4 && w[1] == u32_type) numbers[w[2]] = w[3]; break;
        case 59:
            if (layers.contains(w[2])) (w[3] == 1 ? layer_in : layer_out) = w[2];
            break;
        case 54:
            if (functions == 0) functions = at;
            function = w[2];
            opened = false;
            break;
        case 248:
            if (function == entry && !opened) opened = true, prologue = at + words;
            break;
        case 57:
            if (row_reader != 0 && w[3] == row_reader) return 0;
            [[fallthrough]];
        case 68:
        case 83:
            for (u32 i = 3; i < words; ++i) if (flats.contains(w[i])) return 0;
            break;
        case 61:
            if (flats.contains(w[3])) return 0;
            if (instance != 0 && w[3] == instance) {
                if (function != entry || w[1] != u32_type) return 0;
                instances.push_back(at);
            }
            break;
        case 65:
        case 66:
            if (flats.contains(w[3])) {
                const auto number = words == 6 ? numbers.find(w[5]) : numbers.end();
                if (number == numbers.end() || number->second >= 4096 || function != entry || !plain.contains(pointee[w[1]])) return 0;
                most = std::max(most, number->second);
                reads.push_back({at, number->second});
            }
            break;
        case 113: widened[w[2]] = at; break;
        case 196:
        case 197: sums[w[2]] = at; break;
        case 120:
            if (made.contains(w[2])) {
                if (pointer_at != 0 || function != entry || w[3] == 0) return 0;
                pointer_at = at;
            }
            break;
        default: break;
        }
        at += words;
        if (opened && prologue == at && at < code.size() && (code[at] & 0xffff) == 59) prologue += code[at] >> 16;
    }
    if (model == ~0u || reads.empty() || u32_type == 0 || first_type == 0 || functions == 0 || prologue == 0 || first_memory == 0) return 0;
    if (by_address && !OnlyThroughThePointer(code, made, pointer_at, prologue, wide_type, widened, sums)) return 0;
    if (model == 0 && (layer_out == 0 || instance == 0)) return 0;
    const u32 pitch = (most + 16) / 16 * 16;
    u32 next = code[3];
    out.clear();
    out.reserve(code.size() + reads.size() * 4 + 64);
    const auto put = [&](u32 op, std::initializer_list<u32> rest) {
        out.push_back(static_cast<u32>(rest.size() + 1) << 16 | op);
        out.insert(out.end(), rest);
    };
    size_t from = 0;
    const auto upto = [&](size_t at) {
        out.insert(out.end(), code.begin() + from, code.begin() + at);
        from = at;
    };
    const bool new_layer = model == 4 && layer_in == 0;
    if (new_layer) layer_in = next++;
    upto(kHeader);
    if (model == 4 && !layer_capable) put(17, {69});
    if (new_layer) { // one more in the entry point's list
        upto(entry_at);
        const u32 words = code[entry_at] >> 16;
        out.push_back((words + 1) << 16 | 15);
        out.insert(out.end(), code.begin() + entry_at + 1, code.begin() + entry_at + words);
        out.push_back(layer_in);
        from = entry_at + words;
        upto(first_type);
        put(71, {layer_in, 11, 9});
        put(71, {layer_in, 14});
    }
    upto(functions);
    if (new_layer) {
        if (input_pointer == 0) put(32, {input_pointer = next++, 1, u32_type});
        put(59, {input_pointer, layer_in, 1});
    }
    const u32 pitch_number = next++, thirty = next++, low_bits = next++;
    put(43, {u32_type, pitch_number, by_address ? pitch * 4 : pitch});
    put(43, {u32_type, thirty, 30});
    put(43, {u32_type, low_bits, both_eyes - 1});
    const u32 one_number = by_address ? next++ : 0;
    if (by_address) put(43, {u32_type, one_number, 1});
    upto(prologue);
    u32 eye = next++, number = 0;
    if (model == 4) {
        if (by_address) { // (a cube's sides are layers, too: never past the two eyes' words, which are alike there)
            const u32 layer = next++;
            put(61, {u32_type, layer, layer_in});
            put(199, {u32_type, eye, layer, one_number});
        } else {
            put(61, {u32_type, eye, layer_in});
        }
    } else {
        const u32 raw = next++, both = next++, low = next++;
        number = next++;
        put(61, {u32_type, raw, instance});
        put(194, {u32_type, both, raw, thirty});  // OpShiftRightLogical
        put(199, {u32_type, low, raw, low_bits}); // OpBitwiseAnd
        put(194, {u32_type, number, low, both});
        put(199, {u32_type, eye, low, both});
    }
    const u32 off = next++;
    put(132, {u32_type, off, eye, pitch_number}); // OpIMul
    if (by_address) { // one address, moved once
        const auto instances_to = [&](size_t end, size_t& two) {
            for (; two < instances.size() && instances[two] < end; ++two) {
                const size_t at = instances[two];
                upto(at);
                put(83, {u32_type, code[at + 2], number});
                from = at + (code[at] >> 16);
            }
        };
        size_t two = 0;
        instances_to(pointer_at, two);
        upto(pointer_at);
        const u32 wide = next++, moved = next++;
        put(113, {wide_type, wide, off});                      // OpUConvert
        put(128, {wide_type, moved, code[pointer_at + 3], wide}); // OpIAdd
        upto(pointer_at + 4);
        out.back() = moved;
        instances_to(code.size(), two);
        upto(code.size());
        out[3] = next;
        return pitch;
    }
    size_t one = 0, two = 0;
    while (one < reads.size() || two < instances.size()) {
        if (two >= instances.size() || (one < reads.size() && reads[one].at < instances[two])) {
            const size_t at = reads[one++].at;
            upto(at);
            const u32 word = next++;
            put(128, {u32_type, word, code[at + 5], off}); // OpIAdd
            upto(at + 6);
            out.back() = word;
        } else {
            const size_t at = instances[two++];
            upto(at);
            put(83, {u32_type, code[at + 2], number}); // OpCopyObject
            from = at + (code[at] >> 16);
        }
    }
    upto(code.size());
    out[3] = next;
    return pitch;
}

} // namespace Vulkan::RytyVr
