// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <span>

#include "common/types.h"

namespace Vulkan {

/// PERF-SGT-606: splits a multi-recorder section across secondary command lists and Vulkan
/// submissions so every submission stays within the FIX-SGT-573 / FEAT-SGT-544 batch limit
/// (64 commands on AMD by default, 512 elsewhere, or SHADGT_BATCH_COMMANDS=16..4096).
///
/// Both the main recorder (BeginChunk / CloseSection) and the Vulkan command thread (OpenSection's
/// replay loop) evaluate the same pure plan, so chunk-to-batch boundaries match deterministically
/// without cross-thread synchronization.
struct SectionBatchPlan {
    u32 limit = 512;
    u32 chunk_draws = 16;
    u32 max_chunks = 32;
    u32 prior_unsent = 0;
    bool flush_before = false;
    u32 first_chunks = 32;
    u32 next_chunks = 32;

    static constexpr SectionBatchPlan Make(u32 limit_, u32 chunk_draws_, u32 max_chunks_,
                                           u32 prior_unsent_) noexcept {
        SectionBatchPlan plan{};
        plan.chunk_draws = std::max(chunk_draws_, 1u);
        plan.max_chunks = std::max(max_chunks_, 1u);
        plan.limit = std::max(limit_, plan.chunk_draws);
        plan.prior_unsent = prior_unsent_;
        plan.flush_before = prior_unsent_ > 0 && prior_unsent_ + plan.chunk_draws > plan.limit;
        const u32 effective_prior = plan.flush_before ? 0u : prior_unsent_;
        plan.first_chunks =
            std::clamp((plan.limit - effective_prior) / plan.chunk_draws, 1u, plan.max_chunks);
        plan.next_chunks = std::clamp(plan.limit / plan.chunk_draws, 1u, plan.max_chunks);
        return plan;
    }

    constexpr u32 EffectivePrior() const noexcept {
        return flush_before ? 0u : prior_unsent;
    }

    /// Which sub-list / submission batch chunk `chunk_index` (0-based) belongs to.
    constexpr u32 BatchOfChunk(u32 chunk_index) const noexcept {
        if (chunk_index < first_chunks) {
            return 0u;
        }
        return 1u + (chunk_index - first_chunks) / next_chunks;
    }

    /// True when `chunk_index` is the first chunk of a fresh secondary command list.
    /// The recorder must invalidate cached pipeline/dynamic/binding state on every batch start,
    /// even if the same recorder took the preceding chunk.
    constexpr bool IsBatchStart(u32 chunk_index) const noexcept {
        if (chunk_index == 0) {
            return true;
        }
        if (chunk_index < first_chunks) {
            return false;
        }
        return (chunk_index - first_chunks) % next_chunks == 0;
    }

    /// Number of secondary command lists actually opened after `total_chunks` were replayed.
    /// Always at least 1 because batch 0 is begun in OpenSection().
    constexpr u32 BatchCount(u32 total_chunks) const noexcept {
        if (total_chunks == 0) {
            return 1u;
        }
        return BatchOfChunk(total_chunks - 1u) + 1u;
    }

    constexpr u32 MaxBatches() const noexcept {
        return BatchCount(max_chunks);
    }

    /// Sums exact draw counts per sub-batch from per-chunk counts. Returns used batch count.
    u32 SumBatchDraws(std::span<const u32> per_chunk, std::span<u32> out_batch_draws) const noexcept {
        const u32 used = BatchCount(static_cast<u32>(per_chunk.size()));
        const u32 cap = std::min<u32>(used, static_cast<u32>(out_batch_draws.size()));
        for (u32 b = 0; b < cap; ++b) {
            out_batch_draws[b] = 0;
        }
        for (u32 i = 0; i < per_chunk.size(); ++i) {
            const u32 b = BatchOfChunk(i);
            if (b < cap) {
                out_batch_draws[b] += per_chunk[i];
            }
        }
        return cap;
    }
};

/// PERF-SGT-606: diagnostic verifier for actual Vulkan submission command counts under FIX-SGT-573
/// semantics (same command counter as NativeRenderer::ChunkFlushCheck).
struct SectionBatchAudit {
    static constexpr size_t Buckets = 8;
    // Buckets: [<=16, 17..32, 33..48, 49..64, 65..128, 129..256, 257..512, >512]
    struct Snapshot {
        u64 submits = 0;
        u64 section_submits = 0;
        u64 over_limit = 0;
        u64 total_commands = 0;
        u32 max_commands = 0;
        std::array<u64, Buckets> hist{};
    };

    static constexpr size_t BucketOf(u32 commands) noexcept {
        if (commands <= 16) return 0;
        if (commands <= 32) return 1;
        if (commands <= 48) return 2;
        if (commands <= 64) return 3;
        if (commands <= 128) return 4;
        if (commands <= 256) return 5;
        if (commands <= 512) return 6;
        return 7;
    }

    /// Records one non-empty graphics submission. Returns true if `commands` exceeded `limit`.
    bool RecordSubmit(u32 commands, u32 limit, bool from_section) noexcept {
        if (commands == 0) {
            return false;
        }
        submits.fetch_add(1, std::memory_order_relaxed);
        if (from_section) {
            section_submits.fetch_add(1, std::memory_order_relaxed);
        }
        total_commands.fetch_add(commands, std::memory_order_relaxed);
        hist[BucketOf(commands)].fetch_add(1, std::memory_order_relaxed);
        u32 prev = max_commands.load(std::memory_order_relaxed);
        while (commands > prev &&
               !max_commands.compare_exchange_weak(prev, commands, std::memory_order_relaxed)) {
        }
        if (commands > limit) {
            over_limit.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    Snapshot Take() noexcept {
        Snapshot out{};
        out.submits = submits.exchange(0, std::memory_order_relaxed);
        out.section_submits = section_submits.exchange(0, std::memory_order_relaxed);
        out.over_limit = over_limit.exchange(0, std::memory_order_relaxed);
        out.total_commands = total_commands.exchange(0, std::memory_order_relaxed);
        out.max_commands = max_commands.exchange(0, std::memory_order_relaxed);
        for (size_t i = 0; i < Buckets; ++i) {
            out.hist[i] = hist[i].exchange(0, std::memory_order_relaxed);
        }
        return out;
    }

    Snapshot Peek() const noexcept {
        Snapshot out{};
        out.submits = submits.load(std::memory_order_relaxed);
        out.section_submits = section_submits.load(std::memory_order_relaxed);
        out.over_limit = over_limit.load(std::memory_order_relaxed);
        out.total_commands = total_commands.load(std::memory_order_relaxed);
        out.max_commands = max_commands.load(std::memory_order_relaxed);
        for (size_t i = 0; i < Buckets; ++i) {
            out.hist[i] = hist[i].load(std::memory_order_relaxed);
        }
        return out;
    }

    std::atomic<u64> submits{0};
    std::atomic<u64> section_submits{0};
    std::atomic<u64> over_limit{0};
    std::atomic<u64> total_commands{0};
    std::atomic<u32> max_commands{0};
    std::array<std::atomic<u64>, Buckets> hist{};
};

} // namespace Vulkan
