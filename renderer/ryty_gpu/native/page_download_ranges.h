// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>
#include "common/small_vector.h"
namespace Native {
using PageDownloadRange = std::pair<std::uint64_t, std::uint64_t>;
/// PERF-SGT-373: a page's download ranges, apart and sorted. Merged as they come, a page
/// mostly has one or two, held without an allocation.
using PageDownloadRanges = SmallVector<PageDownloadRange, 2>;
template <typename Ranges>
inline void AddPageDownloadRange(Ranges& ranges, std::uint64_t begin, std::uint64_t end) {
    if (begin >= end) return;
    auto it = ranges.begin();
    while (it != ranges.end() && it->second < begin) ++it;
    while (it != ranges.end() && it->first <= end) {
        begin = std::min(begin, it->first);
        end = std::max(end, it->second);
        it = ranges.erase(it);
    }
    ranges.insert(it, PageDownloadRange{begin, end});
}
}
