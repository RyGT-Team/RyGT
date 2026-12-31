// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-SGT-516: one object seen at several addresses (common/object_views.h).

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "common/object_views.h"

#ifdef _WIN32

namespace {

using Common::ObjectViews;

/// As the renderer is laid out: shared members in front, the window with a page of padding on each side, shared ones behind.
struct Object {
    std::mutex mutex;
    std::shared_mutex shared_mutex;
    std::condition_variable cv;
    long long under_mutex = 0, under_shared = 0;
    int turn = 0;
    std::atomic<int> front{0};
    std::byte pad_front[ObjectViews::Page];
    std::byte own_from;
    int own = 0;
    std::vector<int> own_list;
    std::byte own_to;
    std::byte pad_back[ObjectViews::Page];
    std::atomic<int> back{0};

    int* Own() {
        return &own;
    }
};

struct Views {
    Object* object = nullptr;
    std::vector<Object*> all;

    explicit Views(int count) {
        void* const at = ObjectViews::Make(sizeof(Object));
        if (!at) return;
        object = std::construct_at(static_cast<Object*>(at));
        all.push_back(object);
        const std::size_t first = offsetof(Object, own_from), last = offsetof(Object, own_to);
        const std::size_t from = first / ObjectViews::Page * ObjectViews::Page;
        const std::size_t to = (last / ObjectViews::Page + 1) * ObjectViews::Page;
        for (int k = 1; k < count; ++k) {
            auto* const view = static_cast<Object*>(ObjectViews::View(object, from, to));
            if (!view) return;
            std::construct_at(&view->own_list);
            all.push_back(view);
        }
    }
    ~Views() {
        for (std::size_t k = 1; k < all.size(); ++k) std::destroy_at(&all[k]->own_list);
        if (object) {
            std::destroy_at(object);
            EXPECT_TRUE(ObjectViews::Free(object));
        }
    }
};

TEST(ObjectViews, OnlyTheWindowIsTheViewsOwn) {
    Views views(3);
    ASSERT_EQ(views.all.size(), 3u);
    for (int k = 0; k < 3; ++k) {
        views.all[k]->own = 100 + k;
        views.all[k]->own_list.assign(k + 1, k);
    }
    views.all[1]->front = 7;
    views.all[2]->back = 8;
    for (int k = 0; k < 3; ++k) {
        EXPECT_EQ(views.all[k]->own, 100 + k);
        EXPECT_EQ(*views.all[k]->Own(), 100 + k);
        EXPECT_EQ(views.all[k]->own_list.size(), std::size_t(k + 1));
        EXPECT_EQ(views.all[k]->front, 7);
        EXPECT_EQ(views.all[k]->back, 8);
    }
}

TEST(ObjectViews, KnowsWhatIsNotItsOwn) {
    int other = 0;
    EXPECT_FALSE(ObjectViews::Free(&other));
    void* const at = ObjectViews::Make(1);
    ASSERT_NE(at, nullptr);
    EXPECT_EQ(static_cast<const unsigned char*>(at)[0], 0);
    EXPECT_TRUE(ObjectViews::Free(at));
    EXPECT_FALSE(ObjectViews::Free(at));
}

/// Several threads take the same lock, each by another address, and have to sleep for it: a lock that wakes sleepers by
/// address would leave them asleep.
TEST(ObjectViews, LocksWorkThroughDifferentAddresses) {
    constexpr int Threads = 4, Rounds = 20000;
    Views views(Threads);
    ASSERT_EQ(views.all.size(), std::size_t(Threads));
    std::vector<std::thread> threads;
    for (int k = 0; k < Threads; ++k) {
        threads.emplace_back([&, k] {
            Object& o = *views.all[k];
            for (int i = 0; i < Rounds; ++i) {
                {
                    std::scoped_lock lock{o.mutex};
                    const long long was = o.under_mutex;
                    if (i % 64 == 0) std::this_thread::yield(); // the others come to wait
                    if (i % 4096 == 0) std::this_thread::sleep_for(std::chrono::milliseconds{1}); // and to sleep
                    o.under_mutex = was + 1;
                }
                if (i % 8 == k) {
                    std::unique_lock lock{o.shared_mutex};
                    ++o.under_shared;
                } else {
                    std::shared_lock lock{o.shared_mutex};
                    o.own += o.under_shared >= 0;
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(views.object->under_mutex, static_cast<long long>(Threads) * Rounds);
    EXPECT_EQ(views.object->under_shared, static_cast<long long>(Threads) * Rounds / 8);
}

TEST(ObjectViews, AConditionVariableWakesThroughDifferentAddresses) {
    constexpr int Threads = 3, Rounds = 3000;
    Views views(Threads);
    ASSERT_EQ(views.all.size(), std::size_t(Threads));
    std::vector<std::thread> threads;
    for (int k = 0; k < Threads; ++k) {
        threads.emplace_back([&, k] {
            Object& o = *views.all[k];
            for (int i = 0; i < Rounds; ++i) {
                std::unique_lock lock{o.mutex};
                o.cv.wait(lock, [&] { return o.turn % Threads == k; });
                ++o.turn;
                o.cv.notify_all();
            }
        });
    }
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(views.object->turn, Threads * Rounds);
}

} // namespace

#endif
