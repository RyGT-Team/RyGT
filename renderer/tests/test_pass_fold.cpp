// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/pass_fold.h"

using namespace Vulkan::PassFold;

namespace {
struct Attachment {
    int image_view = 0, image_layout = 1;
    std::array<u32, 4> clear_value{};
    u32 is_clear = 0;
    bool has_depth = false, depth_clear = false, has_stencil = false, stencil_clear = false;
    bool operator==(const Attachment&) const = default;
};
struct State { // RenderState's fields
    std::array<Attachment, 8> color_attachments{};
    Attachment depth_stencil_attachment{};
    u16 width = 1280, height = 1280, num_layers = 2, num_color_attachments = 0, full_detail = 0, smooth = 0;
    bool operator==(const State&) const = default;
};
State Pass(std::initializer_list<int> colors, int depth = 9) {
    State state;
    for (const int view : colors) state.color_attachments[state.num_color_attachments++].image_view = view;
    state.depth_stencil_attachment.image_view = depth;
    state.depth_stencil_attachment.has_depth = state.depth_stencil_attachment.has_stencil = depth != 0;
    return state;
}
constexpr std::array<bool, 8> kNone{};
} // namespace

TEST(PassFold, OnByItselfWithNvidiaOnly) {
    for (const char* const unset : {static_cast<const char*>(nullptr), ""}) {
        EXPECT_TRUE(WantedBy(unset, true));
        EXPECT_FALSE(WantedBy(unset, false));
    }
    for (const bool nvidia : {true, false}) {
        EXPECT_TRUE(WantedBy("1", nvidia));
        EXPECT_FALSE(WantedBy("0", nvidia));
    }
}

TEST(PassFold, FewerColoursFit) {
    const State open = Pass({1, 2});
    EXPECT_EQ(Of(open, Pass({}), kNone), Fit::DepthOnly);
    EXPECT_EQ(Of(open, Pass({0}), kNone), Fit::DepthOnly);
    EXPECT_EQ(Of(open, Pass({0, 0}), kNone), Fit::DepthOnly);
    EXPECT_EQ(Of(open, Pass({1}), kNone), Fit::Fewer);
    EXPECT_EQ(Of(open, Pass({1, 0}), kNone), Fit::Fewer);
    EXPECT_EQ(Of(open, Pass({0, 2}), kNone), Fit::Fewer);
    for (const Fit fit : {Fit::DepthOnly, Fit::Fewer, Fit::Cleared}) EXPECT_TRUE(DoesFit(fit));
    for (u32 i = u32(Fit::NoPass); i < u32(Fit::Count); ++i) EXPECT_FALSE(DoesFit(Fit(i)));
}

TEST(PassFold, MoreOrOthersDoNot) {
    EXPECT_EQ(Of(Pass({1}), Pass({1, 2}), kNone), Fit::More);
    EXPECT_EQ(Of(Pass({}), Pass({1}), kNone), Fit::More);
    EXPECT_EQ(Of(Pass({0, 2}), Pass({1, 2}), kNone), Fit::More);
    EXPECT_EQ(Of(Pass({1, 2}), Pass({3}), kNone), Fit::More);
    EXPECT_EQ(Of(Pass({1, 2}), Pass({2}), kNone), Fit::More); // the right picture in the wrong slot
    State draw = Pass({1});
    draw.color_attachments[0].image_layout = 5;
    EXPECT_EQ(Of(Pass({1, 2}), draw, kNone), Fit::More);
}

TEST(PassFold, NothingIsWrittenThatWasNotBefore) {
    // A slot whose picture could not be made has a format and a mask, but no view: alone it writes nothing, in the open pass it would.
    std::array<bool, 8> writes{true};
    EXPECT_EQ(Of(Pass({1, 2}), Pass({0}), writes), Fit::Formats);
    EXPECT_EQ(Of(Pass({1, 2}), Pass({1}), writes), Fit::Fewer); // its own picture
    writes = {false, true};
    EXPECT_EQ(Of(Pass({1, 2}), Pass({1}), writes), Fit::Formats); // behind its last slot
    writes = {false, false, true};
    EXPECT_EQ(Of(Pass({1, 2}), Pass({1}), writes), Fit::Fewer); // the pass has nothing there
}

TEST(PassFold, ClearsBeginAPass) {
    State draw = Pass({1});
    draw.color_attachments[0].is_clear = 1;
    EXPECT_EQ(Of(Pass({1, 2}), draw, kNone), Fit::Clears);
    draw = Pass({});
    draw.depth_stencil_attachment.depth_clear = true;
    EXPECT_EQ(Of(Pass({1, 2}), draw, kNone), Fit::Clears);
    draw = Pass({});
    draw.depth_stencil_attachment.stencil_clear = true;
    EXPECT_EQ(Of(Pass({1, 2}), draw, kNone), Fit::Clears);
    State open = Pass({1, 2}); // it was cleared when it began: what follows goes on
    open.color_attachments[0].is_clear = 1;
    open.depth_stencil_attachment.depth_clear = true;
    EXPECT_EQ(Of(open, Pass({1, 2}), kNone), Fit::Cleared);
    EXPECT_EQ(Of(open, Pass({}), kNone), Fit::DepthOnly);
}

namespace {
/// As RecordDraw: the same state goes on, one that fits goes on too, all others begin a pass.
struct Recorder {
    State open;
    int passes = 0, clears = 0;
    void Draw(const State& draw) {
        if (passes != 0 && open == draw) return;
        if (passes != 0 && DoesFit(Of(open, draw, kNone))) {
            ForgetClears(open);
            return;
        }
        open = draw;
        ++passes;
        clears += draw.depth_stencil_attachment.depth_clear || draw.depth_stencil_attachment.stencil_clear || draw.color_attachments[0].is_clear;
    }
};
} // namespace

TEST(PassFold, ASecondClearIsNotLost) {
    const State plain = Pass({1, 2});
    for (int kind = 0; kind < 3; ++kind) {
        State clears = plain;
        auto& depth = clears.depth_stencil_attachment;
        if (kind == 0) depth.depth_clear = true, depth.clear_value[0] = 7;
        if (kind == 1) depth.stencil_clear = true, depth.clear_value[1] = 7;
        if (kind == 2) clears.color_attachments[0].is_clear = 1, clears.color_attachments[0].clear_value[2] = 7;
        for (const State& between : {plain, Pass({1}), Pass({})}) {
            Recorder r;
            r.Draw(clears);
            r.Draw(between);
            EXPECT_EQ(r.passes, 1);
            EXPECT_TRUE(r.open == plain); // nothing but the clear is forgotten
            r.Draw(plain);
            EXPECT_EQ(r.passes, 1);
            r.Draw(clears);
            EXPECT_EQ(r.passes, 2);
            EXPECT_EQ(r.clears, 2);
        }
    }
    State open = plain;
    EXPECT_FALSE(ForgetClears(open));
    EXPECT_TRUE(open == plain);
}

TEST(PassFold, SameDepthAndShape) {
    const State open = Pass({1, 2});
    EXPECT_EQ(Of(open, Pass({1}, 8), kNone), Fit::OtherDepth);
    EXPECT_EQ(Of(open, Pass({1}, 0), kNone), Fit::OtherDepth);
    EXPECT_EQ(Of(Pass({1, 2}, 0), Pass({1}, 0), kNone), Fit::OtherDepth); // no depth at all: not asked for
    State draw = Pass({1});
    draw.depth_stencil_attachment.image_layout = 5;
    EXPECT_EQ(Of(open, draw, kNone), Fit::OtherDepth);
    draw = Pass({1});
    draw.depth_stencil_attachment.has_stencil = false;
    EXPECT_EQ(Of(open, draw, kNone), Fit::OtherDepth);
    for (u16 State::*const field : {&State::width, &State::height, &State::num_layers, &State::full_detail, &State::smooth}) {
        draw = Pass({1});
        ++(draw.*field);
        EXPECT_EQ(Of(open, draw, kNone), Fit::OtherShape);
    }
}

TEST(PassFold, OnlyTheEyes) {
    State state = Pass({1});
    EXPECT_TRUE(OfEyes(state));
    state.num_layers = 1;
    EXPECT_FALSE(OfEyes(state));
    state = Pass({1});
    state.width = 1024, state.height = 256; // the mirrors
    EXPECT_FALSE(OfEyes(state));
}
