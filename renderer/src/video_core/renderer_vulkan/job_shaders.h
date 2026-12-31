// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <vector>
#include "common/types.h"

namespace Vulkan {

/// PERF-SGT-535: what the last full look-ups of the compute programs found. GT7's culling hands in some 450 jobs a race frame with
/// two programs, and each went through every table of the pipeline cache for the same answer. Eight a place: some programs come
/// with several kinds of pictures in turn, each with a translation of its own. Not for several threads at once.
template <typename Found>
class JobShaders {
public:
    static constexpr u32 Ways = 8;
    struct Key {
        u64 program{};               ///< the hash of its code
        u64 epoch{};                 ///< of the pipeline cache: another one, and nothing found before counts
        std::array<u32, 4> settings{}; ///< every register the look-up goes by, but the user data
        bool operator==(const Key&) const = default;
    };
    struct Entry {
        std::vector<u64> inputs; ///< what of the user data a translation is chosen by, packed
        Found found{};
    };

    /// The first one of this key that `fits` says yes to, the one found last before the others; or nullptr.
    template <typename Fits>
    [[nodiscard]] Entry* Find(const Key& key, Fits&& fits) {
        if (key.program == 0) return nullptr;
        Set& set = sets[Place(key.program)];
        for (u32 i = 0, way = set.last; i < Ways; ++i, way = (way + 1) % Ways) {
            if (!(set.keys[way] == key) || !fits(set.entries[way])) continue;
            set.last = way;
            return &set.entries[way];
        }
        return nullptr;
    }
    /// The place for it: the one that has it already, or the one filled longest ago. The caller fills in what was found.
    Entry& For(const Key& key, const std::vector<u64>& inputs) {
        Set& set = sets[Place(key.program)];
        u32 way = 0;
        while (way < Ways && !(set.keys[way] == key && set.entries[way].inputs == inputs)) ++way;
        if (way == Ways) {
            way = set.next;
            set.next = (set.next + 1) % Ways;
            set.keys[way] = key;
            set.entries[way].inputs = inputs;
        }
        set.last = way;
        return set.entries[way];
    }

private:
    static constexpr u32 Bits = 6;
    static constexpr size_t Place(u64 program) noexcept {
        return size_t(program * 0x9E3779B97F4A7C15ull >> (64 - Bits));
    }
    struct Set {
        std::array<Key, Ways> keys{};
        u32 last = 0, next = 0;
        std::array<Entry, Ways> entries{};
    };
    std::array<Set, 1u << Bits> sets{};
};

} // namespace Vulkan