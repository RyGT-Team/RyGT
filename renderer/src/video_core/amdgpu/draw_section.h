// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <thread>
#include <type_traits>
#include <utility>

#include <immintrin.h>

#include "common/types.h"

namespace AmdGpu {

/// PERF-SGT-516 (SHADGT_RECORDERS): a run of draws of one pass that several recorders record together.
///
/// Such draws write nothing but the pass's own targets, so none of them needs to know that another one has been
/// recorded. The command thread puts them into chunks, the recorders take the chunks one after the other, and the
/// Vulkan command thread runs what they recorded in the chunks' order. All that is shared between them is written
/// once a chunk; nothing is with a draw.
///
/// Four kinds of threads use it, each only its own part: the command thread (Open to Close), the main recorder (Begin to
/// TakeAlone), every recorder (Take, Finish, Leave; helpers also Join) and the replaying thread (WaitChunk, Replayed). A
/// helper reads what the main recorder left for the others only once Take gave it a chunk: without one it may have come
/// too late. Knows nothing of draws nor of Vulkan (tests/test_draw_section.cpp).
template <typename Job, u32 JobsAChunk = 16, u32 MaxChunks = 32>
class DrawSection {
public:
    static constexpr u32 ChunkJobs = JobsAChunk;
    static constexpr u32 MaxChunksCount = MaxChunks;
    static constexpr u32 MaxJobs = JobsAChunk * MaxChunks;

    struct alignas(64) Chunk {
        std::array<Job, JobsAChunk> jobs{};
        u32 count{};
        u32 number{};
        // Of the recorder that took it, for the replaying thread:
        void* ring{};
        u64 from{}, to{};
        alignas(64) std::atomic<u32> state{}; ///< turn * 2: recorded; turn * 2 + 1: the section ends before it
        std::atomic<u32> through{};           ///< the section's turn once no recorder looks at its jobs any more
    };
    enum class Way : u32 {
        Open,  ///< not looked at yet
        Shared,
        Alone, ///< the main recorder records all of it (TakeAlone); the replaying thread never hears of it
    };

    // The command thread.

    /// Whether everybody is through with what it held last. Only then Open. Never wait for it.
    bool Idle() const noexcept {
        return left.load(std::memory_order_acquire) == users && replayed.load(std::memory_order_acquire);
    }
    void Open(u32 helper_count) noexcept {
        assert(Idle());
        ++turn;
        users = helper_count + 1;
        filling = jobs_in = 0;
        left.store(0, std::memory_order_relaxed);
        next.store(0, std::memory_order_relaxed);
        replayed.store(false, std::memory_order_relaxed);
        way.store(Way::Open, std::memory_order_relaxed);
        filled.store(0, std::memory_order_release);
    }
    bool AtChunkStart() const noexcept { return jobs_in == 0; }
    bool Full() const noexcept { return filling == MaxChunks; }
    u32 Jobs() const noexcept { return filling * JobsAChunk + jobs_in; }
    /// How many of them nobody has taken yet (for the lead).
    u32 Untaken() const noexcept {
        const u32 taken = (next.load(std::memory_order_relaxed) & ~Cut) * JobsAChunk;
        return Jobs() - std::min(taken, Jobs());
    }
    void Push(Job&& job) {
        assert(!Full());
        chunks[filling].jobs[jobs_in++] = std::move(job);
        if (jobs_in == JobsAChunk) HandOver();
    }
    void Close() noexcept {
        if (jobs_in != 0) HandOver();
        Tell(filled, filling | Closed);
    }

    u32 Chunks() const noexcept { ///< handed over so far
        return filling;
    }
    /// Null: it is still being looked at. Else its jobs are the command thread's again.
    Chunk* IfThrough(u32 number) noexcept {
        return chunks[number].through.load(std::memory_order_acquire) == turn ? &chunks[number] : nullptr;
    }

    // The main recorder: Begin; if Shared, TakeOrCut until null and WaitRecorded; then TakeAlone until null; Leave.

    /// Already closed, with at most so many chunks.
    bool EndedWithin(u32 count) const noexcept {
        const u32 now = filled.load(std::memory_order_acquire);
        return (now & Closed) != 0 && (now & ~Closed) <= count;
    }
    void Begin(Way how) noexcept {
        if (how == Way::Alone) replayed.store(true, std::memory_order_release);
        Tell(way, how);
    }
    /// Take, but while no chunk is there `stop` is asked. True: the section ends with the chunks taken so far; the
    /// rest is the main recorder's own (TakeAlone). So whoever waits for the main recorder never waits for the
    /// command thread, which may be waiting for that one.
    template <typename Stop>
    Chunk* TakeOrCut(Stop&& stop) {
        for (;;) {
            const Got got = TryTake();
            if (got.chunk || got.over) return got.chunk;
            if (stop()) {
                next.fetch_or(Cut, std::memory_order_relaxed);
                return nullptr;
            }
            _mm_pause();
        }
    }
    /// After that: until all chunks taken are recorded; tells the replaying thread that there are no more.
    u32 WaitRecorded() noexcept {
        const u32 taken = next.load(std::memory_order_relaxed) & ~Cut;
        for (u32 i = 0; i < taken; ++i) {
            WaitFor(chunks[i].state, [done = turn * 2](u32 now) { return now == done; });
        }
        Tell(chunks[taken].state, turn * 2 + 1);
        return taken;
    }
    /// What nobody took, in order: an ordinary run of draws. `meanwhile`: called while the next one is not there.
    template <typename Meanwhile>
    Chunk* TakeAlone(Meanwhile&& meanwhile) {
        const u32 number = next.load(std::memory_order_relaxed) & ~Cut;
        for (;;) {
            const u32 now = filled.load(std::memory_order_acquire);
            if (number < (now & ~Closed)) {
                next.store((number + 1) | Cut, std::memory_order_relaxed);
                return &chunks[number];
            }
            if (now & Closed) return nullptr;
            meanwhile();
        }
    }

    // Every recorder.

    /// A helper: the next chunk nobody has, as soon as it is there. Null: no more for it.
    Chunk* Take() noexcept {
        for (;;) {
            const Got got = TryTake();
            if (got.chunk || got.over) return got.chunk;
            WaitFor(filled, [&](u32 now) { return now != got.filled; });
        }
    }
    /// Recorded and published: from `from` to `to` of `ring`.
    void Finish(Chunk& chunk, void* ring, u64 from, u64 to) noexcept {
        chunk.ring = ring;
        chunk.from = from;
        chunk.to = to;
        chunk.through.store(turn, std::memory_order_release);
        Tell(chunk.state, turn * 2);
    }
    /// The main recorder: a chunk it took alone is recorded.
    void Through(Chunk& chunk) noexcept {
        chunk.through.store(turn, std::memory_order_release);
    }
    u32 DrawsOf(u32 number) const noexcept {
        return chunks[number].count;
    }
    /// For a draw that needs what the chunks before its own draw: until those are recorded. Only ever for lower numbers,
    /// so somebody always goes on; not with a lock they may want.
    void WaitBefore(u32 number) const noexcept {
        for (u32 i = 0; i < number; ++i) {
            WaitFor(chunks[i].state, [done = turn * 2](u32 now) { return now == done; });
        }
    }
    /// A helper: how the main recorder takes it, as soon as that is known.
    Way Join() const noexcept {
        return WaitFor(way, [](Way now) { return now != Way::Open; });
    }
    /// Everybody but the replaying thread, once: it does not touch this section again.
    void Leave() noexcept { left.fetch_add(1, std::memory_order_release); }

    // The replaying thread, only for a section that is Shared.

    Chunk* WaitChunk(u32 number) noexcept {
        Chunk& chunk = chunks[number];
        const u32 now = WaitFor(chunk.state, [t = turn * 2](u32 now) { return (now & ~1u) == t; });
        return (now & 1) != 0 ? nullptr : &chunk;
    }
    void Replayed() noexcept { replayed.store(true, std::memory_order_release); }

private:
    static constexpr u32 Closed = u32{1} << 31; ///< in `filled`
    static constexpr u32 Cut = u32{1} << 31;    ///< in `next`

    struct Got {
        Chunk* chunk;
        u32 filled;
        bool over;
    };
    Got TryTake() noexcept {
        u32 number = next.load(std::memory_order_relaxed);
        for (;;) {
            if ((number & Cut) != 0) return {nullptr, 0, true};
            const u32 now = filled.load(std::memory_order_acquire);
            if (number >= (now & ~Closed)) return {nullptr, now, (now & Closed) != 0};
            if (next.compare_exchange_weak(number, number + 1, std::memory_order_relaxed)) {
                return {&chunks[number], now, false};
            }
        }
    }
    /// Mostly a matter of a few microseconds. Whoever waits longer sleeps: the game needs the cores.
    template <typename T, typename Done>
    T WaitFor(const std::atomic<T>& word, Done&& done) const noexcept {
        for (u32 turns = 0;; ++turns) {
            const T now = word.load(std::memory_order_acquire);
            if (done(now)) return now;
            if (turns < 4096) {
                _mm_pause();
            } else if (turns < 4096 + 64) {
                std::this_thread::yield();
            } else {
                sleepers.fetch_add(1, std::memory_order_seq_cst);
                word.wait(now, std::memory_order_seq_cst); // looks once more itself: Tell sees the sleeper, or it the value
                sleepers.fetch_sub(1, std::memory_order_relaxed);
            }
        }
    }
    template <typename T>
    void Tell(std::atomic<T>& word, std::type_identity_t<T> value) noexcept {
        word.store(value, std::memory_order_seq_cst);
        if (sleepers.load(std::memory_order_seq_cst) != 0) [[unlikely]] word.notify_all();
    }
    void HandOver() noexcept {
        chunks[filling].count = std::exchange(jobs_in, 0);
        chunks[filling].number = filling;
        Tell(filled, ++filling);
    }

    std::array<Chunk, MaxChunks + 1> chunks{}; ///< the last one only for its end mark
    // Read by all; written by the command thread while nobody else looks (Idle).
    alignas(64) u32 turn{};
    u32 users{};
    mutable std::atomic<u32> sleepers{};
    // The command thread's own, written at every draw: on no line another thread reads.
    alignas(64) u32 filling{};
    u32 jobs_in{};
    alignas(64) std::atomic<u32> filled{Closed}; ///< chunks handed over; Closed: there will be no more
    alignas(64) std::atomic<u32> next{};         ///< the first chunk nobody has; Cut: helpers get no more
    alignas(64) std::atomic<Way> way{Way::Open};
    std::atomic<u32> left{};
    std::atomic<bool> replayed{true};
};

} // namespace AmdGpu
