// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <memory>
#include <thread>
#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/code_pages.h"

using Vulkan::CodePages;

TEST(CodePages, OnlyNotedPiecesCount) {
    const auto pages = std::make_unique<CodePages>();
    EXPECT_FALSE(pages->Touches(0, u64{1} << 32));
    pages->Note(0x200010000, 0x100);
    EXPECT_TRUE(pages->Touches(0x200010000, 1));
    EXPECT_TRUE(pages->Touches(0x20001ffff, 1));
    EXPECT_FALSE(pages->Touches(0x200020000, 0x10000));
    EXPECT_FALSE(pages->Touches(0x200000000, 0x10000));
    EXPECT_TRUE(pages->Touches(0x200000000, 0x10001));
    EXPECT_TRUE(pages->Touches(0x100000000, u64{8} << 30)); // a large unmap around it
}

TEST(CodePages, ACodeOverTheEdgeOfAPieceNotesBoth) {
    const auto pages = std::make_unique<CodePages>();
    pages->Note(0x3000fff0, 0x20);
    EXPECT_TRUE(pages->Touches(0x30000000, 0x100));
    EXPECT_TRUE(pages->Touches(0x3001ff00, 0x100));
    EXPECT_FALSE(pages->Touches(0x30020000, 0x100));
}

TEST(CodePages, EdgesOfAWordAndOfTheAddresses) {
    const auto pages = std::make_unique<CodePages>();
    constexpr u64 Piece = u64{1} << CodePages::PageBits;
    pages->Note(63 * Piece, Piece);
    pages->Note(64 * Piece, 1);
    EXPECT_TRUE(pages->Touches(63 * Piece, 1));
    EXPECT_TRUE(pages->Touches(64 * Piece, 1));
    EXPECT_FALSE(pages->Touches(62 * Piece, Piece));
    EXPECT_FALSE(pages->Touches(65 * Piece, 200 * Piece));
    pages->Note(CodePages::Limit - 1, 1);
    EXPECT_TRUE(pages->Touches(CodePages::Limit - Piece, Piece));
    // What cannot be noted counts, nothing does not.
    EXPECT_TRUE(pages->Touches(CodePages::Limit, 1));
    EXPECT_TRUE(pages->Touches(CodePages::Limit - 2 * Piece, 4 * Piece));
    EXPECT_FALSE(pages->Touches(64 * Piece, 0));
}

// The order the records rely on: whoever notes code looks at the unmaps' count afterwards, whoever unmaps counts first and looks at
// the notes afterwards. Never may both miss the other.
TEST(CodePages, AnUnmapWhileCodeIsNotedIsSeenByOneOfTheTwo) {
    const auto pages = std::make_unique<CodePages>();
    std::atomic<u64> unmaps{0}, of_code{0};
    std::atomic<u32> round{0}, done{0};
    constexpr u32 Rounds = 20000;
    std::atomic<u64> epoch_of_unmap{0};
    std::thread other{[&] {
        for (u32 i = 1; i <= Rounds; ++i) {
            while (round.load(std::memory_order_acquire) != i) {
            }
            unmaps.fetch_add(1, std::memory_order_seq_cst);
            if (pages->Touches(u64{i} << CodePages::PageBits, 0x1000)) of_code.fetch_add(1, std::memory_order_seq_cst);
            done.store(i, std::memory_order_release);
        }
    }};
    u32 both_missed = 0;
    for (u32 i = 1; i <= Rounds; ++i) {
        const u64 before = unmaps.load(std::memory_order_seq_cst), epoch = of_code.load(std::memory_order_seq_cst);
        round.store(i, std::memory_order_release);
        pages->Note(u64{i} << CodePages::PageBits, 0x1000);
        const bool kept = unmaps.load(std::memory_order_seq_cst) == before;
        while (done.load(std::memory_order_acquire) != i) {
        }
        both_missed += kept && of_code.load(std::memory_order_seq_cst) == epoch;
    }
    other.join();
    EXPECT_EQ(both_missed, 0u);
}