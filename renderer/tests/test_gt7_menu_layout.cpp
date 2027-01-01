// SPDX-License-Identifier: GPL-2.0-or-later
// The 16:9 panel of GT7's menus inside a wider or a taller display (FEAT-SGT-243).
#include <utility>
#include <gtest/gtest.h>
#include "ryty_gpu/gt7_menu_layout.h"

using Gt7MenuLayout::Panel;
using Gt7MenuLayout::Shaped;

namespace {
void ExpectPanel(unsigned display_w, unsigned display_h, unsigned w, unsigned h) {
    const auto panel = Panel(display_w, display_h);
    EXPECT_EQ(panel.width, w) << display_w << "x" << display_h;
    EXPECT_EQ(panel.height, h) << display_w << "x" << display_h;
}
} // namespace

// FIX-GT7-993
TEST(Gt7MenuLayout, ReplayStencilUsesTheFullScene) {
    using Gt7MenuLayout::SceneViewport;
    EXPECT_TRUE(SceneViewport({2304, 1440}, 1152, -720, 1152, 720));
    EXPECT_TRUE(SceneViewport({2560, 1440}, 1280, -720, 1280, 720));
    EXPECT_TRUE(SceneViewport({2004, 1253}, 1002, -626.5f, 1002, 626.5f));
    EXPECT_FALSE(SceneViewport({2304, 1440}, 576, -360, 1152, 720));
    EXPECT_FALSE(SceneViewport({2304, 1440}, 1152, -720, 1153, 720));
    EXPECT_FALSE(SceneViewport({2304, 1440}, 1152, 720, 1152, 720));
    EXPECT_FALSE(SceneViewport({}, 0, 0, 0, 0));
}

// FEAT-GT7-670
TEST(Gt7MenuLayout, NativeTallMenuDefaultAndOverrides) {
    using Gt7MenuLayout::FullHeight;
    EXPECT_TRUE(FullHeight(1.6f, {2560, 1600}, nullptr));
    EXPECT_TRUE(FullHeight(1.6f, {1920, 1200}, ""));
    EXPECT_TRUE(FullHeight(1.6f, {3456, 2160}, "1"));
    EXPECT_FALSE(FullHeight(1.6f, {2560, 1600}, "0"));
    EXPECT_FALSE(FullHeight(1.6f, {1920, 1080}, nullptr));
    EXPECT_FALSE(FullHeight(1.6f, {0, 0}, "1"));
    EXPECT_FALSE(FullHeight(4.f / 3.f, {1920, 1440}, "1"));
    EXPECT_FALSE(FullHeight(16.f / 9.f, {1920, 1080}, nullptr));
    EXPECT_FALSE(FullHeight(32.f / 9.f, {5120, 1440}, nullptr));
    EXPECT_TRUE(Gt7MenuLayout::NativeTallMenus(nullptr));
    EXPECT_FALSE(Gt7MenuLayout::NativeTallMenus("0"));
}

// FIX-GT7-671: the globe's downsample pass and the full-size map overlay
// share a texture shader but only the former is a full-scene backdrop.
TEST(Gt7MenuLayout, GlobeBackdropExcludesMapAndWidgets) {
    using Gt7MenuLayout::Backdrop;
    EXPECT_TRUE(Backdrop(960, 540));
    EXPECT_FALSE(Backdrop(1938, 1098));
    EXPECT_FALSE(Backdrop(1920, 1080));
    EXPECT_FALSE(Backdrop(960, 600));
    EXPECT_FALSE(Backdrop(360, 360));
    EXPECT_FALSE(Backdrop(0, 0));
}

// FIX-GT7-673
TEST(Gt7MenuLayout, CursorTileCoversThePointerAtBothEdges) {
    using namespace Gt7MenuLayout;
    EXPECT_EQ(CursorSpan(3456, 48, Canvas.width), 104u);
    EXPECT_EQ(CursorSpan(2160, 60, Canvas.height), 136u);
    for (int width : {1280, 1680, 1920, 2560, 3456, 3459, 3840}) {
        const int span = int(CursorSpan(width, 48, Canvas.width));
        const int sprite = (width * 48 + 1919) / 1920;
        for (int x : {0, 1, 9, width / 2, width - sprite, width - 1}) {
            const int left = CursorOrigin(x, width - span);
            EXPECT_GE(left, 0);
            EXPECT_LE(left, x);
            EXPECT_GE(left + span, std::min(width, x + sprite));
            EXPECT_LE(left + span, width);
        }
    }
}

// FIX-GT7-675
TEST(Gt7MenuLayout, GrainFollowsTheOutputAcrossAlignedSurfaces) {
    using Gt7MenuLayout::GrainBand;
    EXPECT_FLOAT_EQ(GrainBand({3456, 2160}, {2560, 1600}), 1944.f);
    EXPECT_FLOAT_EQ(GrainBand({1440, 896}, {2560, 1600}), 806.4f);
    EXPECT_EQ(GrainBand({2560, 1080}, {2560, 1600}), 0.f);
    EXPECT_EQ(GrainBand({16, 10}, {2560, 1600}), 0.f);
    EXPECT_EQ(GrainBand({3456, 2160}, {1920, 1080}), 0.f);
    EXPECT_EQ(GrainBand({3456, 2160}, {}), 0.f);
}

// FIX-GT7-674: use the guest viewport, not the doubled blur backing.
TEST(Gt7MenuLayout, InstructorPanelUsesCanvasRows) {
    using Gt7MenuLayout::InstructorPanel;
    EXPECT_TRUE(InstructorPanel(1920, 480));
    EXPECT_FALSE(InstructorPanel(1920, 960));
    EXPECT_FALSE(InstructorPanel(1920, 1080));
    EXPECT_FALSE(InstructorPanel(960, 480));
    EXPECT_FALSE(InstructorPanel(0, 0));
}

// FIX-GT7-672: only the full-page menu capture needs the previous HUD. The
// smaller glass panel starts below the system bar, and the half-size
// backdrop and artwork take different paths.
TEST(Gt7MenuLayout, ReadbackUsesTheGuestCanvas) {
    using namespace Gt7MenuLayout;
    EXPECT_TRUE(MenuGlass(1920, 1080));
    EXPECT_TRUE(FullPage(1920, 1080));
    EXPECT_TRUE(MenuGlass(1920, 1000));
    EXPECT_FALSE(FullPage(1920, 1000));
    EXPECT_FALSE(MenuGlass(1920, 999));
    EXPECT_FALSE(MenuGlass(1920, 1200));
    EXPECT_FALSE(MenuGlass(960, 540));
    EXPECT_FALSE(MenuGlass(3840, 2160));
    EXPECT_FALSE(MenuGlass(360, 70));
    EXPECT_TRUE(CircuitArtwork(3840, 2160));
    EXPECT_FALSE(CircuitArtwork(3456, 2160));
    EXPECT_FALSE(CircuitArtwork(1920, 1080));
}

// FIX-GT7-984: the guest can load higher resolution art without resizing the blur.
TEST(Gt7MenuLayout, MissionArtworkUsesGuestImages) {
    using Gt7MenuLayout::MissionArtwork;
    EXPECT_TRUE(MissionArtwork(4, 1920, 1080));
    EXPECT_TRUE(MissionArtwork(4, 3840, 2160));
    EXPECT_TRUE(MissionArtwork(30, 960, 540));
    EXPECT_TRUE(MissionArtwork(30, 1920, 1080));
    EXPECT_FALSE(MissionArtwork(4, 960, 540));
    EXPECT_FALSE(MissionArtwork(30, 3840, 2160));
    EXPECT_FALSE(MissionArtwork(30, 432, 432));
    EXPECT_FALSE(MissionArtwork(4, 3456, 2160));
    EXPECT_FALSE(MissionArtwork(6, 1920, 1080));
}

// FIX-GT7-984: use the blur viewport, not the cover or its shadow.
TEST(Gt7MenuLayout, LockedMissionCard) {
    using Gt7MenuLayout::MissionCard;
    EXPECT_TRUE(MissionCard(217, 217));
    EXPECT_FALSE(MissionCard(217, 216));
    EXPECT_FALSE(MissionCard(216, 217));
    EXPECT_FALSE(MissionCard(356, 356));
    EXPECT_FALSE(MissionCard(432, 432));
}

// PERF-GT7-988: UV limits include the linear filter and clip to panel edges.
TEST(Gt7MenuLayout, MissionCaptureStaysInsidePanel) {
    using Gt7MenuLayout::MissionSpan;
    const auto x = MissionSpan(.384895831f, .610937476f, 3456);
    EXPECT_LE(x.start, 1329u);
    EXPECT_GE(x.start + x.length, 2113u);
    EXPECT_LT(x.length, 800u);
    const auto y = MissionSpan(.745370388f, 1.14722228f, 1944);
    EXPECT_EQ(y.start + y.length, 1944u);
    EXPECT_EQ(MissionSpan(-.2f, .2f, 1919).start, 0u);
    EXPECT_EQ(MissionSpan(.25f, .5f, 1).length, 1u);
    EXPECT_EQ(MissionSpan(.5f, .2f, 1080).length, 0u);
    EXPECT_EQ(MissionSpan(1.f, 1.1f, 1080).length, 0u);
    EXPECT_EQ(MissionSpan(0.f, 1.f, 0).length, 0u);
}

TEST(Gt7MenuLayout, ProjectionSurvivesMenuTrackAndRewards) {
    using namespace Gt7MenuLayout;
    for (const Extent output : {Extent{1280, 800}, {1920, 1200}, {2560, 1600},
                                {3456, 2160}, {2304, 1442}}) {
        const bool full = FullHeight(1.6f, output, nullptr);
        ASSERT_TRUE(full);
        const float race = Projection(true, false, output);
        for (const bool track : {false, true, false, true, false}) {
            EXPECT_FLOAT_EQ(Projection(track, full, output), race);
        }
        EXPECT_FLOAT_EQ(Projection(false, false, output), 16.f / 9.f);
    }
}

TEST(Gt7MenuLayout, EqualExtentsFollowSessionAndRewards) {
    using namespace Gt7MenuLayout;
    constexpr Extent output{3456, 2160};
    EXPECT_EQ(ActiveLayout({}, output, output, false), Layout::Fitted);
    EXPECT_EQ(ActiveLayout(output, output, output, false), Layout::Menu);
    EXPECT_EQ(ActiveLayout(output, output, output, true), Layout::Track);
    EXPECT_EQ(ActiveLayout(output, output, output, false), Layout::Menu); // Rewards while org_race is open
    EXPECT_EQ(ActiveLayout(Panel(output.width, output.height), output, output, false), Layout::Fitted);
}

TEST(Gt7MenuLayout, ReducedTrackWaitsForAcceptedSceneInBothDirections) {
    using namespace Gt7MenuLayout;
    constexpr Extent output{2560, 1600}, track{1707, 1067};
    EXPECT_EQ(ActiveLayout(output, output, track, false), Layout::Menu);
    EXPECT_EQ(ActiveLayout(output, output, track, true), Layout::Menu);
    EXPECT_EQ(ActiveLayout(track, output, track, true), Layout::Track);
    EXPECT_EQ(ActiveLayout(track, output, track, false), Layout::Track);
    EXPECT_EQ(ActiveLayout(output, output, track, false), Layout::Menu);
}

TEST(Gt7MenuLayout, TitleLogoIsIndependentOfRenderResolution) {
    using Gt7MenuLayout::TitleLogo;
    EXPECT_TRUE(TitleLogo({1368, 503}, 3456));
    EXPECT_TRUE(TitleLogo({1014, 373}, 2560));
    EXPECT_TRUE(TitleLogo({1225, 450}, 1920));
    EXPECT_FALSE(TitleLogo({1920, 1080}, 2560));
    EXPECT_FALSE(TitleLogo({666, 262}, 2560));
    EXPECT_FALSE(TitleLogo({68, 25}, 2560));
    EXPECT_FALSE(TitleLogo({2560, 1600}, 2560));
}

TEST(Gt7MenuLayout, WiderDisplaysKeepTheirHeight) {
    ExpectPanel(3440, 1440, 2560, 1440);
    ExpectPanel(2560, 1080, 1920, 1080);
    ExpectPanel(5120, 1440, 2560, 1440);
    ExpectPanel(3840, 1080, 1920, 1080);
    ExpectPanel(2576, 1080, 1920, 1080);
    EXPECT_TRUE(Shaped(3440, 1440));
}

TEST(Gt7MenuLayout, TallerDisplaysKeepTheirWidth) {
    ExpectPanel(1920, 1200, 1920, 1080); // 16:10
    ExpectPanel(1920, 1440, 1920, 1080); // 4:3
    ExpectPanel(2560, 1600, 2560, 1440);
    ExpectPanel(3456, 2160, 3456, 1944);
    EXPECT_TRUE(Shaped(1920, 1200));
    EXPECT_TRUE(Shaped(1920, 1440));
}

TEST(Gt7MenuLayout, SixteenByNineDisplaysAreTheirOwnPanel) {
    for (const auto [w, h] : {std::pair{1280u, 720u}, {1600u, 900u}, {1920u, 1080u},
                              {2560u, 1440u}, {3200u, 1800u}, {3840u, 2160u}}) {
        ExpectPanel(w, h, w, h);
        EXPECT_FALSE(Shaped(w, h)) << w << "x" << h;
    }
}
