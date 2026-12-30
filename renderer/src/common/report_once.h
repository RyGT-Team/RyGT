// SPDX-FileCopyrightText: Copyright 2026 RyGT
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <thread>

namespace Common {

/// FIX-SGT-543: a report made once, by the first thread that asks for it. The others wait until it is written,
/// for a while: each goes on to end the process, and would cut it off.
class ReportOnce {
public:
    template <typename Report>
    void Run(Report&& report, std::chrono::milliseconds longest_wait) {
        State expected = State::None;
        if (state.compare_exchange_strong(expected, State::Writing, std::memory_order_acq_rel)) {
            writer.store(std::this_thread::get_id(), std::memory_order_release);
            struct Done {
                std::atomic<State>& state;
                ~Done() {
                    state.store(State::Written, std::memory_order_release);
                }
            } done{state};
            report();
            return;
        }
        if (writer.load(std::memory_order_acquire) == std::this_thread::get_id()) {
            return; // asked for again by the report itself
        }
        const auto until = std::chrono::steady_clock::now() + longest_wait;
        while (state.load(std::memory_order_acquire) != State::Written &&
               std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
    }

private:
    enum class State { None, Writing, Written };
    std::atomic<State> state{State::None};
    std::atomic<std::thread::id> writer{};
};

} // namespace Common
