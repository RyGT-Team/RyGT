// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Vulkan {
// Ordinary stage writes are contiguous. Borrow those ranges instead of copying
// every Vulkan write on every draw; preserve stable grouping for interleaved inputs.
template<class Write, class Scratch, std::size_t Count>
std::array<std::span<const Write>, Count> GroupDescriptorWrites(
    std::span<const Write> writes, std::span<const std::uint8_t> sets,
    std::array<Scratch, Count>& scratch) {
    std::array<std::span<const Write>, Count> groups{};
    std::array<bool, Count> copied{};
    const std::size_t named = std::min(writes.size(), sets.size());
    for (std::size_t begin = 0; begin < writes.size();) {
        const auto set = begin < named ? sets[begin] : 0;
        assert(set < Count);
        std::size_t end = begin + 1;
        while (end < named && sets[end] == set) ++end;
        if (end >= named && set == 0) end = writes.size();
        const auto run = writes.subspan(begin, end - begin);
        if (groups[set].empty()) {
            groups[set] = run;
        } else {
            auto& out = scratch[set];
            if (!copied[set]) {
                out.assign(groups[set].begin(), groups[set].end());
                copied[set] = true;
            }
            out.insert(out.end(), run.begin(), run.end());
            groups[set] = {out.data(), out.size()};
        }
        begin = end;
    }
    return groups;
}
} // namespace Vulkan
