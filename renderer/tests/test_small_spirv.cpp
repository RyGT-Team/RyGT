// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

#include "shader_recompiler/backend/spirv/small_spirv.h"
#include "shader_recompiler/backend/spirv/small_spirv_maths.h"
#include "shader_recompiler/backend/spirv/small_spirv_repeats.h"
#include "video_core/renderer_vulkan/pipeline_retention_budget.h"

using Shader::Backend::SPIRV::SmallSpirv::GroupNoContraction;

namespace {
constexpr u32 Decorate3 = 3u << 16 | 71, Decorate4 = 4u << 16 | 71;

std::vector<u32> Module(u32 values) {
    std::vector<u32> code{0x07230203, 0x10600, 0, 1000, 0, Decorate4, 500, 33, 7}; // Binding 7
    for (u32 i = 0; i < values; ++i) {
        code.insert(code.end(), {Decorate3, 100 + i, 42});
        if (i == 1) code.insert(code.end(), {Decorate4, 500, 34, 0}); // DescriptorSet 0
    }
    code.insert(code.end(), {2u << 16 | 19, 1, 1u << 16 | 56}); // OpTypeVoid, OpFunctionEnd
    return code;
}
} // namespace

// PERF-SGT-606
TEST(SmallSpirv, NoContractionThroughOneGroup) {
    auto code = Module(6);
    const size_t before = code.size();
    ASSERT_TRUE(GroupNoContraction(code));
    EXPECT_EQ(code, (std::vector<u32>{0x07230203, 0x10600, 0, 1001, 0, Decorate4, 500, 33, 7, Decorate3, 1000, 42, 2u << 16 | 73, 1000,
                                      8u << 16 | 74, 1000, 100, 101, 102, 103, 104, 105, Decorate4, 500, 34, 0, 2u << 16 | 19, 1, 1u << 16 | 56}));
    EXPECT_EQ(before - code.size(), 5u);
}

TEST(SmallSpirv, TooFewStayAsTheyAre) {
    for (const u32 values : {0u, 1u, 3u}) {
        auto code = Module(values);
        const auto before = code;
        EXPECT_FALSE(GroupNoContraction(code));
        EXPECT_EQ(code, before);
    }
}

TEST(SmallSpirv, MoreThanOneInstructionHolds) {
    auto code = Module(70000);
    ASSERT_TRUE(GroupNoContraction(code));
    size_t targets = 0, lists = 0;
    for (size_t at = 5; at < code.size(); at += code[at] >> 16) {
        ASSERT_NE(code[at] >> 16, 0u);
        if ((code[at] & 0xffff) == 74) targets += (code[at] >> 16) - 2, ++lists;
    }
    EXPECT_EQ(targets, 70000u);
    EXPECT_EQ(lists, 2u);
}

TEST(SmallSpirv, CutShortStaysAsItIs) {
    auto code = Module(6);
    code[code.size() - 1] = 9u << 16 | 56;
    EXPECT_FALSE(GroupNoContraction(code));
}

namespace {
constexpr u32 Op(u32 words, u32 op) { return words << 16 | op; }

/// void main() with float a = 1, b = 2: x = a + b; if (true) { y = a + b; z = -y; } else { u = a * b; } after: v = a * b, w = a + b
std::vector<u32> Branches() {
    return {0x07230203, 0x10600, 0, 40, 0,
            Op(3, 71), 10, 42, Op(3, 71), 11, 42, Op(3, 71), 13, 42, Op(3, 71), 14, 42, Op(3, 71), 15, 42, // NoContraction
            Op(2, 19), 1, Op(3, 33), 2, 1, Op(3, 22), 3, 32, Op(2, 20), 4, Op(3, 41), 4, 5,
            Op(4, 43), 3, 6, 0x3f800000, Op(4, 43), 3, 7, 0x40000000, Op(4, 43), 3, 8, 0x40400000, // the last one: used by nothing
            Op(5, 54), 1, 20, 0, 2,
            Op(2, 248), 21, Op(5, 129), 3, 10, 6, 7, Op(3, 247), 24, 0, Op(4, 250), 5, 22, 23,
            Op(2, 248), 22, Op(5, 129), 3, 11, 6, 7, Op(4, 127), 3, 12, 11, Op(2, 249), 24,
            Op(2, 248), 23, Op(5, 133), 3, 13, 6, 7, Op(2, 249), 24,
            Op(2, 248), 24, Op(5, 133), 3, 14, 6, 7, Op(5, 129), 3, 15, 6, 7, Op(1, 253), Op(1, 56)};
}

std::vector<std::vector<u32>> Of(const std::vector<u32>& code, u32 op) {
    std::vector<std::vector<u32>> found;
    for (size_t at = 5; at < code.size(); at += code[at] >> 16) {
        if ((code[at] & 0xffff) == op) found.emplace_back(code.begin() + at + 1, code.begin() + at + (code[at] >> 16));
    }
    return found;
}
} // namespace

TEST(SmallSpirv, TheFirstOneWhereItIsOnEveryWay) {
    auto code = Branches();
    ASSERT_TRUE(Shader::Backend::SPIRV::SmallSpirv::JoinRepeats(code));
    using Words = std::vector<std::vector<u32>>;
    EXPECT_EQ(Of(code, 129), (Words{{3, 10, 6, 7}})) << "a sum made before the branch is there in it and behind it";
    EXPECT_EQ(Of(code, 133), (Words{{3, 13, 6, 7}, {3, 14, 6, 7}})) << "a product of one branch is not there behind it";
    EXPECT_EQ(Of(code, 127), (Words{{3, 12, 10}})) << "what used the second takes the first";
    EXPECT_EQ(Of(code, 71), (Words{{10, 42}, {13, 42}, {14, 42}})) << "nothing names one that is gone";
}

TEST(SmallSpirv, AnExactAndALooseOneAreTwo) {
    auto code = Branches();
    code[9] = 39; // the second sum's mark goes to another value
    ASSERT_TRUE(Shader::Backend::SPIRV::SmallSpirv::JoinRepeats(code));
    EXPECT_EQ(Of(code, 129).size(), 2u);
}

TEST(SmallSpirv, NotKnownKeepsWhatItNames) {
    auto code = Branches();
    const size_t end = code.size() - 2;
    code.insert(code.begin() + end, {Op(3, 9999), 11, 15});
    EXPECT_FALSE(Shader::Backend::SPIRV::SmallSpirv::JoinRepeats(code));
}

TEST(SmallSpirv, ConstantsNothingNamesGo) {
    auto code = Branches();
    ASSERT_TRUE(Shader::Backend::SPIRV::SmallSpirv::DropUnused(code));
    EXPECT_EQ(Of(code, 43).size(), 2u);
    EXPECT_EQ(Of(code, 22).size(), 1u);
}

TEST(SmallSpirv, MultiplyAddsByTheShortOne) {
    std::vector<u32> code{0x07230203, 0x10600, 0, 60, 0, Op(2, 17), 1, Op(6, 11), 9, 0x4c534c47, 0x6474732e, 0x3035342e, 0, Op(3, 71), 30, 42, Op(3, 71), 40, 42,
                          Op(3, 22), 3, 32, Op(3, 22), 4, 64, Op(5, 54), 1, 20, 0, 2, Op(2, 248), 21};
    for (u32 i = 0; i < 6; ++i) code.insert(code.end(), {Op(8, 12), 3, 30 + i, 9, 50, 6, 7, 8});
    code.insert(code.end(), {Op(8, 12), 4, 40, 9, 50, 6, 7, 8, Op(7, 12), 3, 41, 9, 37, 6, 7, Op(1, 253), Op(1, 56)}); // of 64 bits; FMin
    auto few = code;
    ASSERT_TRUE(Shader::Backend::SPIRV::SmallSpirv::ShortenFma(code));
    EXPECT_EQ(Of(code, 4427).size(), 6u);
    EXPECT_EQ(Of(code, 4427).front(), (std::vector<u32>{3, 30, 6, 7, 8}));
    EXPECT_EQ(Of(code, 12).size(), 2u) << "another width and another function stay";
    EXPECT_EQ(Of(code, 71), (std::vector<std::vector<u32>>{{40, 42}}));
    EXPECT_EQ(Of(code, 17), (std::vector<std::vector<u32>>{{1}, {6030}}));
    EXPECT_EQ((code[7] & 0xffff), 17u);
    EXPECT_EQ(Of(code, 10), (std::vector<std::vector<u32>>{{0x5f565053, 0x5f52484b, 0x00616d66}})) << "SPV_KHR_fma";
    few.erase(few.end() - 17 - 8, few.end() - 17);
    EXPECT_FALSE(Shader::Backend::SPIRV::SmallSpirv::ShortenFma(few)) << "five are not worth it";
}

// PERF-SGT-610
namespace {
namespace Small = Shader::Backend::SPIRV::SmallSpirv;
using Words = std::vector<std::vector<u32>>;

/// A shader of one block: values 50 and 51 are decimals handed to it. Each of 30 to 34 is marked NoContraction.
std::vector<u32> Sums(u32 stage, std::vector<u32> body, bool depth = false) {
    std::vector<u32> code{0x07230203, 0x10600, 0, 100, 0, Op(6, 11), 9, 0x4c534c47, 0x6474732e, 0x3035342e, 0, Op(5, 15), stage, 20, 0x6e69616d, 0};
    if (depth) code.insert(code.end(), {Op(3, 16), 20, 12}); // DepthReplacing
    for (u32 i = 0; i < 5; ++i) code.insert(code.end(), {Op(3, 71), 30 + i, 42});
    code.insert(code.end(), {Op(4, 71), 60, 11, 0, Op(4, 71), 61, 30, 0}); // 60: the position; 61: a place of its own
    code.insert(code.end(), {Op(2, 19), 1, Op(3, 33), 2, 1, Op(3, 22), 3, 32, Op(4, 21), 4, 32, 0, Op(4, 32), 5, 3, 3, Op(4, 43), 3, 50, 0x3f800000,
                             Op(4, 43), 3, 51, 0x40000000, Op(4, 59), 5, 60, 3, Op(4, 59), 5, 61, 3, Op(5, 54), 1, 20, 0, 2, Op(2, 248), 21});
    code.insert(code.end(), body.begin(), body.end());
    code.insert(code.end(), {Op(1, 253), Op(1, 56)});
    return code;
}
const std::vector<u32> TimesAndPlus{Op(5, 133), 3, 30, 50, 51, Op(5, 129), 3, 31, 30, 51, Op(3, 62), 61, 31};
} // namespace

TEST(SmallSpirvMaths, APixelsSumIsRoundedOnce) {
    auto code = Sums(4, TimesAndPlus);
    ASSERT_TRUE(Small::Maths::Run(code, Small::Rounding, false));
    EXPECT_EQ(Of(code, 12), (Words{{3, 31, 9, 50, 50, 51, 51}}));
    EXPECT_TRUE(Of(code, 133).empty() && Of(code, 129).empty());
    EXPECT_EQ(Of(code, 71), (Words{{60, 11, 0}, {61, 30, 0}})) << "no mark is left";
}

TEST(SmallSpirvMaths, NotWhereADepthOrAPlaceIsMade) {
    for (auto code : {Sums(4, TimesAndPlus, true), Sums(0, TimesAndPlus), Sums(5, TimesAndPlus)}) {
        ASSERT_TRUE(Small::Maths::Run(code, Small::Rounding, false));
        EXPECT_EQ(Of(code, 133).size(), 1u);
        EXPECT_EQ(Of(code, 71).size(), 7u) << "every mark stays";
    }
}

TEST(SmallSpirvMaths, WhatBecomesAWholeNumberStaysExact) { // GT7's tunnel ceilings
    auto code = Sums(4, {Op(5, 131), 3, 30, 50, 51, Op(4, 109), 4, 40, 30, Op(5, 131), 3, 31, 51, 50, Op(3, 62), 61, 31, Op(3, 62), 61, 40});
    ASSERT_TRUE(Small::Maths::Run(code, Small::Rounding, false));
    EXPECT_EQ(Of(code, 71), (Words{{30, 42}, {60, 11, 0}, {61, 30, 0}}));
}

TEST(SmallSpirvMaths, APositionStaysExact) {
    auto code = Sums(0, {Op(5, 129), 3, 30, 50, 51, Op(5, 131), 3, 31, 30, 51, Op(5, 133), 3, 32, 50, 51, Op(3, 62), 60, 31, Op(3, 62), 61, 32});
    ASSERT_TRUE(Small::Maths::Run(code, Small::Places, false));
    const auto marks = Of(code, 71);
    EXPECT_NE(std::ranges::find(marks, std::vector<u32>{30, 42}), marks.end()) << "the position is made of it";
    EXPECT_NE(std::ranges::find(marks, std::vector<u32>{31, 42}), marks.end());
    EXPECT_EQ(std::ranges::find(marks, std::vector<u32>{32, 42}), marks.end()) << "only the pixel shader gets it";
}

TEST(SmallSpirvMaths, NothingAskedForNothingDone) {
    auto code = Sums(4, TimesAndPlus);
    const auto before = code;
    EXPECT_FALSE(Small::Maths::Run(code, Small::Meaning, true));
    EXPECT_EQ(code, before);
}

// FIX-SGT-612
TEST(SmallSpirv, SaysThatItIsSmall) {
    auto code = Branches();
    code[2] = 0x00080001;
    EXPECT_FALSE(Small::IsSmall(code));
    Small::MarkSmall(code);
    EXPECT_TRUE(Small::IsSmall(code));
    EXPECT_EQ(code[2] >> 16, 8u) << "whose generator it was stays";
    EXPECT_FALSE(Small::IsSmall({}));
}
// PERF-SGT-607
TEST(PipelineRetention, AModuleGoesOnceBuiltAndNotOnScreen) {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    const Clock::time_point now{1000s};
    const auto may_go = [&](bool building, std::optional<Clock::time_point> asked) { return Vulkan::ModuleMayGo(building, asked, now, Clock::duration{30s}); };
    EXPECT_FALSE(may_go(true, std::nullopt)) << "its build still reads it";
    EXPECT_FALSE(may_go(true, now - 100s));
    EXPECT_TRUE(may_go(false, std::nullopt)) << "built for a car that is gone";
    EXPECT_FALSE(may_go(false, now)) << "on screen";
    EXPECT_FALSE(may_go(false, now - 29s));
    EXPECT_TRUE(may_go(false, now - 30s));
}
