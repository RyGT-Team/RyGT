// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef _WIN32

#include <algorithm>
#include <array>
#include <string>
#include <vector>
#include <fmt/format.h>
#include <windows.h>

#include "common/thread.h"
#include "common/types.h"

namespace AmdGpu {

/// PERF-SGT-516 (SHADGT_RECORDERS_LOG=1): the processor time of the process's busiest threads, by the arm whose turn it was.
/// Waiting in a loop counts as work. One thread, which asks once a turn.
class ThreadLoads {
public:
    static constexpr u32 MaxArms = 4;
    /// Ticks waited so far, by place: three of the command thread, five of the recorders, two of the Vulkan thread.
    using Waits = std::array<u64, 10>;
    static constexpr std::array<const char*, 10> WaitNames{
        "decoder held back", "decoder polling", "decoder drain", "recorder no job", "recorder no chunk",
        "recorder section end", "recorder alone", "recorder ring full", "commands none", "commands chunk"};

    ThreadLoads() = default;
    ThreadLoads(const ThreadLoads&) = delete;
    ThreadLoads& operator=(const ThreadLoads&) = delete;
    ~ThreadLoads() {
        Forget();
    }

    /// A turn of `arm` with `frames` frames has just ended.
    void TurnEnded(u32 arm, u64 frames, const Waits& waits) {
        if (arm >= MaxArms) return;
        for (size_t i = 0; i < waits.size(); ++i) {
            if (counting) waited[arm][i] += waits[i] - waits_before[i];
        }
        waits_before = waits;
        for (One& one : threads) {
            u64 now = 0;
            if (!QueryThreadCycleTime(one.handle, &now)) continue;
            if (one.last != 0) one.cycles[arm] += now - one.last;
            one.last = now;
        }
        if (counting) counted[arm] += frames;
        counting = !threads.empty();
    }

    /// The `most` busiest threads of an arm: ms a frame each. `ticks_a_ms`: of the processor's clock.
    std::string Tell(u32 arm, double ticks_a_ms, size_t most = 9) const {
        if (arm >= MaxArms || counted[arm] == 0) return "nothing yet";
        std::vector<const One*> order;
        for (const One& one : threads) order.push_back(&one);
        std::ranges::sort(order, [&](const One* a, const One* b) { return a->cycles[arm] > b->cycles[arm]; });
        std::string text;
        for (size_t i = 0; i < order.size() && i < most; ++i) {
            text += fmt::format("{}{} {:.2f}", i ? ", " : "", order[i]->name, order[i]->cycles[arm] / ticks_a_ms / double(counted[arm]));
        }
        return text;
    }

    std::string TellWaits(u32 arm, double ticks_a_ms) const {
        if (arm >= MaxArms || counted[arm] == 0) return "nothing yet";
        std::string text;
        for (size_t i = 0; i < WaitNames.size(); ++i) {
            text += fmt::format("{}{} {:.3f}", i ? ", " : "", WaitNames[i], waited[arm][i] / ticks_a_ms / double(counted[arm]));
        }
        return text;
    }

    /// Looks for the threads again and begins anew.
    void Begin() {
        Forget();
        Common::ForEachProcessThread(THREAD_QUERY_LIMITED_INFORMATION, [&](void* handle, unsigned long id) {
            One one{.handle = handle, .name = fmt::format("thread {}", id)};
            if (PWSTR text = nullptr; SUCCEEDED(GetThreadDescription(handle, &text)) && text) {
                if (*text) {
                    one.name.clear();
                    for (const wchar_t* at = text; *at; ++at) one.name += *at < 128 ? char(*at) : '?';
                    if (one.name.starts_with("shadGT:")) one.name.erase(0, 7);
                }
                LocalFree(text);
            }
            threads.push_back(std::move(one));
            return true; // the handle stays ours
        });
        counted = {};
        waited = {};
        counting = false;
    }

private:
    struct One {
        HANDLE handle{};
        std::string name;
        u64 last{};
        std::array<u64, MaxArms> cycles{};
    };
    void Forget() {
        for (const One& one : threads) CloseHandle(one.handle);
        threads.clear();
    }

    std::vector<One> threads;
    std::array<Waits, MaxArms> waited{};
    Waits waits_before{};
    std::array<u64, MaxArms> counted{};
    bool counting{};
};

} // namespace AmdGpu

#endif
