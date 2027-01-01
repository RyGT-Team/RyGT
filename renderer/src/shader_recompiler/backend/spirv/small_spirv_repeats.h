// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/types.h"

// PERF-SGT-606: a value a shader works out a second time, where the first one is there on every way to it, is the first one; and
// constants and types nothing uses go. What can't change a result only: no reads of memory that may be written, no derivatives, no samples.
// An instruction this file does not know keeps every value it may name as it was.
namespace Shader::Backend::SPIRV::SmallSpirv {

namespace detail {
/// Where an instruction names values: the words [from, to) and, for a picture's operands, those behind the mask at `mask`.
struct Operands {
    u32 from = 0, to = 0, mask = 0;
    bool known = true;
};

inline Operands ValuesOf(std::span<const u32> in) {
    const u32 op = in[0] & 0xffff, n = u32(in.size());
    if ((op >= 109 && op <= 205) || (op >= 207 && op <= 215) || (op >= 227 && op <= 242 && op != 228)) return {3, n};
    switch (op) {
    case 1: case 54: case 55: case 56: case 59: case 246: case 247: case 248: case 249: case 252: case 253: case 255: case 4416: case 5380:
        return {}; // OpUndef, a function's head, parameters and end, variables, merges, labels, branches, ends
    case 57: case 60: case 65: case 66: case 77: case 80: case 83: case 100: case 103: case 104: case 105: case 106: case 107: case 245: return {3, n};
    case 12: return {5, n}; // OpExtInst
    case 61: case 81: return {3, 4}; // OpLoad, OpCompositeExtract: literals behind it
    case 62: return {1, 3}; // OpStore
    case 79: case 82: case 86: return {3, 5};
    case 87: case 88: case 91: case 92: case 95: case 98: return {3, 5, 5}; // samples, fetch, read
    case 89: case 90: case 93: case 94: case 96: case 97: return {3, 6, 6}; // with a depth or a component
    case 99: return {1, 4, 4}; // OpImageWrite
    case 224: case 225: case 228: return {1, n}; // barriers, OpAtomicStore
    case 250: case 251: case 254: return {1, 2}; // OpBranchConditional, OpSwitch, OpReturnValue
    default: return {0, 0, 0, false};
    }
}

template <typename Visit>
void EachValue(std::span<u32> in, const Operands& of, Visit&& visit) {
    const u32 n = u32(in.size());
    for (u32 i = of.from; i < of.to && i < n; ++i) visit(in[i]);
    for (u32 i = of.mask + 1; of.mask != 0 && i < n; ++i) visit(in[i]);
}

/// The same operands give the same value, wherever it is worked out.
inline bool Pure(std::span<const u32> in, u32 glsl) {
    const u32 op = in[0] & 0xffff;
    if (op == 12) {
        const u32 number = in.size() > 4 ? in[4] : 0;
        return in[3] == glsl && glsl != 0 && number != 0 && number <= 81 && number != 35 && number != 51 && (number < 76 || number > 78);
    }
    return (op >= 109 && op <= 205 && op != 119) || op == 65 || op == 77 || op == 79 || op == 80 || op == 81 || op == 86;
}

struct Key {
    std::vector<u32> words;
    bool operator==(const Key&) const = default;
};
struct KeyHash {
    size_t operator()(const Key& key) const noexcept {
        u64 hash = 0xcbf29ce484222325ull;
        for (const u32 word : key.words) hash = (hash ^ word) * 0x100000001b3ull, hash ^= hash >> 29;
        return size_t(hash);
    }
};
} // namespace detail

/// Values worked out again become the first ones. False (nothing changed) for none, or words that are not a whole module.
inline bool JoinRepeats(std::vector<u32>& code) {
    using namespace detail;
    constexpr size_t Header = 5;
    constexpr u32 None = ~0u;
    if (code.size() <= Header) return false;
    const u32 bound = code[3];
    if (bound > code.size() * 4) return false;
    std::vector<u32> starts;
    for (size_t at = Header; at < code.size();) {
        const u32 words = code[at] >> 16;
        if (words == 0 || words > code.size() - at) return false;
        starts.push_back(u32(at));
        at += words;
    }
    const auto ins = [&](u32 number) { return std::span<u32>{code}.subspan(starts[number], code[starts[number]] >> 16); };

    struct Block {
        u32 label, first, last; // instructions behind the label
        std::vector<u32> next, from;
        u32 order = None, above = None; // in reverse post order; the block every way to it comes through last
    };
    std::vector<Block> blocks;
    std::vector<std::pair<u32, u32>> functions; // blocks [first, last)
    std::unordered_map<u32, u32> block_of, pointer_storage, type_of;
    std::vector<u8> keeps(bound), exact(bound); // decorated, or named by what is not known; NoContraction
    u32 glsl = 0;
    bool inside = false;
    for (u32 i = 0; i < starts.size(); ++i) {
        const auto in = ins(i);
        const u32 op = in[0] & 0xffff;
        if (!inside) {
            if (op == 11 && in.size() >= 6 && std::string_view{reinterpret_cast<const char*>(&in[2])} == "GLSL.std.450") glsl = in[1];
            if (op == 32) pointer_storage[in[1]] = in[2];
            if (op == 59) type_of[in[2]] = in[1];
            if (op == 71 && in[1] < bound) (in.size() == 3 && in[2] == 42 ? exact : keeps)[in[1]] = 1;
            if (op == 73 || op == 74 || op == 75) return false; // grouped already
        }
        if (op == 54) {
            inside = true;
            functions.emplace_back(u32(blocks.size()), u32(blocks.size()));
        } else if (op == 56) {
            inside = false;
            functions.back().second = u32(blocks.size());
        } else if (inside && op == 248) {
            block_of[in[1]] = u32(blocks.size());
            blocks.push_back({in[1], i + 1, i + 1});
        } else if (inside && !blocks.empty() && functions.back().first < blocks.size()) {
            blocks.back().last = i + 1;
        }
        if (inside) {
            const auto of = ValuesOf(in);
            if (!of.known) {
                for (const u32 word : in.subspan(1)) {
                    if (word < bound) keeps[word] = 1;
                }
            } else if (in.size() > 2 && op != 62 && op != 99 && op != 228 && op != 224 && op != 225 && op != 246 && op != 250 && op != 251) {
                type_of[in[2]] = in[1];
            }
        }
    }
    if (inside) return false;
    for (Block& block : blocks) {
        if (block.first == block.last) return false;
        const auto end = ins(block.last - 1);
        const auto to = [&](u32 label) {
            const auto it = block_of.find(label);
            if (it != block_of.end()) block.next.push_back(it->second);
        };
        switch (end[0] & 0xffff) {
        case 249: to(end[1]); break;
        case 250: to(end[2]), to(end[3]); break;
        case 251:
            to(end[2]);
            for (size_t i = 4; i < end.size(); i += 2) to(end[i]);
            break;
        case 252: case 253: case 254: case 255: case 4416: break;
        default: return false;
        }
    }

    std::vector<u32> same(bound, None), made_at(bound, None);
    std::vector<u8> gone(starts.size());
    std::vector<std::unordered_map<Key, u32, KeyHash>> seen(blocks.size());
    const auto now = [&](u32 id) { return id < bound && same[id] != None ? same[id] : id; };
    size_t joined = 0;
    for (const auto& [first, last] : functions) {
        if (first == last) continue;
        std::vector<u32> order; // post order
        std::vector<std::pair<u32, u32>> stack{{first, 0}};
        std::vector<u8> visited(last - first);
        visited[0] = 1;
        while (!stack.empty()) {
            auto& [block, step] = stack.back();
            if (step < blocks[block].next.size()) {
                const u32 to = blocks[block].next[step++];
                if (to < first || to >= last) return false;
                if (!visited[to - first]) visited[to - first] = 1, stack.emplace_back(to, 0);
            } else {
                order.push_back(block);
                stack.pop_back();
            }
        }
        std::ranges::reverse(order);
        for (u32 i = 0; i < order.size(); ++i) blocks[order[i]].order = i;
        for (const u32 block : order) {
            for (const u32 to : blocks[block].next) blocks[to].from.push_back(block);
        }
        blocks[first].above = first;
        for (bool changed = true; changed;) {
            changed = false;
            for (const u32 block : std::span{order}.subspan(1)) {
                u32 above = None;
                for (const u32 from : blocks[block].from) {
                    if (blocks[from].above == None) continue;
                    u32 other = from;
                    if (above == None) above = from;
                    while (above != other) {
                        while (blocks[above].order > blocks[other].order) above = blocks[above].above;
                        while (blocks[other].order > blocks[above].order) other = blocks[other].above;
                    }
                }
                if (blocks[block].above != above) blocks[block].above = above, changed = true;
            }
        }
        for (const u32 number : order) {
            for (u32 i = blocks[number].first; i < blocks[number].last; ++i) {
                const auto in = ins(i);
                const u32 op = in[0] & 0xffff;
                if (in.size() < 4) continue;
                if (in[2] < bound) made_at[in[2]] = i;
                bool here_only = op == 86; // a picture with its sampler is for its own block
                if (op == 61) { // OpLoad of what no shader writes: inputs, uniforms, push constants; pictures and samplers in their block
                    const auto type = type_of.find(in[3]);
                    const auto storage = type == type_of.end() ? pointer_storage.end() : pointer_storage.find(type->second);
                    if (in.size() != 4 || storage == pointer_storage.end() || storage->second > 9 || (storage->second > 2 && storage->second != 9)) continue;
                    here_only = storage->second == 0;
                } else if (!Pure(in, glsl)) {
                    continue;
                }
                if (in[2] >= bound || keeps[in[2]]) continue;
                const auto of = ValuesOf(in);
                Key key{{in.begin(), in.end()}};
                key.words[2] = exact[in[2]];
                EachValue(key.words, of, [&](u32& id) { id = now(id); });
                u32 found = None;
                if (op == 81 && in.size() == 5) { // a part of what was just put together from single values
                    const u32 whole = key.words[3];
                    if (whole < bound && made_at[whole] != None) {
                        const auto put = ins(made_at[whole]);
                        if ((put[0] & 0xffff) == 80 && in[4] + 3 < put.size()) {
                            const u32 part = now(put[in[4] + 3]);
                            const auto type = type_of.find(part);
                            if (type != type_of.end() && type->second == in[1]) found = part;
                        }
                    }
                } else if (op == 124 && key.words[3] < bound && made_at[key.words[3]] != None) { // there and back again
                    const auto back = ins(made_at[key.words[3]]);
                    if ((back[0] & 0xffff) == 124) {
                        const u32 from = now(back[3]);
                        const auto type = type_of.find(from);
                        if (type != type_of.end() && type->second == in[1]) found = from;
                    }
                }
                for (u32 block = number; found == None;) {
                    if (const auto it = seen[block].find(key); it != seen[block].end()) found = it->second;
                    if (here_only || block == first) break;
                    block = blocks[block].above;
                }
                if (found == None) {
                    seen[number].emplace(std::move(key), in[2]);
                    continue;
                }
                same[in[2]] = found;
                gone[i] = 1;
                ++joined;
            }
        }
    }
    if (joined == 0) return false;

    std::vector<u32> out(code.begin(), code.begin() + Header);
    out.reserve(code.size());
    inside = false;
    for (u32 i = 0; i < starts.size(); ++i) {
        const auto in = ins(i);
        const u32 op = in[0] & 0xffff;
        inside |= op == 54;
        if (gone[i] || (!inside && (op == 71 || op == 5) && in[1] < bound && same[in[1]] != None)) continue;
        if (inside) EachValue(in, ValuesOf(in), [&](u32& id) { id = now(id); });
        out.insert(out.end(), in.begin(), in.end());
    }
    code = std::move(out);
    return true;
}

/// Constants and types nothing names any more go. A literal that looks like one only keeps it.
inline bool DropUnused(std::vector<u32>& code) {
    constexpr size_t Header = 5;
    if (code.size() <= Header) return false;
    const u32 bound = code[3];
    if (bound > code.size() * 4) return false;
    std::vector<u32> named(bound);
    struct Made {
        size_t at;
        u32 id;
    };
    std::vector<Made> made;
    for (size_t at = Header; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at) return false;
        const bool type = op >= 19 && op <= 33 && op != 31, constant = op == 41 || op == 42 || op == 43 || op == 44;
        const u32 result = type ? 1 : constant ? 2 : 0;
        if (result != 0 && result < words) made.push_back({at, code[at + result]});
        for (u32 i = 1; i < words; ++i) {
            if (i != result && code[at + i] < bound) ++named[code[at + i]];
        }
        at += words;
    }
    std::unordered_set<size_t> gone;
    for (auto it = made.rbegin(); it != made.rend(); ++it) { // what one is made of comes before it
        if (it->id >= bound || named[it->id] != 0) continue;
        gone.insert(it->at);
        const u32 words = code[it->at] >> 16;
        for (u32 i = 1; i < words; ++i) {
            const u32 word = code[it->at + i];
            if (word != it->id && word < bound) --named[word];
        }
    }
    if (gone.empty()) return false;
    std::vector<u32> out(code.begin(), code.begin() + Header);
    out.reserve(code.size());
    for (size_t at = Header; at < code.size();) {
        const u32 words = code[at] >> 16;
        if (!gone.contains(at)) out.insert(out.end(), code.begin() + at, code.begin() + at + words);
        at += words;
    }
    code = std::move(out);
    return true;
}

} // namespace Shader::Backend::SPIRV::SmallSpirv
