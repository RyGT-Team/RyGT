// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <unordered_set>
#include <variant>
#include <vector>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>
#include "common/fast_hash.h"

namespace Native {
class ImageEntry;
}

namespace Vulkan {

class KeptTextureSet {
    using Key = const Native::ImageEntry*;
    using Stock = std::unordered_set<Key>;
    using Flat = tsl::robin_set<Key, Common::PointerHash>;
    std::variant<Stock, Flat> entries;

public:
    KeptTextureSet() {
        const char* value = std::getenv("SHADGT_FLAT_KEPT_TEXTURES"); // PERF-SGT-225
        if (!(value && value[0] == '0' && value[1] == '\0')) { // on unless exactly 0
            entries.emplace<Flat>();
        }
    }

    bool contains(Key image) const {
        return std::visit([image](const auto& set) { return set.contains(image); }, entries);
    }

    void insert(Key image) {
        std::visit([image](auto& set) { set.insert(image); }, entries);
    }

    std::size_t erase(Key image) {
        return std::visit([image](auto& set) { return set.erase(image); }, entries);
    }

    void clear() {
        std::visit([](auto& set) { set.clear(); }, entries);
    }
};

/// PERF-GTS-450: an idle texture a walk of the registry found. The pointer is a key only: the
/// entry may be gone by the end of the walk.
struct KeptTextureCandidate {
    const Native::ImageEntry* entry;
    std::uint64_t last_use;
    std::uint64_t size;
    std::uint64_t address;
};

/// PERF-SGT-370: how many textures are kept at each address while a set is chosen. The caller
/// keeps one between walks; cleared, it keeps its storage.
using KeptTexturesPerAddress = tsl::robin_map<std::uint64_t, std::uint32_t, Common::AddressHash>;

/// Chooses the kept set again from a full walk's candidates (PERF-GTS-450): the most recently
/// used first, at most `per_address` at one address (PERF-GT7-011), while their bytes fit
/// `budget`. Returns those bytes and leaves `candidates` sorted.
/// PERF-SGT-370: the count per address was a std::unordered_map made for each choice, about
/// every 22 frames: a node allocated per address, then all of them freed. Under Wine that churn
/// fragmented the heap over a session; after 1 h 40 of GT7 the recorder spent half of a race in
/// Wine's search for a free block, most of it for these nodes, and the race ran at 27-36 FPS
/// where a new session ran it at 59 (RyGT, Wine 11.23, 2026-12-07).
inline std::uint64_t ChooseKeptTextures(std::vector<KeptTextureCandidate>& candidates,
                                        std::uint64_t budget, std::uint32_t per_address,
                                        KeptTexturesPerAddress& at_address,
                                        KeptTextureSet& kept) {
    std::ranges::sort(candidates, std::greater{}, &KeptTextureCandidate::last_use);
    kept.clear();
    at_address.clear();
    std::uint64_t bytes = 0;
    for (const auto& candidate : candidates) {
        auto& count = at_address[candidate.address];
        if (count >= per_address) {
            continue;
        }
        if (bytes + candidate.size > budget) {
            break;
        }
        bytes += candidate.size;
        ++count;
        kept.insert(candidate.entry);
    }
    return bytes;
}

} // namespace Vulkan
