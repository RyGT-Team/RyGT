// SPDX-FileCopyrightText: Copyright 2026 shadGT Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdint>
#include <new>
#include <vector>

#include <gtest/gtest.h>

#include "common/plain_list.h"
#include "common/read_once.h"

namespace {
struct Pair {
    std::uint64_t a = 7;
    std::uint32_t b = 3;
    bool operator==(const Pair&) const = default;
};
using List = Common::PlainList<Pair, 4>;
} // namespace

// PERF-SGT-577: as boost's static_vector where a draw's bindings use it.
TEST(PlainList, HoldsWhatIsPutInInOrder) {
    List list;
    EXPECT_TRUE(list.empty());
    EXPECT_EQ(list.capacity(), 4u);
    list.push_back({1, 2});
    list.push_back(list[0]); // one of its own
    EXPECT_EQ(list.emplace_back(), Pair{});
    EXPECT_EQ((std::vector<Pair>{list.begin(), list.end()}), (std::vector<Pair>{{1, 2}, {1, 2}, {}}));
    list.pop_back();
    EXPECT_EQ(list.size(), 2u);
    EXPECT_EQ(list.back(), (Pair{1, 2}));
    list.clear();
    EXPECT_TRUE(list.empty());
}

TEST(PlainList, ResizeEmptiesNewValuesAndRoomLeavesThemToTheCaller) {
    List list;
    list.push_back({1, 2});
    list.resize(3);
    EXPECT_EQ(list[1], Pair{});
    EXPECT_EQ(list[2], Pair{});
    list.resize(1);
    EXPECT_EQ(list.size(), 1u);
    Pair* const room = list.Room(2);
    EXPECT_EQ(room, list.data() + 1);
    room[0] = {4, 5}, room[1] = {6, 7};
    EXPECT_EQ((std::vector<Pair>{list.begin(), list.end()}), (std::vector<Pair>{{1, 2}, {4, 5}, {6, 7}}));
}

TEST(PlainList, AssignAndCopyTakeTheValuesOnly) {
    const std::array<Pair, 3> from{{{1, 1}, {2, 2}, {3, 3}}};
    List list;
    list.assign(from.begin(), from.end());
    List copy = list;
    list.assign(2, list[2]); // one of its own
    EXPECT_EQ((std::vector<Pair>{list.begin(), list.end()}), (std::vector<Pair>{{3, 3}, {3, 3}}));
    EXPECT_EQ((std::vector<Pair>{copy.begin(), copy.end()}), (std::vector<Pair>{from.begin(), from.end()}));
    copy = copy;
    EXPECT_EQ(copy.size(), 3u);
}

TEST(PlainList, MoreThanItsRoomIsRefused) {
    List list;
    list.resize(4);
    EXPECT_THROW(list.push_back({}), std::bad_alloc);
    EXPECT_THROW(list.Room(1), std::bad_alloc);
    EXPECT_THROW(list.resize(5), std::bad_alloc);
    EXPECT_EQ(list.size(), 4u);
}

TEST(ReadOnce, ReadsAtTheFirstQuestionOnly) {
    READ_ONCE(bool, off_once);
    READ_ONCE(int, below_once);
    int read = 0;
    for (int i = 0; i < 3; ++i) {
        EXPECT_FALSE(off_once([&] { return ++read > 100; }));
        EXPECT_EQ(below_once([&] { return ++read, -1; }), -1);
    }
    EXPECT_EQ(read, 2);
}