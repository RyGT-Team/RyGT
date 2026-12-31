// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <memory>
#include <vector>
#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/job_shaders.h"

using Shaders = Vulkan::JobShaders<int>;

namespace {
int Found(Shaders& shaders, const Shaders::Key& key, const std::vector<u64>& inputs) {
    const auto* const entry = shaders.Find(key, [&](const auto& it) { return it.inputs == inputs; });
    return entry ? entry->found : 0;
}
} // namespace

TEST(JobShaders, OnlyTheVerySameKeyAndInputsAreFound) {
    const auto shaders = std::make_unique<Shaders>();
    const Shaders::Key key{0x5972569e, 3, {8, 1, 0x21, 0x90}};
    EXPECT_EQ(Found(*shaders, key, {1, 2, 3}), 0);
    shaders->For(key, {1, 2, 3}).found = 7;
    EXPECT_EQ(Found(*shaders, key, {1, 2, 3}), 7);
    EXPECT_EQ(Found(*shaders, key, {1, 2, 4}), 0);
    auto other = key;
    other.epoch = 4;
    EXPECT_EQ(Found(*shaders, other, {1, 2, 3}), 0);
    for (size_t i = 0; i < key.settings.size(); ++i) {
        other = key;
        other.settings[i] ^= 0x100;
        EXPECT_EQ(Found(*shaders, other, {1, 2, 3}), 0) << i;
    }
    other = key;
    other.program ^= 1;
    EXPECT_EQ(Found(*shaders, other, {1, 2, 3}), 0);
}

TEST(JobShaders, NoProgramIsNeverFound) {
    const auto shaders = std::make_unique<Shaders>();
    EXPECT_EQ(Found(*shaders, {}, {}), 0);
}

TEST(JobShaders, VariantsInTurnAreAllKept) {
    const auto shaders = std::make_unique<Shaders>();
    const Shaders::Key key{0x34c219918a360b66, 0, {}};
    for (u64 i = 0; i < Shaders::Ways; ++i) shaders->For(key, {i}).found = int(i) + 1;
    for (int round = 0; round < 3; ++round) {
        for (u64 i = 0; i < Shaders::Ways; ++i) EXPECT_EQ(Found(*shaders, key, {i}), int(i) + 1);
    }
    shaders->For(key, {2}).found = 30; // the same once more takes no second place
    for (u64 i = 0; i < Shaders::Ways; ++i) EXPECT_EQ(Found(*shaders, key, {i}), i == 2 ? 30 : int(i) + 1);
    shaders->For(key, {100}).found = 101; // one more: the oldest goes
    EXPECT_EQ(Found(*shaders, key, {0}), 0);
    EXPECT_EQ(Found(*shaders, key, {1}), 2);
    EXPECT_EQ(Found(*shaders, key, {100}), 101);
}

TEST(JobShaders, TheOneFoundLastIsAskedFirst) {
    const auto shaders = std::make_unique<Shaders>();
    const Shaders::Key key{5, 0, {}};
    for (u64 i = 0; i < 4; ++i) shaders->For(key, {i}).found = int(i) + 1;
    EXPECT_EQ(Found(*shaders, key, {1}), 2);
    int asked = 0;
    EXPECT_NE(shaders->Find(key, [&](const auto& it) { return ++asked, it.inputs == std::vector<u64>{1}; }), nullptr);
    EXPECT_EQ(asked, 1);
}

TEST(JobShaders, ProgramsAtOnePlaceDoNotAnswerForEachOther) {
    const auto shaders = std::make_unique<Shaders>();
    for (u64 i = 1; i <= 700; ++i) shaders->For({i, 0, {}}, {}).found = int(i);
    int there = 0;
    for (u64 i = 1; i <= 700; ++i) {
        const int found = Found(*shaders, {i, 0, {}}, {});
        EXPECT_TRUE(found == 0 || found == int(i)) << i;
        there += found != 0;
    }
    EXPECT_GT(there, 400);
    EXPECT_LE(there, 512);
}