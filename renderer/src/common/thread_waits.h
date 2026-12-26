// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <xmmintrin.h>
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

#include "common/types.h"

namespace Common {

/// PERF-SGT-516 (SHADGT_RECORDERS_LOG=1 prints them): the processor's ticks the renderer's threads spend waiting for one another,
/// spinning or asleep. Only places that wait add to them, without a question.
struct ThreadWaits {
    alignas(64) std::atomic<u64> recorder_dry{}; ///< the main recorder: no job in the pipe
    std::atomic<u64> recorder_chunk{};           ///< in a section: no chunk of draws there yet
    std::atomic<u64> recorder_ends{};            ///< at a section's end: for the other recorders
    std::atomic<u64> recorder_alone{};           ///< in a section it records alone: no draws there yet
    std::atomic<u64> recorder_ring{};            ///< any recorder: the ring of commands is full
    alignas(64) std::atomic<u64> commands_dry{}; ///< the Vulkan thread: no commands
    std::atomic<u64> commands_chunk{};           ///< the next chunk of a section is not recorded yet
    alignas(64) std::atomic<u64> decoder_drain{}; ///< the command thread: until the recorder has done all it was given
};
inline ThreadWaits thread_waits;

/// Adds the time it lives.
class WaitTime {
public:
    explicit WaitTime(std::atomic<u64>& sum_) noexcept : sum{sum_}, from{__rdtsc()} {}
    ~WaitTime() {
        sum.fetch_add(__rdtsc() - from, std::memory_order_relaxed);
    }
    WaitTime(const WaitTime&) = delete;
    WaitTime& operator=(const WaitTime&) = delete;

private:
    std::atomic<u64>& sum;
    const u64 from;
};

} // namespace Common
