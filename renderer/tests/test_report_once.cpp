// SPDX-FileCopyrightText: Copyright 2026 RyGT
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#include <gtest/gtest.h>
#include "common/report_once.h"

using namespace std::chrono_literals;

TEST(ReportOnce, OthersGoOnOnlyWhenItIsWritten) {
    Common::ReportOnce once;
    std::atomic<int> reports{0}, early{0};
    std::atomic<bool> writing{false}, written{false};
    const auto report = [&] {
        ++reports;
        writing = true;
        std::this_thread::sleep_for(100ms);
        written = true;
    };
    std::thread first{[&] { once.Run(report, 10s); }};
    while (!writing) std::this_thread::yield();
    std::vector<std::thread> others;
    for (int i = 0; i < 4; ++i) {
        others.emplace_back([&] {
            once.Run(report, 10s);
            early += !written;
        });
    }
    first.join();
    for (auto& other : others) other.join();
    EXPECT_EQ(reports, 1);
    EXPECT_EQ(early, 0);
}

TEST(ReportOnce, AStuckReportHoldsNobodyForLong) {
    Common::ReportOnce once;
    std::atomic<bool> writing{false}, release{false};
    std::thread stuck{[&] {
        once.Run([&] {
            writing = true;
            while (!release) std::this_thread::sleep_for(1ms);
        }, 10s);
    }};
    while (!writing) std::this_thread::yield();
    const auto start = std::chrono::steady_clock::now();
    once.Run([] { ADD_FAILURE() << "a second report"; }, 50ms);
    EXPECT_GE(std::chrono::steady_clock::now() - start, 50ms);
    release = true;
    stuck.join();
}

TEST(ReportOnce, TheReportMayAskForItself) {
    Common::ReportOnce once;
    int reports = 0;
    const auto start = std::chrono::steady_clock::now();
    once.Run([&] {
        ++reports;
        once.Run([&] { ++reports; }, 10s);
    }, 10s);
    once.Run([&] { ++reports; }, 10s);
    EXPECT_EQ(reports, 1);
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
}
