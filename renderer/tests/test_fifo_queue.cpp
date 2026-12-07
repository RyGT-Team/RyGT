// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-372: Common::FifoQueue, the ring that replaces std::deque where elements come and go.
#include <gtest/gtest.h>

#include <cstdint>
#include <deque>
#include <memory>
#include <random>

#include "common/fifo_queue.h"

namespace {

struct Retired {
    std::uint64_t tick;
    std::uint64_t layout;
    std::uint64_t set;
    bool operator==(const Retired&) const = default;
};

TEST(FifoQueue, FirstInFirstOut) {
    Common::FifoQueue<Retired> queue;
    EXPECT_TRUE(queue.empty());
    for (std::uint64_t i = 0; i < 40; ++i) {
        queue.push_back({i, i * 2, i * 3});
        EXPECT_EQ(queue.back(), (Retired{i, i * 2, i * 3}));
    }
    EXPECT_EQ(queue.size(), 40u);
    for (std::uint64_t i = 0; i < 40; ++i) {
        ASSERT_EQ(queue.front().tick, i);
        queue.pop_front();
    }
    EXPECT_TRUE(queue.empty());
}

TEST(FifoQueue, SameAsADequeOnRandomUse) {
    Common::FifoQueue<Retired> queue;
    std::deque<Retired> reference;
    std::mt19937_64 random{361};
    for (int step = 0; step < 200000; ++step) {
        const auto roll = random() % 100;
        if (roll < 52) {
            const Retired value{random(), random(), random()};
            queue.push_back(value);
            reference.push_back(value);
        } else if (roll < 99) {
            if (!reference.empty()) {
                ASSERT_EQ(queue.front(), reference.front());
                queue.pop_front();
                reference.pop_front();
            }
        } else {
            queue.clear();
            reference.clear();
        }
        ASSERT_EQ(queue.size(), reference.size());
        ASSERT_EQ(queue.empty(), reference.empty());
        if (!reference.empty()) {
            ASSERT_EQ(queue.front(), reference.front());
            ASSERT_EQ(queue.back(), reference.back());
        }
    }
}

TEST(FifoQueue, KeepsItsStorageWhileElementsComeAndGo) {
    Common::FifoQueue<Retired> queue;
    for (std::uint64_t i = 0; i < 100; ++i) queue.push_back({i, 0, 0});
    const auto capacity = queue.capacity();
    // Many frames: as many leave as come, the front going round the ring.
    for (std::uint64_t i = 100; i < 100000; ++i) {
        queue.push_back({i, 0, 0});
        ASSERT_EQ(queue.front().tick, i - 100);
        queue.pop_front();
    }
    EXPECT_EQ(queue.capacity(), capacity);
    queue.clear();
    EXPECT_EQ(queue.capacity(), capacity);
    queue.push_back({7, 0, 0});
    EXPECT_EQ(queue.front().tick, 7u);
}

TEST(FifoQueue, GrowsWithTheFrontInTheMiddle) {
    Common::FifoQueue<Retired> queue;
    for (std::uint64_t i = 0; i < 16; ++i) queue.push_back({i, 0, 0});
    for (int i = 0; i < 10; ++i) queue.pop_front();
    // The front is now in the middle of the storage: growing keeps the order.
    for (std::uint64_t i = 16; i < 60; ++i) queue.push_back({i, 0, 0});
    for (std::uint64_t i = 10; i < 60; ++i) {
        ASSERT_EQ(queue.front().tick, i);
        queue.pop_front();
    }
}

TEST(FifoQueue, WhatLeavesIsReleasedAtOnce) {
    Common::FifoQueue<std::shared_ptr<int>> queue;
    auto first = std::make_shared<int>(1);
    std::weak_ptr<int> watch = first;
    queue.push_back(std::move(first));
    queue.push_back(std::make_shared<int>(2));
    queue.pop_front();
    EXPECT_TRUE(watch.expired());
    auto third = std::make_shared<int>(3);
    watch = third;
    queue.push_back(std::move(third));
    queue.clear();
    EXPECT_TRUE(watch.expired());
}

TEST(FifoQueue, HoldsMoveOnlyElements) {
    Common::FifoQueue<std::unique_ptr<int>> queue;
    queue.emplace_back(new int{4});
    queue.push_back(std::make_unique<int>(5));
    EXPECT_EQ(*queue.front(), 4);
    EXPECT_EQ(*queue.back(), 5);
}

} // namespace
