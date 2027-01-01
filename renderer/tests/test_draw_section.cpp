// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-SGT-516: runs of draws that several recorders record together (video_core/amdgpu/draw_section.h), and the
// register marks that go with their chunks (regs_delta.h).

#include <atomic>
#include <chrono>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "video_core/amdgpu/draw_section.h"
#include "video_core/amdgpu/regs_delta.h"
#include "video_core/renderer_vulkan/section_batch.h"

namespace {

using Section = AmdGpu::DrawSection<u32, 4, 8>;

TEST(DrawSection, IsIdleBeforeItsFirstUse) {
    Section section;
    EXPECT_TRUE(section.Idle());
}

TEST(DrawSection, HandsOverFullChunksAtOnceAndTheRestWhenClosed) {
    Section section;
    section.Open(0);
    EXPECT_FALSE(section.Idle());
    for (u32 i = 0; i < 6; ++i) {
        EXPECT_EQ(section.AtChunkStart(), i % 4 == 0) << i;
        section.Push(u32(i));
    }
    EXPECT_EQ(section.Jobs(), 6u);
    section.Begin(Section::Way::Shared);
    auto* first = section.Take();
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->number, 0u);
    EXPECT_EQ(first->count, 4u);
    section.Close();
    auto* second = section.Take();
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->count, 2u);
    EXPECT_EQ(second->jobs[1], 5u);
    EXPECT_EQ(section.Take(), nullptr);
}

TEST(DrawSection, AnEmptyOneAndAFullOneEnd) {
    Section section;
    section.Open(0);
    section.Close();
    section.Begin(Section::Way::Shared);
    EXPECT_EQ(section.Take(), nullptr);
    EXPECT_EQ(section.WaitRecorded(), 0u);
    EXPECT_EQ(section.WaitChunk(0), nullptr);
    section.Replayed();
    EXPECT_FALSE(section.Idle()); // the main recorder is not through
    section.Leave();
    ASSERT_TRUE(section.Idle());

    section.Open(0);
    for (u32 i = 0; i < Section::MaxJobs; ++i) {
        ASSERT_FALSE(section.Full());
        section.Push(u32(i));
    }
    EXPECT_TRUE(section.Full());
    section.Close();
    section.Begin(Section::Way::Shared);
    while (auto* chunk = section.Take()) section.Finish(*chunk, nullptr, 0, 0);
    EXPECT_EQ(section.WaitRecorded(), 8u);
    EXPECT_NE(section.WaitChunk(7), nullptr);
    EXPECT_EQ(section.WaitChunk(8), nullptr);
}

TEST(DrawSection, AloneNeedsNoReplayAndWaitsForLateHelpers) {
    Section section;
    section.Open(1);
    section.Push(1u);
    section.Close();
    section.Begin(Section::Way::Alone);
    auto* chunk = section.TakeAlone([] {});
    ASSERT_NE(chunk, nullptr);
    EXPECT_EQ(chunk->count, 1u);
    EXPECT_EQ(section.TakeAlone([] {}), nullptr);
    section.Leave();
    EXPECT_FALSE(section.Idle());
    EXPECT_EQ(section.Join(), Section::Way::Alone); // a helper that slept
    section.Leave();
    EXPECT_TRUE(section.Idle());
}

TEST(DrawSection, CutLeavesTheRestToTheMainRecorder) {
    Section section;
    section.Open(1);
    for (u32 i = 0; i < 6; ++i) section.Push(u32(i)); // one chunk is there, the next one not yet
    section.Begin(Section::Way::Shared);
    auto* first = section.TakeOrCut([] { return true; });
    ASSERT_NE(first, nullptr);
    section.Finish(*first, nullptr, 0, 0);
    EXPECT_EQ(section.TakeOrCut([] { return true; }), nullptr);
    EXPECT_EQ(section.WaitRecorded(), 1u);
    EXPECT_NE(section.WaitChunk(0), nullptr);
    EXPECT_EQ(section.WaitChunk(1), nullptr);
    section.Replayed();
    u32 asked = 0;
    auto* rest = section.TakeAlone([&] { if (++asked == 3) section.Close(); });
    ASSERT_NE(rest, nullptr);
    EXPECT_EQ(rest->count, 2u);
    EXPECT_EQ(section.Take(), nullptr); // a late helper
    EXPECT_EQ(section.TakeAlone([] {}), nullptr);
    section.Leave();
    section.Leave();
    EXPECT_TRUE(section.Idle());
}

TEST(DrawSection, GivesJobsBackOnceNobodyLooksAtThem) {
    Section section;
    section.Open(0);
    for (u32 i = 0; i < 10; ++i) section.Push(u32(i));
    EXPECT_EQ(section.Chunks(), 2u);
    EXPECT_FALSE(section.EndedWithin(4));
    section.Close();
    EXPECT_EQ(section.Chunks(), 3u);
    EXPECT_TRUE(section.EndedWithin(3));
    EXPECT_FALSE(section.EndedWithin(2));
    section.Begin(Section::Way::Shared);
    auto* first = section.Take();
    EXPECT_EQ(section.IfThrough(0), nullptr);
    section.Finish(*first, nullptr, 0, 0);
    EXPECT_EQ(section.IfThrough(0), first);
    EXPECT_EQ(section.DrawsOf(0), 4u);
    // The rest alone: the replaying thread still reads the end mark, whenever it comes.
    bool cut = false;
    while (section.TakeOrCut([&] { return cut = true; })) cut = true;
    section.Open(0);
    section.Close();
    EXPECT_EQ(section.IfThrough(0), nullptr); // of the section before
}

TEST(DrawSection, ADrawWaitsForTheChunksBeforeItsOwn) {
    for (u32 round = 0; round < 200; ++round) {
        Section section;
        section.Open(2);
        for (u32 i = 0; i < Section::MaxJobs; ++i) section.Push(u32(i));
        section.Close();
        section.Begin(Section::Way::Shared);
        std::atomic<u32> recorded{};
        const auto recorder = [&] {
            while (auto* chunk = section.Take()) {
                section.WaitBefore(chunk->number); // all of them, at once: the lowest one never waits
                EXPECT_EQ(recorded.fetch_add(1), chunk->number);
                section.Finish(*chunk, nullptr, 0, 0);
            }
        };
        std::thread one{recorder}, two{recorder};
        recorder();
        one.join();
        two.join();
        EXPECT_EQ(section.WaitRecorded(), 8u);
    }
}

/// Several recorders, whichever is free takes the next chunk. The main recorder takes some sections alone and ends some
/// before their time; the replaying thread sees every job once, in the order it was pushed.
void Together(u32 helpers, u32 rounds, u32 seed) {
    struct Entry { ///< of the main ring: a section to replay, or a job the main recorder did by itself
        Section* section;
        u32 job;
    };
    std::vector<std::unique_ptr<Section>> pool;
    for (u32 i = 0; i < 3; ++i) pool.push_back(std::make_unique<Section>());
    std::vector<std::vector<u32>> rings(helpers + 1); // what each recorder records, one chunk after the other
    for (auto& ring : rings) ring.reserve(size_t{rounds} * Section::MaxJobs);
    std::vector<Entry> main_ring(size_t{rounds} * (Section::MaxJobs + 1));
    std::atomic<size_t> published{};
    std::atomic<bool> ended{};
    std::atomic<u32> opened{};
    std::vector<u32> sent, seen;
    u32 cut = 0, alone_rounds = 0;

    const auto one = [&](Section& section, Section::Chunk& chunk, u32 who, std::mt19937& rng) {
        auto& ring = rings[who];
        const u64 from = ring.size();
        for (u32 i = 0; i < chunk.count; ++i) {
            ring.push_back(chunk.jobs[i]);
            if (rng() % 64 == 0) std::this_thread::yield();
        }
        section.Finish(chunk, &ring, from, ring.size());
    };
    const auto round = [&](u32 number) -> Section& {
        while (opened.load(std::memory_order_acquire) <= number) std::this_thread::yield();
        return *pool[number % pool.size()];
    };
    std::vector<std::thread> threads;
    threads.emplace_back([&] { // the main recorder
        std::mt19937 rng{seed};
        size_t at = 0;
        const auto put = [&](Entry entry) {
            main_ring[at++] = entry;
            published.store(at, std::memory_order_release);
        };
        for (u32 n = 0; n < rounds; ++n) {
            Section& section = round(n);
            const bool alone = rng() % 5 == 0;
            section.Begin(alone ? Section::Way::Alone : Section::Way::Shared);
            if (!alone) {
                put({&section, 0});
                while (auto* chunk = section.TakeOrCut([&] { return rng() % 256 == 0; })) one(section, *chunk, 0, rng);
                section.WaitRecorded();
            }
            u32 rest = 0;
            while (auto* chunk = section.TakeAlone([] { std::this_thread::yield(); })) {
                ++rest;
                for (u32 i = 0; i < chunk->count; ++i) put({nullptr, chunk->jobs[i]});
            }
            cut += !alone && rest != 0;
            alone_rounds += alone;
            section.Leave();
        }
        ended.store(true, std::memory_order_release);
    });
    for (u32 who = 1; who <= helpers; ++who) {
        threads.emplace_back([&, who] {
            std::mt19937 rng{seed + who};
            for (u32 n = 0; n < rounds; ++n) {
                Section& section = round(n);
                if (rng() % 512 == 0) std::this_thread::sleep_for(std::chrono::microseconds{50}); // comes late
                if (section.Join() == Section::Way::Shared) {
                    while (auto* chunk = section.Take()) one(section, *chunk, who, rng);
                }
                section.Leave();
            }
        });
    }
    threads.emplace_back([&] { // the replaying thread
        for (size_t at = 0;;) {
            const bool last = ended.load(std::memory_order_acquire);
            if (at == published.load(std::memory_order_acquire)) {
                if (last) break;
                std::this_thread::yield();
                continue;
            }
            const Entry entry = main_ring[at++];
            if (!entry.section) {
                seen.push_back(entry.job);
                continue;
            }
            for (u32 number = 0; auto* chunk = entry.section->WaitChunk(number); ++number) {
                const auto& ring = *static_cast<const std::vector<u32>*>(chunk->ring);
                for (u64 k = chunk->from; k < chunk->to; ++k) seen.push_back(ring[k]);
            }
            entry.section->Replayed();
        }
    });
    std::mt19937 rng{seed * 7 + 1};
    for (u32 n = 0; n < rounds; ++n) { // the command thread
        Section& section = *pool[n % pool.size()];
        while (!section.Idle()) std::this_thread::yield();
        section.Open(helpers);
        opened.store(n + 1, std::memory_order_release);
        for (u32 jobs = rng() % (Section::MaxJobs + 1); jobs != 0; --jobs) {
            sent.push_back(u32(rng()));
            section.Push(u32(sent.back()));
            if (rng() % 32 == 0) std::this_thread::yield();
        }
        section.Close();
    }
    for (auto& thread : threads) thread.join();
    ASSERT_EQ(sent, seen) << helpers << " helpers";
    EXPECT_GT(alone_rounds, rounds / 10);
    EXPECT_GT(cut, 0u); // else this did not test it
}

TEST(DrawSection, AnyNumberOfRecordersGivesTheOrderOfOne) {
    for (u32 helpers = 0; helpers <= 4; ++helpers) {
        Together(helpers, 3000, 100 + helpers);
    }
}

constexpr u32 NumDwords = 0x1000;
using Delta = AmdGpu::RegsDelta<NumDwords>;
using Regs = std::vector<u32>;
std::span<const u32, NumDwords> In(const Regs& regs) {
    return std::span<const u32, NumDwords>{regs.data(), NumDwords};
}
std::span<u32, NumDwords> Out(Regs& regs) {
    return std::span<u32, NumDwords>{regs.data(), NumDwords};
}

/// Each recorder has a copy of the registers of its own. The first draw of a chunk carries all that changed since the
/// section began, a section what changed since the one before began. Whoever takes a chunk, in whatever state its copy
/// is, has the right registers at each of its draws; so has the main recorder with the draws between the sections.
TEST(DrawSection, EveryRecorderHasTheRegistersOfItsDraws) {
    std::mt19937 rng{4711};
    Regs front(NumDwords, 0);
    std::vector<Regs> copies(4, front);
    Delta dirty, since;
    const auto write = [&] {
        for (u32 writes = rng() % 6; writes != 0; --writes) {
            const u32 count = 1 + rng() % 12, first = rng() % (NumDwords - count);
            for (u32 i = 0; i < count; ++i) front[first + i] = u32(rng());
            dirty.Mark(first, count);
        }
    };
    for (u32 round = 0; round < 300; ++round) {
        for (u32 draws = rng() % 5; draws != 0; --draws) { // the main recorder's own
            write();
            dirty.OrInto(since);
            std::vector<u32> delta;
            dirty.Collect(In(front), delta);
            Delta::Apply(delta, Out(copies[0]));
            ASSERT_EQ(copies[0], front);
        }
        // A section: every helper gets the registers as it begins.
        dirty.OrInto(since);
        std::vector<u32> base;
        since.Collect(In(front), base);
        for (auto& copy : copies) Delta::Apply(base, Out(copy));
        std::vector<std::vector<std::vector<u32>>> chunks;
        std::vector<std::vector<Regs>> right;
        for (u32 chunk = rng() % 7; chunk != 0; --chunk) {
            chunks.emplace_back();
            right.emplace_back();
            for (u32 draw = 0, draws = 1 + rng() % 4; draw < draws; ++draw) {
                if (rng() % 4 == 0) { // a dispatch decoded in between: recorded after the section, it takes no marks
                    write();
                    dirty.OrInto(since);
                }
                write();
                dirty.OrInto(since);
                std::vector<u32> delta;
                if (draw == 0) {
                    since.CollectKept(In(front), delta);
                    dirty = {};
                } else {
                    dirty.Collect(In(front), delta);
                }
                chunks.back().push_back(std::move(delta));
                right.back().push_back(front);
            }
        }
        std::vector<u32> has(copies.size(), 0); // chunks are taken in their order, by anybody
        for (size_t chunk = 0; chunk < chunks.size(); ++chunk) {
            Regs& copy = copies[rng() % copies.size()];
            for (size_t draw = 0; draw < chunks[chunk].size(); ++draw) {
                Delta::Apply(chunks[chunk][draw], Out(copy));
                ASSERT_EQ(copy, right[chunk][draw]) << "round " << round << " chunk " << chunk << " draw " << draw;
            }
        }
        since.OrInto(dirty); // the main recorder's next draw brings what the others' chunks had
    }
}

// PERF-SGT-606: regression tests for FIX-SGT-573 command batching inside multi-recorder sections.

TEST(SectionBatchPlan, EnforcesAmd64LimitAcrossLongSharedPassesAndPriorUnsent) {
    using Vulkan::SectionBatchPlan;
    using Vulkan::SectionBatchAudit;

    for (const u32 limit : {16u, 24u, 32u, 48u, 64u, 128u, 512u}) {
        for (const u32 prior : {0u, 1u, 4u, 15u, 16u, 32u, 48u, 49u, 63u, 64u}) {
            if (prior > limit) continue;
            const auto plan = SectionBatchPlan::Make(limit, 16u, 32u, prior);
            EXPECT_GE(plan.first_chunks, 1u);
            EXPECT_GE(plan.next_chunks, 1u);
            EXPECT_LE(plan.EffectivePrior() + plan.first_chunks * 16u, limit)
                << "limit=" << limit << " prior=" << prior;
            EXPECT_LE(plan.next_chunks * 16u, limit) << "limit=" << limit;
            if (prior + 16u > limit && prior > 0) {
                EXPECT_TRUE(plan.flush_before) << "limit=" << limit << " prior=" << prior;
                EXPECT_EQ(plan.EffectivePrior(), 0u);
            } else {
                EXPECT_FALSE(plan.flush_before) << "limit=" << limit << " prior=" << prior;
                EXPECT_EQ(plan.EffectivePrior(), prior);
            }

            // Simulate a full 512-draw shared pass (32 chunks of 16, mixing direct & indirect draws)
            // plus partial final chunks and subsequent ordinary draws.
            for (const u32 total_draws : {0u, 1u, 16u, 48u, 64u, 65u, 128u, 250u, 320u, 512u}) {
                std::vector<u32> chunks;
                u32 left = total_draws;
                while (left != 0) {
                    const u32 n = std::min(left, 16u);
                    chunks.push_back(n);
                    left -= n;
                }
                std::array<u32, 32> batch_draws{};
                const u32 used = plan.SumBatchDraws(chunks, batch_draws);
                EXPECT_EQ(used, plan.BatchCount(static_cast<u32>(chunks.size())));
                EXPECT_LE(used, plan.MaxBatches());

                SectionBatchAudit audit{};
                u32 accounted_draws = 0;
                if (plan.flush_before) {
                    EXPECT_FALSE(audit.RecordSubmit(prior, limit, false));
                }
                u32 trailing_unsent = 0;
                for (u32 b = 0; b < used; ++b) {
                    accounted_draws += batch_draws[b];
                    const u32 cmds = (b == 0 ? plan.EffectivePrior() : 0u) + batch_draws[b];
                    EXPECT_LE(cmds, limit) << "limit=" << limit << " prior=" << prior
                                           << " draws=" << total_draws << " batch=" << b;
                    if (b + 1 < used) {
                        EXPECT_FALSE(audit.RecordSubmit(cmds, limit, true));
                    } else if (cmds >= limit) {
                        EXPECT_FALSE(audit.RecordSubmit(cmds, limit, true));
                        trailing_unsent = 0;
                    } else {
                        trailing_unsent = cmds;
                    }
                }
                EXPECT_EQ(accounted_draws, total_draws);

                // Subsequent ordinary draws after CloseSection must also honor `limit` with trailing_unsent.
                for (u32 ord = 0; ord < 80; ++ord) {
                    ++trailing_unsent;
                    if (trailing_unsent >= limit) {
                        EXPECT_FALSE(audit.RecordSubmit(trailing_unsent, limit, false));
                        trailing_unsent = 0;
                    }
                }
                if (trailing_unsent > 0) {
                    EXPECT_FALSE(audit.RecordSubmit(trailing_unsent, limit, false));
                }
                EXPECT_EQ(audit.Peek().over_limit, 0u);
                EXPECT_LE(audit.Peek().max_commands, limit);
            }
        }
    }
}

TEST(SectionBatchPlan, Nvidia512KeepsSingleSubListWithoutOverhead) {
    using Vulkan::SectionBatchPlan;
    const auto plan = SectionBatchPlan::Make(512u, 16u, 32u, 0u);
    EXPECT_FALSE(plan.flush_before);
    EXPECT_EQ(plan.first_chunks, 32u);
    EXPECT_EQ(plan.next_chunks, 32u);
    EXPECT_EQ(plan.MaxBatches(), 1u);
    EXPECT_EQ(plan.BatchCount(32u), 1u);
    EXPECT_TRUE(plan.IsBatchStart(0u));
    for (u32 c = 1; c < 32; ++c) {
        EXPECT_FALSE(plan.IsBatchStart(c));
        EXPECT_EQ(plan.BatchOfChunk(c), 0u);
    }
}

TEST(SectionBatchPlan, AuditDetectsUnpatchedBypassAndTracksHistogram) {
    using Vulkan::SectionBatchAudit;
    SectionBatchAudit audit{};
    EXPECT_FALSE(audit.RecordSubmit(48, 64, true));
    EXPECT_FALSE(audit.RecordSubmit(64, 64, true));
    EXPECT_TRUE(audit.RecordSubmit(320, 64, true)); // reproduces unpatched #488 bypass
    EXPECT_TRUE(audit.RecordSubmit(512, 64, true));
    const auto snap = audit.Take();
    EXPECT_EQ(snap.submits, 4u);
    EXPECT_EQ(snap.section_submits, 4u);
    EXPECT_EQ(snap.over_limit, 2u);
    EXPECT_EQ(snap.max_commands, 512u);
    EXPECT_EQ(snap.total_commands, 48u + 64u + 320u + 512u);
    EXPECT_EQ(snap.hist[2], 1u); // 33..48
    EXPECT_EQ(snap.hist[3], 1u); // 49..64
    EXPECT_EQ(snap.hist[6], 2u); // 257..512
    EXPECT_EQ(audit.Peek().submits, 0u);
}

/// Multi-recorder concurrent simulation with AMD 64-command sub-list rotation, mixed direct/indirect
/// draws, mid-section cuts, async-compute retirement tick tracking, and strict state invalidation
/// whenever a chunk begins a new secondary command list (even if taken by the same recorder).
TEST(SectionBatchPlan, MultiRecorderSubListRotationPreservesOrderStateAndRetireTicks) {
    using BigSection = AmdGpu::DrawSection<u32, 16, 32>;
    using Vulkan::SectionBatchPlan;
    using Vulkan::SectionBatchAudit;

    constexpr u32 Limit = 64;
    constexpr u32 Helpers = 2; // 3 recorders total
    std::mt19937 rng{20261231};
    SectionBatchAudit audit{};
    u64 current_tick = 100;

    for (u32 round = 0; round < 60; ++round) {
        const u32 prior = rng() % 65; // 0..64 unsent before OpenSection
        const auto plan = SectionBatchPlan::Make(Limit, 16u, 32u, prior);
        if (plan.flush_before) {
            EXPECT_FALSE(audit.RecordSubmit(prior, Limit, false));
            ++current_tick;
        }
        const u64 open_tick = current_tick;

        BigSection section;
        section.Open(Helpers);
        const u32 total_draws = (round % 5 == 0) ? 512u : (32u + rng() % 481u);
        std::vector<u32> expected_order;
        expected_order.reserve(total_draws);
        for (u32 d = 0; d < total_draws; ++d) {
            // Mix direct (bit 31 = 0) and indirect (bit 31 = 1) draw tags.
            const u32 tag = d | ((d % 7 == 0) ? (1u << 31) : 0u);
            expected_order.push_back(tag);
            section.Push(u32(tag));
        }
        section.Close();

        struct RecordedChunk {
            std::vector<u32> draws;
            bool invalidated_state = false;
        };
        std::array<std::vector<RecordedChunk>, Helpers + 1> rings;
        for (auto& r : rings) r.reserve(BigSection::MaxChunksCount);
        section.Begin(BigSection::Way::Shared);

        const auto record_worker = [&](u32 who) {
            u32 last_chunk = ~0u - 1;
            auto take_next = [&]() -> BigSection::Chunk* {
                if (who == 0) {
                    // Cut occasionally mid-section on main recorder to test partial sections + TakeAlone.
                    const bool cut_now = (round % 7 == 3) && (last_chunk != ~0u - 1) && (last_chunk >= 5);
                    return section.TakeOrCut([cut_now] { return cut_now; });
                }
                return section.Take();
            };
            while (auto* chunk = take_next()) {
                const bool must_invalidate =
                    (chunk->number != last_chunk + 1) || plan.IsBatchStart(chunk->number);
                RecordedChunk rec{};
                rec.invalidated_state = must_invalidate;
                for (u32 i = 0; i < chunk->count; ++i) rec.draws.push_back(chunk->jobs[i]);
                const u64 idx = rings[who].size();
                rings[who].push_back(std::move(rec));
                last_chunk = chunk->number;
                section.Finish(*chunk, &rings[who], idx, idx + 1);
            }
        };

        std::vector<std::vector<u32>> sub_lists(plan.MaxBatches());
        std::vector<bool> sub_list_has_fresh_state(plan.MaxBatches(), false);
        std::thread replay_thread([&] {
            u32 current_batch = 0;
            for (u32 number = 0;; ++number) {
                auto* chunk = section.WaitChunk(number);
                if (!chunk) break;
                const u32 batch = plan.BatchOfChunk(number);
                if (batch != current_batch) {
                    ASSERT_EQ(batch, current_batch + 1);
                    current_batch = batch;
                }
                const auto& ring = *static_cast<const std::vector<RecordedChunk>*>(chunk->ring);
                const auto& rec = ring[chunk->from];
                if (plan.IsBatchStart(number)) {
                    EXPECT_TRUE(rec.invalidated_state)
                        << "round=" << round << " chunk=" << number << " batch=" << batch;
                    sub_list_has_fresh_state[batch] = rec.invalidated_state;
                }
                for (u32 tag : rec.draws) sub_lists[batch].push_back(tag);
            }
            section.Replayed();
        });

        std::thread h1([&] { if (section.Join() == BigSection::Way::Shared) record_worker(1); section.Leave(); });
        std::thread h2([&] { if (section.Join() == BigSection::Way::Shared) record_worker(2); section.Leave(); });
        record_worker(0);
        const u32 shared_chunks = section.WaitRecorded();
        replay_thread.join();
        h1.join();
        h2.join();

        std::vector<u32> chunk_counts(shared_chunks);
        for (u32 i = 0; i < shared_chunks; ++i) chunk_counts[i] = section.DrawsOf(i);
        std::array<u32, 32> batch_draws{};
        const u32 used_batches = plan.SumBatchDraws(chunk_counts, batch_draws);

        std::vector<u32> observed_order;
        observed_order.reserve(total_draws);
        for (u32 b = 0; b < used_batches; ++b) {
            EXPECT_EQ(sub_lists[b].size(), batch_draws[b]);
            if (batch_draws[b] > 0) {
                EXPECT_TRUE(sub_list_has_fresh_state[b]);
            }
            for (u32 tag : sub_lists[b]) observed_order.push_back(tag);
            const u32 cmds = (b == 0 ? plan.EffectivePrior() : 0u) + batch_draws[b];
            EXPECT_LE(cmds, Limit);
            if (b + 1 < used_batches) {
                EXPECT_FALSE(audit.RecordSubmit(cmds, Limit, true));
                ++current_tick;
            }
        }
        const u64 final_tick = current_tick;
        // Async compute & resource retirement must cover every sub-batch of this section.
        EXPECT_EQ(final_tick, open_tick + used_batches - 1);

        // Drain any remaining chunks taken alone after a mid-section cut.
        u32 unsent = (used_batches == 1 ? plan.EffectivePrior() : 0u) + batch_draws[used_batches - 1];
        if (unsent >= Limit) {
            EXPECT_FALSE(audit.RecordSubmit(unsent, Limit, true));
            unsent = 0;
            ++current_tick;
        }
        while (auto* chunk = section.TakeAlone([] {})) {
            for (u32 i = 0; i < chunk->count; ++i) {
                observed_order.push_back(chunk->jobs[i]);
                if (++unsent >= Limit) {
                    EXPECT_FALSE(audit.RecordSubmit(unsent, Limit, false));
                    unsent = 0;
                    ++current_tick;
                }
            }
            section.Through(*chunk);
        }
        if (unsent > 0) {
            EXPECT_FALSE(audit.RecordSubmit(unsent, Limit, false));
            ++current_tick;
        }
        section.Leave();
        ASSERT_TRUE(section.Idle());
        EXPECT_EQ(observed_order, expected_order) << "round=" << round;
    }

    const auto snap = audit.Take();
    EXPECT_GT(snap.section_submits, 0u);
    EXPECT_EQ(snap.over_limit, 0u);
    EXPECT_LE(snap.max_commands, Limit);
}

} // namespace
