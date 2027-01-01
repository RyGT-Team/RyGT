// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <unordered_map>
#include <vector>
#include <gtest/gtest.h>
#include "video_core/renderer_vulkan/build_queue.h"
#include "video_core/renderer_vulkan/compiler_worker_budget.h"
#include "video_core/renderer_vulkan/stale_pipeline_builds.h"

using namespace std::chrono_literals;
namespace {
struct Build {
    std::atomic<bool> started{}, urgent{};
    bool preloading{}, async{}, libraries_only{}, remember{};
    std::chrono::steady_clock::time_point queued;
    std::promise<void> promise;
    std::shared_future<void> done;
    std::atomic<long long> last_skip_ms{};
    unsigned required_waiters{};
    Vulkan::WaitingBuild waiting;
};
long long Ms(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
}
}

// FIX-SGT-277
TEST(StalePipelineBuilds, ExpiresAsyncBuildsNoDrawAskedForLately) {
    const auto now = std::chrono::steady_clock::now();
    std::unordered_map<int, std::shared_ptr<Build>> jobs;
    for (int i = 0; i < 8; ++i) {
        auto job = std::make_shared<Build>();
        job->async = true;
        job->queued = now - 60s;
        job->last_skip_ms = Ms(now - 11s);
        jobs.emplace(i, std::move(job));
    }
    jobs[1]->last_skip_ms = Ms(now - 2s); // a draw asked for it lately
    jobs[2]->async = false;               // not an async build
    jobs[3]->started = true;              // a worker has it
    jobs[4]->required_waiters = 1;        // a draw waits for it
    jobs[5]->urgent = true;
    jobs[6]->last_skip_ms = 0;            // never skipped: its queue time counts
    jobs[6]->queued = now - 3s;
    auto future = jobs[7]->promise.get_future();
    EXPECT_EQ(Vulkan::ExpireIdleAsyncBuilds(jobs, 0, now, std::chrono::milliseconds{10000}), 1u);
    EXPECT_EQ(jobs.count(7), 0u);
    EXPECT_EQ(future.wait_for(0s), std::future_status::ready);
    EXPECT_EQ(Vulkan::ExpireIdleAsyncBuilds(jobs, 0, now + 60s, std::chrono::milliseconds{0}), 0u)
        << "0 keeps them all";
    EXPECT_EQ(jobs.count(0), 1u) << "the current key stays";
}

// FIX-SGT-585
TEST(StalePipelineBuilds, CountsTheBuildsThatWait) {
    const auto now = std::chrono::steady_clock::now();
    const auto before = Vulkan::g_waiting_builds.load();
    std::unordered_map<int, std::shared_ptr<Build>> jobs;
    for (int i = 1; i <= 4; ++i) {
        auto job = std::make_shared<Build>();
        job->async = true;
        job->queued = now - 60s;
        job->last_skip_ms = Ms(now - (i <= 2 ? 3s : 1s));
        job->waiting.Take();
        job->waiting.Take(); // counted once
        jobs.emplace(i, std::move(job));
    }
    EXPECT_EQ(Vulkan::g_waiting_builds.load(), before + 4);
    std::vector<std::shared_ptr<Build>> dropped;
    EXPECT_EQ(Vulkan::ExpireIdleAsyncBuilds(jobs, 0, now, 2000ms, [&](std::shared_ptr<Build>&& b) { dropped.push_back(std::move(b)); }), 2u);
    ASSERT_EQ(dropped.size(), 2u);
    EXPECT_TRUE(dropped[0] && dropped[1]) << "the caller gets them, to free them elsewhere";
    EXPECT_EQ(Vulkan::g_waiting_builds.load(), before + 2) << "a dropped build waits no longer, though it still exists";
    jobs[3]->waiting.Release(); // a worker started it
    EXPECT_EQ(Vulkan::g_waiting_builds.load(), before + 1);
    jobs.clear();
    dropped.clear();
    EXPECT_EQ(Vulkan::g_waiting_builds.load(), before);
}

// FIX-SGT-585
TEST(StalePipelineBuilds, BuildsBeyondTheUsualAskForFreeRam) {
    using Vulkan::ExtraBuildFits;
    EXPECT_TRUE(ExtraBuildFits(5, 6, 100, 2048)) << "the usual ones always run";
    EXPECT_FALSE(ExtraBuildFits(6, 6, 1700, 2048)) << "the free RAM of the crashes";
    EXPECT_FALSE(ExtraBuildFits(6, 6, 2303, 2048));
    EXPECT_TRUE(ExtraBuildFits(6, 6, 2304, 2048));
    EXPECT_FALSE(ExtraBuildFits(7, 6, 2304, 2048)) << "each extra one asks for its own";
    EXPECT_TRUE(ExtraBuildFits(15, 6, 4608, 2048));
    EXPECT_TRUE(ExtraBuildFits(15, 6, 100, 0)) << "0: no check";
    EXPECT_TRUE(ExtraBuildFits(15, ~0u, 100, 2048)) << "the start screen";
}
// FIX-SGT-395
TEST(StalePipelineBuilds, DropsFinishedBuildsNoDrawTook) {
    const auto now = std::chrono::steady_clock::now();
    std::unordered_map<int, std::shared_ptr<Build>> jobs;
    for (int i = 0; i < 11; ++i) {
        auto job = std::make_shared<Build>();
        job->async = true;
        job->remember = true;
        job->queued = now - 120s;
        job->last_skip_ms = Ms(now - 61s);
        job->done = job->promise.get_future().share();
        job->promise.set_value(); // built
        jobs.emplace(i, std::move(job));
    }
    jobs[1]->last_skip_ms = Ms(now - 5s); // a draw asked for it lately
    jobs[2]->preloading = true;           // the precompile's
    jobs[3]->libraries_only = true;
    jobs[4]->remember = false;            // its key isn't stored
    jobs[5]->required_waiters = 1;        // a draw waits for it
    {
        auto unbuilt = std::make_shared<Build>(); // not built yet
        unbuilt->remember = true;
        unbuilt->queued = now - 120s;
        unbuilt->done = unbuilt->promise.get_future().share();
        jobs[6] = std::move(unbuilt);
    }
    jobs[7]->last_skip_ms = 0; // read ahead, never drawn: its queue time counts
    jobs[8]->async = false;    // a read-ahead build counts too
    std::vector<int> dropped;
    const auto drop = [&](int key, const std::shared_ptr<Build>&) { dropped.push_back(key); };
    EXPECT_EQ(Vulkan::ExpireUnclaimedBuiltPipelines(jobs, 0, now, std::chrono::milliseconds{60000}, 100, drop), 4u);
    std::ranges::sort(dropped);
    EXPECT_EQ(dropped, (std::vector<int>{7, 8, 9, 10}));
    EXPECT_EQ(jobs.count(0), 1u) << "the current key stays";
    EXPECT_EQ(Vulkan::ExpireUnclaimedBuiltPipelines(jobs, 0, now + 60s, std::chrono::milliseconds{1000}, 1, drop), 1u)
        << "at most max a call";
    EXPECT_EQ(Vulkan::ExpireUnclaimedBuiltPipelines(jobs, 0, now + 600s, std::chrono::milliseconds{0}, 100, drop), 0u)
        << "0 keeps them all";
    jobs[6]->promise.set_value();
}

TEST(StalePipelineBuilds, ExpiresOnlyUnclaimedOptionalJobsAndCompletesFuture) {
    const auto now = std::chrono::steady_clock::now();
    std::unordered_map<int, std::shared_ptr<Build>> jobs;
    for (int i = 0; i < 7; ++i) {
        auto job = std::make_shared<Build>();
        job->queued = now - 31s;
        jobs.emplace(i, std::move(job));
    }
    jobs[1]->urgent = true;
    jobs[2]->async = true;
    jobs[3]->preloading = true;
    jobs[4]->queued = now - 1s;
    jobs[5]->started = true;
    auto canceled = jobs[6];
    auto future = canceled->promise.get_future();
    EXPECT_EQ(Vulkan::ExpireStaleAheadBuilds(jobs, 0, now), 1u);
    EXPECT_EQ(jobs.size(), 6u);
    EXPECT_EQ(future.wait_for(0s), std::future_status::ready);
    EXPECT_NO_THROW(future.get());
    EXPECT_TRUE(canceled->started);
}

TEST(StalePipelineBuilds, CancellationAndWorkerClaimAreExclusive) {
    for (int i = 0; i < 200; ++i) {
        auto job = std::make_shared<Build>();
        auto future = job->promise.get_future();
        bool canceled = false, claimed = false;
        std::thread worker([&] {
            claimed = !job->started.exchange(true);
            if (claimed) job->promise.set_value();
        });
        std::thread cleaner([&] { canceled = Vulkan::CancelUnstartedPipeline(*job); });
        worker.join();
        cleaner.join();
        EXPECT_NE(canceled, claimed);
        EXPECT_EQ(future.wait_for(0s), std::future_status::ready);
        EXPECT_NO_THROW(future.get());
    }
}

TEST(StalePipelineBuilds, CancelledQueuedClosureBecomesANoopAndCompletesWaiter) {
    const auto now = std::chrono::steady_clock::now();
    auto job = std::make_shared<Build>();
    job->queued = now - 31s;
    auto future = job->promise.get_future();
    std::unordered_map<int, std::shared_ptr<Build>> pending{{7, job}};
    Vulkan::BuildQueue queue{1, 1};
    unsigned compiled = 0;
    queue.Push([&] {
        if (!job->started.exchange(true)) { ++compiled; job->promise.set_value(); }
    }, Vulkan::BuildQueue::Kind::Normal);
    ASSERT_EQ(Vulkan::ExpireStaleAheadBuilds(pending, 8, now), 1u);
    EXPECT_EQ(future.wait_for(0s), std::future_status::ready);
    Vulkan::BuildQueue::Job closure;
    bool background = false, heavy = false, read_ahead = false;
    ASSERT_TRUE(queue.Pop(closure, background, {}, &heavy, &read_ahead));
    closure();
    queue.FinishedForeground(heavy, read_ahead);
    EXPECT_EQ(compiled, 0u);
    EXPECT_NO_THROW(future.get());
}

// PERF-SGT-605
TEST(StalePipelineBuilds, CommitReallyFreeHoldsBuildsBack) {
    using Vulkan::CommitLeavesRoom;
    EXPECT_TRUE(CommitLeavesRoom(0, 6, 0)) << "one always runs";
    EXPECT_FALSE(CommitLeavesRoom(1, 6, 2047));
    EXPECT_TRUE(CommitLeavesRoom(5, 6, 2048)) << "the usual ones";
    EXPECT_FALSE(CommitLeavesRoom(6, 6, 4095));
    EXPECT_TRUE(CommitLeavesRoom(30, 6, 4096));
}

// PERF-SGT-605
TEST(StalePipelineBuilds, HeldBackUntilThreeQuartersAreDone) {
    Vulkan::BuildHold hold;
    EXPECT_FALSE(hold.Refuses(false, 30000)) << "any number while memory is free";
    EXPECT_FALSE(hold.Refuses(true, 20000)) << "room for what is on screen";
    EXPECT_TRUE(hold.Holding());
    EXPECT_FALSE(hold.Refuses(true, 20511));
    EXPECT_TRUE(hold.Refuses(true, 20512));
    EXPECT_FALSE(hold.Refuses(true, 12000)) << "as the queue shrinks there is room again";
    EXPECT_TRUE(hold.Refuses(false, 12512)) << "held although memory came back";
    EXPECT_TRUE(hold.Holding());
    EXPECT_FALSE(hold.Refuses(true, 4000));
    EXPECT_TRUE(hold.Holding()) << "not while memory is short";
    EXPECT_FALSE(hold.Refuses(false, 5000));
    EXPECT_FALSE(hold.Holding()) << "three quarters are done";
    EXPECT_FALSE(hold.Refuses(false, 30000));
}

// PERF-SGT-605
TEST(StalePipelineBuilds, TessellatedBuildsGoByCommit) {
    using Vulkan::TessBuildsAtOnce;
    EXPECT_EQ(TessBuildsAtOnce(64, 4096), 64u);
    EXPECT_EQ(TessBuildsAtOnce(64, 4095), 2u);
    EXPECT_EQ(TessBuildsAtOnce(2, 0), 2u);
    EXPECT_EQ(TessBuildsAtOnce(0, 0), 0u) << "the shared gate";
}
