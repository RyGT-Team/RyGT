// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-370: choosing the kept idle textures (Vulkan::ChooseKeptTextures).
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <random>
#include <unordered_map>
#include <vector>

#include "video_core/renderer_vulkan/kept_texture_set.h"

namespace {
using Vulkan::ChooseKeptTextures;
using Vulkan::KeptTextureCandidate;
using Vulkan::KeptTexturesPerAddress;
using Vulkan::KeptTextureSet;

// Entries are keys only: these pointers are never read through.
char storage[4096];
const Native::ImageEntry* Entry(std::size_t n) {
    return reinterpret_cast<const Native::ImageEntry*>(storage + n);
}

// The choice as EvictImages made it before PERF-SGT-370, with a map made for each choice.
std::uint64_t ChooseAsBefore(std::vector<KeptTextureCandidate> candidates, std::uint64_t budget,
                             std::vector<const Native::ImageEntry*>& kept) {
    std::ranges::sort(candidates, std::greater{}, &KeptTextureCandidate::last_use);
    std::unordered_map<std::uint64_t, std::uint32_t> kept_at;
    std::uint64_t bytes = 0;
    for (const auto& candidate : candidates) {
        if (kept_at[candidate.address] >= 4) {
            continue;
        }
        if (bytes + candidate.size > budget) {
            break;
        }
        bytes += candidate.size;
        ++kept_at[candidate.address];
        kept.push_back(candidate.entry);
    }
    return bytes;
}

TEST(KeptTextureChoice, NewestFirstUntilTheBudget) {
    std::vector<KeptTextureCandidate> candidates{
        {Entry(0), 10, 100, 0x1000}, {Entry(1), 30, 100, 0x2000}, {Entry(2), 20, 100, 0x3000}};
    KeptTexturesPerAddress at_address;
    KeptTextureSet kept;
    EXPECT_EQ(ChooseKeptTextures(candidates, 200, 4, at_address, kept), 200u);
    EXPECT_TRUE(kept.contains(Entry(1)));
    EXPECT_TRUE(kept.contains(Entry(2)));
    EXPECT_FALSE(kept.contains(Entry(0)));
    EXPECT_EQ(candidates.front().last_use, 30u); // left sorted, newest first
}

TEST(KeptTextureChoice, AtMostFourAtOneAddressThenTheNextAddress) {
    std::vector<KeptTextureCandidate> candidates;
    for (std::size_t i = 0; i < 6; ++i) {
        candidates.push_back({Entry(i), 100 - i, 10, 0x100a0b0000});
    }
    candidates.push_back({Entry(6), 1, 10, 0x200000});
    KeptTexturesPerAddress at_address;
    KeptTextureSet kept;
    EXPECT_EQ(ChooseKeptTextures(candidates, 1000, 4, at_address, kept), 50u);
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_TRUE(kept.contains(Entry(i)));
    }
    EXPECT_FALSE(kept.contains(Entry(4)));
    EXPECT_FALSE(kept.contains(Entry(5)));
    EXPECT_TRUE(kept.contains(Entry(6))); // a full address skips, it does not stop the choice
}

TEST(KeptTextureChoice, AnotherChoiceStartsFromNothingAndKeepsTheStorage) {
    std::vector<KeptTextureCandidate> first;
    for (std::size_t i = 0; i < 2000; ++i) {
        first.push_back({Entry(i), i, 1, 0x10000 + (i % 500) * 0x100});
    }
    KeptTexturesPerAddress at_address;
    KeptTextureSet kept;
    ChooseKeptTextures(first, ~0ull, 4, at_address, kept);
    const auto buckets = at_address.bucket_count();
    ASSERT_EQ(at_address.size(), 500u);

    std::vector<KeptTextureCandidate> second{{Entry(3000), 5, 1, 0x10000}};
    EXPECT_EQ(ChooseKeptTextures(second, ~0ull, 4, at_address, kept), 1u);
    EXPECT_TRUE(kept.contains(Entry(3000)));
    EXPECT_FALSE(kept.contains(Entry(0)));    // the last set is gone
    EXPECT_EQ(at_address.size(), 1u);          // counts start again at 0
    EXPECT_EQ(at_address.bucket_count(), buckets); // nothing freed or allocated again
}

TEST(KeptTextureChoice, SameSetAsBeforeOnRandomWalks) {
    std::mt19937_64 random{359};
    KeptTexturesPerAddress at_address;
    KeptTextureSet kept;
    for (int round = 0; round < 200; ++round) {
        std::vector<KeptTextureCandidate> candidates(random() % 600);
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            // last uses differ, so both sorts agree (std::ranges::sort is not stable)
            candidates[i] = {Entry(i), (random() % 1000) * 1000 + i, 1 + random() % (64 << 10),
                             0x100000000ull + (random() % 40) * 0x10000};
        }
        const std::uint64_t budget = random() % (8u << 20);
        std::vector<const Native::ImageEntry*> expected;
        const auto expected_bytes = ChooseAsBefore(candidates, budget, expected);
        std::vector<const Native::ImageEntry*> chosen;
        ASSERT_EQ(ChooseKeptTextures(candidates, budget, 4, at_address, kept), expected_bytes);
        for (const auto& candidate : candidates) {
            if (kept.contains(candidate.entry)) chosen.push_back(candidate.entry);
        }
        std::ranges::sort(chosen);
        std::ranges::sort(expected);
        ASSERT_EQ(chosen, expected) << "round " << round;
    }
}
} // namespace
