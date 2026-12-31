// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-1283: the headset's color correction: the launcher's file, and what goes to the shader.
#include <gtest/gtest.h>
#include "ryty_gpu/ryty_vr_color.h"

using namespace Vulkan::RytyVr::Color;

namespace {
float Low(std::uint32_t word) { return float(word & 0xffff) / 8192.0f; }
float High(std::uint32_t word) { return float(word >> 16) / 8192.0f; }

/// As host_shaders/vr_color.glsl.
std::array<float, 3> Shown(std::array<float, 3> c, const Words& w) {
    if (!(w[3] & 1)) return c;
    if (w[3] & 2) std::swap(c[0], c[2]);
    const std::array<float, 3> gain{Low(w[0]), High(w[0]), Low(w[1])};
    for (size_t i = 0; i < 3; ++i) c[i] = (c[i] * gain[i] - 0.5f) * High(w[1]) + 0.5f;
    const float grey = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
    for (float& v : c) v = std::pow(std::clamp(grey + (v - grey) * Low(w[2]), 0.0f, 1.0f), High(w[2]));
    if (w[3] & 2) std::swap(c[0], c[2]);
    return c;
}
} // namespace

TEST(VrColor, NothingChangesAtTheStandard) {
    EXPECT_EQ(Pack(true, {}, false), Words{});
    EXPECT_EQ(Pack(false, {.contrast = 130.0f}, false), Words{});
    const Words tiny = Pack(true, {.saturation = 101.0f}, false); // on: every other factor is exactly 1
    EXPECT_EQ(tiny[0], 8192u | 8192u << 16);
    EXPECT_EQ(tiny[1], 8192u | 8192u << 16);
    EXPECT_EQ(High(tiny[2]), 1.0f);
}

TEST(VrColor, EachSettingDoesWhatItSays) {
    const std::array<float, 3> dark{0.3f, 0.3f, 0.3f}, light{0.7f, 0.7f, 0.7f}, red{0.6f, 0.3f, 0.2f};
    EXPECT_GT(Shown(dark, Pack(true, {.brightness = 120.0f}, false))[1], 0.35f);
    const Words contrast = Pack(true, {.contrast = 130.0f}, false);
    EXPECT_LT(Shown(dark, contrast)[1], 0.25f);
    EXPECT_GT(Shown(light, contrast)[1], 0.75f);
    EXPECT_GT(Shown(dark, Pack(true, {.gamma = 1.5f}, false))[1], 0.4f);
    const auto grey = Shown(red, Pack(true, {.saturation = 0.0f}, false));
    EXPECT_NEAR(grey[0], grey[2], 1e-4f);
    const auto warm = Shown(light, Pack(true, {.temperature = 50.0f}, false));
    EXPECT_GT(warm[0], 0.7f);
    EXPECT_LT(warm[2], 0.7f);
    const auto magenta = Shown(light, Pack(true, {.tint = 50.0f}, false));
    EXPECT_GT(magenta[0], magenta[1]);
    EXPECT_NEAR(magenta[0], magenta[2], 1e-3f);
}

TEST(VrColor, RedAndBlueThatChangedPlaces) {
    const Settings s{.brightness = 90.0f, .contrast = 110.0f, .gamma = 1.2f, .saturation = 140.0f, .temperature = 60.0f, .tint = -20.0f};
    const auto straight = Shown({0.6f, 0.3f, 0.2f}, Pack(true, s, false)), turned = Shown({0.2f, 0.3f, 0.6f}, Pack(true, s, true));
    EXPECT_FLOAT_EQ(straight[0], turned[2]);
    EXPECT_FLOAT_EQ(straight[1], turned[1]);
    EXPECT_FLOAT_EQ(straight[2], turned[0]);
}

TEST(VrColor, TheLaunchersFile) {
    bool on = false;
    Settings s;
    EXPECT_TRUE(Parse("1 110 95 1.15 120 -30 5 end\r\n", on, s));
    EXPECT_TRUE(on);
    EXPECT_EQ(s, (Settings{110.0f, 95.0f, 1.15f, 120.0f, -30.0f, 5.0f}));
    EXPECT_TRUE(Parse("0 900 0 0 900 -900 900 end", on, s));
    EXPECT_FALSE(on);
    EXPECT_EQ(s, (Settings{150.0f, 50.0f, 0.5f, 200.0f, -100.0f, 100.0f}));
    const Settings kept = s;
    for (const char* bad : {"", "1", "1 110 95 1.15 120 -30 5", "1 110 95 1.15 120 -30 5 en", "1 x 95 1.15 120 -30 5 end"}) EXPECT_FALSE(Parse(bad, on, s)) << bad;
    EXPECT_EQ(s, kept);
    EXPECT_EQ(Within({.brightness = NAN}), Settings{});
}
