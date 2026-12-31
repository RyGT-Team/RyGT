// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "common/recycling_pool.h"
#include "common/unique_function.h"

using Common::RecyclingPool;

// PERF-056: blocks of every class are usable for their full size and come back for reuse.
TEST(RecyclingPool, BlocksHoldTheirSizeAndAreReused) {
    for (const size_t size : {1u, 63u, 64u, 65u, 300u, 2048u, 5000u}) {
        void* block = RecyclingPool::Allocate(size);
        ASSERT_NE(block, nullptr);
        std::memset(block, 0xab, size);
        RecyclingPool::Free(block, size);
        if (size <= 2048) {
            void* again = RecyclingPool::Allocate(size);
            EXPECT_EQ(again, block) << size;
            RecyclingPool::Free(again, size);
        }
    }
}

// Made on one thread, destroyed on another, as the draw pipe does with its jobs.
TEST(RecyclingPool, UniqueFunctionsCrossThreads) {
    constexpr int Count = 20000;
    std::vector<Common::UniqueFunction<void>> made;
    std::atomic<long long> sum{0};
    for (int i = 0; i < Count; ++i) {
        std::vector<int> payload(i % 7, i);
        made.emplace_back([&sum, i, payload = std::move(payload)] { sum += i + long(payload.size()); });
    }
    std::thread other{[&] {
        for (auto& f : made) {
            f();
        }
        made.clear();
    }};
    other.join();
    long long expected = 0;
    for (int i = 0; i < Count; ++i) {
        expected += i + i % 7;
    }
    EXPECT_EQ(sum.load(), expected);
}

// Over-aligned callables keep their alignment.
TEST(RecyclingPool, OverAlignedCallables) {
    struct alignas(64) Wide {
        float v[16];
    };
    Wide wide{};
    wide.v[3] = 7.0f;
    Common::UniqueFunction<float> f{[wide] { return wide.v[3]; }};
    EXPECT_EQ(f(), 7.0f);
}

// Vectors handed back keep their capacity.
TEST(Recycler, KeepsCapacity) {
    Common::Recycler<std::vector<unsigned>> recycler;
    std::vector<unsigned> v(1000, 1);
    const auto* data = v.data();
    recycler.Give(std::move(v));
    auto again = recycler.Take();
    EXPECT_EQ(again.data(), data);
    EXPECT_GE(again.capacity(), 1000u);
    auto empty = recycler.Take();
    EXPECT_TRUE(empty.empty());
}

// PERF-SGT-555: a thread that keeps blocks near finds its own again, passes on what is too much, and leaves nothing behind.
TEST(RecyclingPool, AThreadThatKeepsBlocksNear) {
    void* left = nullptr;
    std::thread{[&] {
        RecyclingPool::KeepOwn();
        void* const one = RecyclingPool::Allocate(4000);
        void* const two = RecyclingPool::Allocate(4000);
        ASSERT_NE(one, two);
        std::memset(one, 1, 4000);
        RecyclingPool::Free(one, 4000);
        RecyclingPool::Free(two, 4000);
        EXPECT_EQ(RecyclingPool::Allocate(4000), two);
        EXPECT_EQ(RecyclingPool::Allocate(4000), one);
        RecyclingPool::Free(two, 4000);
        std::vector<void*> many(500);
        for (auto& block : many) block = RecyclingPool::Allocate(100);
        auto sorted = many;
        std::ranges::sort(sorted);
        EXPECT_EQ(std::ranges::adjacent_find(sorted), sorted.end());
        for (void* const block : many) RecyclingPool::Free(block, 100);
        left = two; // given back before `one`: the last to reach the shared list
        RecyclingPool::Free(one, 4000);
    }}.join();
    EXPECT_EQ(RecyclingPool::Allocate(4000), left); // back in the shared list with the thread's end (its last first)
    RecyclingPool::Free(left, 4000);
}

TEST(Recycler, TheOwnersItemsAndTheOthers) {
    Common::Recycler<std::vector<int>, 64> recycler;
    recycler.Own();
    EXPECT_EQ(recycler.Take().capacity(), 0u);
    recycler.Give(std::vector<int>(7));
    std::thread{[&] { recycler.Give(std::vector<int>(9)); }}.join();
    EXPECT_EQ(recycler.Take().size(), 7u); // its own first
    EXPECT_EQ(recycler.Take().size(), 9u);
    EXPECT_EQ(recycler.Take().size(), 0u);
    // More than it keeps to itself goes to the shared ones, and no more than those hold.
    for (int i = 1; i <= 200; ++i) recycler.Give(std::vector<int>(size_t(i)));
    size_t taken = 0;
    std::vector<bool> seen(201);
    for (;; ++taken) {
        const auto item = recycler.Take();
        if (item.empty()) break;
        ASSERT_FALSE(seen[item.size()]);
        seen[item.size()] = true;
    }
    EXPECT_EQ(taken, 80u);
}

// Items go round between the owner and another thread without one being lost or doubled.
TEST(Recycler, GoesRoundBetweenTwoThreads) {
    Common::Recycler<std::unique_ptr<int>, 4096> recycler;
    std::atomic<int*> passed{nullptr};
    std::atomic<bool> stop{false};
    std::thread other{[&] {
        while (!stop.load()) {
            if (int* const item = passed.exchange(nullptr)) recycler.Give(std::unique_ptr<int>{item});
        }
    }};
    recycler.Own();
    int made = 0;
    for (int i = 0; i < 200000; ++i) {
        auto item = recycler.Take();
        if (!item) item = std::make_unique<int>(0), ++made;
        if (i % 3 == 0) {
            if (int* const before = passed.exchange(item.release())) recycler.Give(std::unique_ptr<int>{before});
        } else {
            recycler.Give(std::move(item));
        }
    }
    stop = true;
    other.join();
    delete passed.load();
    EXPECT_LT(made, 4096);
}
