// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-373: a page's download ranges held in place, in a flat table.
#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <random>
#include <unordered_map>
#include <vector>

#include <tsl/robin_map.h>

#include "common/fast_hash.h"
#include "ryty_gpu/native/page_download_ranges.h"
#include "ryty_gpu/native/page_key_erase.h"

namespace {

using Range = Native::PageDownloadRange;

std::vector<Range> AsVector(const Native::PageDownloadRanges& ranges) {
    return {ranges.begin(), ranges.end()};
}

TEST(PageDownloadRanges, MergeWithoutCoveringUnwrittenBytes) {
    Native::PageDownloadRanges ranges;
    Native::AddPageDownloadRange(ranges, 12, 20);
    Native::AddPageDownloadRange(ranges, 4, 8);
    Native::AddPageDownloadRange(ranges, 8, 14);
    Native::AddPageDownloadRange(ranges, 30, 40);
    EXPECT_EQ(AsVector(ranges), (std::vector<Range>{{4, 20}, {30, 40}}));
    EXPECT_TRUE(ranges.is_inline());
}

TEST(PageDownloadRanges, SameRangesAsAVectorOnRandomWrites) {
    std::mt19937_64 random{362};
    for (int round = 0; round < 2000; ++round) {
        std::vector<Range> before;
        Native::PageDownloadRanges now;
        const int writes = 1 + int(random() % 12);
        for (int n = 0; n < writes; ++n) {
            const std::uint64_t begin = (random() % 1024) * 4;
            const std::uint64_t end = std::min<std::uint64_t>(4096, begin + 4 + (random() % 256) * 4);
            Native::AddPageDownloadRange(before, begin, end);
            Native::AddPageDownloadRange(now, begin, end);
            ASSERT_EQ(AsVector(now), before);
        }
    }
}

TEST(PageDownloadRanges, OneOrTwoRangesNeedNoAllocation) {
    Native::PageDownloadRanges ranges;
    Native::AddPageDownloadRange(ranges, 0, 4096); // a whole page, the usual case
    EXPECT_TRUE(ranges.is_inline());
    ranges = {};
    Native::AddPageDownloadRange(ranges, 0, 64);
    Native::AddPageDownloadRange(ranges, 128, 256);
    EXPECT_TRUE(ranges.is_inline());
    Native::AddPageDownloadRange(ranges, 512, 600);
    EXPECT_EQ(ranges.size(), 3u); // more spill to the heap, still in order
    EXPECT_EQ(ranges[2], (Range{512, 600}));
}

TEST(PageDownloadRanges, FlatTableErasesTheSamePagesAsTheOldOne) {
    std::mt19937_64 random{3620};
    tsl::robin_map<std::uint64_t, Native::PageDownloadRanges, Common::AddressHash> flat;
    std::unordered_map<std::uint64_t, std::vector<Range>> old;
    for (int step = 0; step < 20000; ++step) {
        const std::uint64_t page = 0x200000000ull + (random() % 4096) * 4096;
        if (random() % 8 != 0) {
            const std::uint64_t begin = page + (random() % 1024) * 4;
            const std::uint64_t end = std::min(page + 4096, begin + 4 + (random() % 512) * 4);
            Native::AddPageDownloadRange(flat[page], begin, end);
            Native::AddPageDownloadRange(old[page], begin, end);
        } else {
            // A range of pages unmapped: few pages erase by key, many by a scan of the table.
            const std::uint64_t first = 0x200000000ull + (random() % 4096) * 4096;
            const std::uint64_t pages = random() % 2 ? 1 + random() % 8 : 512 + random() % 4096;
            const std::uint64_t end = first + pages * 4096;
            ASSERT_EQ(Native::EraseKeysIn(flat, first, end, 4096),
                      Native::EraseKeysIn(old, first, end, 4096));
        }
        ASSERT_EQ(flat.size(), old.size());
    }
    std::map<std::uint64_t, std::vector<Range>> a, b(old.begin(), old.end());
    for (const auto& [page, ranges] : flat) a[page] = AsVector(ranges);
    EXPECT_EQ(a, b);
}

} // namespace
