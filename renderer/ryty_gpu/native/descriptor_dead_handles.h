// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

// PERF-GTS-375: descriptor sets kept across command lists hold Vulkan handles. A set is dropped
// before any buffer, image view, sampler or set layout it was written or allocated with is
// destroyed: the driver may give a new object the same handle value, and a kept set found by
// that value would point at the destroyed object. Every such destroy notes the handle here
// first; the recorder takes the notes before it looks a kept set up.
namespace Native::DeadHandles {
inline std::atomic<bool> enabled{false};
/// PERF-GT7-416: on a line of its own, and only read while there is nothing: every draw asks.
alignas(64) inline std::atomic<bool> pending{false};
alignas(64) inline std::mutex mutex;
inline std::vector<std::uint64_t> handles;

/// Any thread, before the handle is destroyed.
template <class Handle>
void Note(Handle handle) {
    if (!enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const auto value = reinterpret_cast<std::uint64_t>(handle);
    if (value == 0) {
        return;
    }
    std::scoped_lock lock{mutex};
    handles.push_back(value);
    pending.store(true, std::memory_order_release);
}

/// How often some were taken. Answers kept by handle value (sizes, addresses) are of one number.
inline std::atomic<std::uint64_t> taken{0};

/// A recorder: the handles noted since the last call. False when there are none.
/// PERF-SGT-516: `taken` moves before `pending` goes, so another recorder that sees nothing pending sees that, too, and does
/// not take a dead buffer's address for a new one of the same handle value.
inline bool Take(std::vector<std::uint64_t>& out) {
    if (!pending.load(std::memory_order_acquire)) {
        return false;
    }
    std::scoped_lock lock{mutex};
    if (!pending.load(std::memory_order_relaxed)) {
        return false; // another one was quicker
    }
    out.clear();
    out.swap(handles);
    taken.fetch_add(1, std::memory_order_release);
    pending.store(false, std::memory_order_release);
    return true;
}
} // namespace Native::DeadHandles
