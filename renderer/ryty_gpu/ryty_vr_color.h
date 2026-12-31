// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-1283 (SHADGT_VR_COLOR=1): the headset's color correction. The eyes' last pass and the menus' panel run it
// (host_shaders/vr_color.glsl); the picture on the monitor stays as the game made it.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <locale>
#include <sstream>
#include <string>

namespace Vulkan::RytyVr::Color {

/// As on the launcher's sliders. These are the values that change nothing.
struct Settings {
    float brightness = 100.0f; ///< percent
    float contrast = 100.0f;   ///< percent, around the middle grey
    float gamma = 1.0f;        ///< above 1 lifts the dark parts
    float saturation = 100.0f; ///< percent, 0 is black and white
    float temperature = 0.0f;  ///< -100 cool to 100 warm
    float tint = 0.0f;         ///< -100 green to 100 magenta
    bool operator==(const Settings&) const = default;
};

inline Settings Within(Settings s) {
    const Settings plain;
    const auto keep = [](float& value, float standard, float least, float most) {
        value = std::isfinite(value) ? std::clamp(value, least, most) : standard;
    };
    keep(s.brightness, plain.brightness, 50.0f, 150.0f);
    keep(s.contrast, plain.contrast, 50.0f, 150.0f);
    keep(s.gamma, plain.gamma, 0.5f, 2.0f);
    keep(s.saturation, plain.saturation, 0.0f, 200.0f);
    keep(s.temperature, plain.temperature, -100.0f, 100.0f);
    keep(s.tint, plain.tint, -100.0f, 100.0f);
    return s;
}

/// The launcher's user/vr-color.txt: "1" or "0" (on or off), the six in the order above, "end". False for anything else, such as a
/// file that is being written.
inline bool Parse(const std::string& text, bool& on, Settings& settings) {
    std::istringstream in{text};
    in.imbue(std::locale::classic());
    int switched = 0;
    Settings s;
    std::string end;
    if (!(in >> switched >> s.brightness >> s.contrast >> s.gamma >> s.saturation >> s.temperature >> s.tint >> end) || end != "end") return false;
    on = switched == 1;
    settings = Within(s);
    return true;
}

/// What the shader works with.
struct Factors {
    std::array<float, 3> gain; ///< red, green, blue: brightness, temperature and tint
    float contrast, saturation, power;
};
inline Factors FactorsOf(const Settings& s) {
    // Temperature and tint are gains on light, with the same lightness for grey, and the picture's values are about its 2.2th root.
    const float warm = s.temperature / 100.0f * 0.5f, magenta = s.tint / 100.0f * 0.35f;
    const std::array<float, 3> light{std::exp2(warm), std::exp2(-magenta), std::exp2(-warm)};
    const float grey = 0.2126f * light[0] + 0.7152f * light[1] + 0.0722f * light[2];
    Factors f{.contrast = s.contrast / 100.0f, .saturation = s.saturation / 100.0f, .power = 1.0f / s.gamma};
    for (size_t i = 0; i < 3; ++i) f.gain[i] = s.brightness / 100.0f * std::pow(light[i] / grey, 1.0f / 2.2f);
    return f;
}

/// The shader's four words: two factors in each of the first three, in steps of 1/8192, then 1: on, 2: red and blue have changed places.
using Words = std::array<std::uint32_t, 4>;
inline Words Pack(bool on, const Settings& s, bool swapped) {
    if (!on || s == Settings{}) return {}; // not a bit changes then
    const Factors f = FactorsOf(s);
    const auto two = [](float low, float high) {
        const auto step = [](float v) { return static_cast<std::uint32_t>(std::lround(std::clamp(v, 0.0f, 7.99f) * 8192.0f)); };
        return step(low) | step(high) << 16;
    };
    return {two(f.gain[0], f.gain[1]), two(f.gain[2], f.contrast), two(f.saturation, f.power), swapped ? 3u : 1u};
}

} // namespace Vulkan::RytyVr::Color
