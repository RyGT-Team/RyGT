// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdint>
#include <gtest/gtest.h>

#include "ryty_gpu/protect_pieces.h"

namespace {
constexpr std::uint64_t KB = 1024;
constexpr std::uint64_t MB = 1024 * KB;
constexpr std::uint64_t Base = 0x3000000000;

/// Memory mapped as views of one size up to `mapped_end`: a call works inside one view.
struct Views {
    std::uint64_t view;
    std::uint64_t mapped_end = ~std::uint64_t{0};
    std::uint64_t next = 0; // where the next piece must start: pieces follow each other
    std::uint32_t calls = 0;
    std::uint32_t failed = 0;
    bool in_order = true;

    bool operator()(std::uint64_t start, std::uint64_t bytes) {
        ++calls;
        in_order &= start == next && bytes != 0;
        const bool works = start / view == (start + bytes - 1) / view && start + bytes <= mapped_end;
        if (works) {
            next = start + bytes;
        } else {
            ++failed;
        }
        return works;
    }
};

std::uint64_t Cover(Views& views, std::uint64_t start, std::uint64_t end, bool larger_views) {
    views.next = start;
    return Core::RytyMemory::ProtectInPieces(start, end, larger_views, views);
}
} // namespace

// PERF-SGT-382
TEST(ProtectPieces, SmallViewsTakeOneCallEachAsBefore) {
    Views views{16 * KB};
    EXPECT_EQ(Cover(views, Base, Base + 5 * MB, false), Base + 5 * MB);
    EXPECT_EQ(views.calls, 320u);
    EXPECT_EQ(views.failed, 0u);
    EXPECT_TRUE(views.in_order);
}

TEST(ProtectPieces, LargeViewsTakeAFewCalls) {
    Views texture{2 * MB};
    EXPECT_EQ(Cover(texture, Base, Base + 5 * MB, true), Base + 5 * MB);
    EXPECT_EQ(texture.calls, 10u); // 8 up to the first view's end, then one a view
    EXPECT_EQ(texture.failed, 0u);
    EXPECT_TRUE(texture.in_order);

    Views longer{2 * MB};
    EXPECT_EQ(Cover(longer, Base, Base + 8 * MB, true), Base + 8 * MB);
    EXPECT_EQ(longer.calls, 13u); // 9, the two that find the views' size, then one a view
    EXPECT_EQ(longer.failed, 2u);
    EXPECT_TRUE(longer.in_order);
}

TEST(ProtectPieces, UnalignedRangeIsCoveredExactly) {
    for (const std::uint64_t view : {16 * KB, 64 * KB, 2 * MB, 32 * MB}) {
        Views views{view};
        const std::uint64_t start = Base + 2 * MB - 20 * KB;
        const std::uint64_t end = start + 6 * MB + 4 * KB;
        EXPECT_EQ(Cover(views, start, end, true), end) << view;
        EXPECT_EQ(views.next, end) << view;
        EXPECT_TRUE(views.in_order) << view;
        EXPECT_LE(views.failed, 2u) << view;
        if (view >= 2 * MB) {
            EXPECT_LE(views.calls, 24u) << view;
        }
    }
}

TEST(ProtectPieces, SmallViewsWhereLargerWereExpectedCostTwoFailedCalls) {
    Views views{16 * KB};
    EXPECT_EQ(Cover(views, Base, Base + 1 * MB, true), Base + 1 * MB);
    EXPECT_EQ(views.failed, 2u);
    EXPECT_EQ(views.calls, 66u);
    EXPECT_TRUE(views.in_order);
}

TEST(ProtectPieces, StopsWhereAPieceOfOneSmallViewFails) {
    Views small{16 * KB, Base + 40 * KB};
    EXPECT_EQ(Cover(small, Base, Base + 1 * MB, false), Base + 32 * KB);
    EXPECT_TRUE(small.in_order);

    Views large{2 * MB, Base + 3 * MB};
    const std::uint64_t reached = Cover(large, Base, Base + 5 * MB, true);
    EXPECT_GE(reached, Base + 2 * MB);
    EXPECT_LE(reached, Base + 3 * MB);
    EXPECT_EQ(reached, large.next);
    EXPECT_TRUE(large.in_order);
}

TEST(ProtectPieces, EmptyRangeMakesNoCall) {
    Views views{16 * KB};
    EXPECT_EQ(Cover(views, Base, Base, true), Base);
    EXPECT_EQ(views.calls, 0u);
}
