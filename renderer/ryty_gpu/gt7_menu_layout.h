// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// GT7's scene and the 16:9 interface inside it (Gt7NativeMenu).

#include <algorithm>
#include <cstdint>

namespace Gt7MenuLayout {

struct Extent {
    std::uint32_t width = 0, height = 0;
};

// FIX-GT7-993: only the whole scene, including a half-pixel centre for odd sizes.
constexpr bool SceneViewport(Extent scene, float sx, float sy, float ox, float oy) {
    return scene.width && scene.height && sx == scene.width * .5f && sy == scene.height * -.5f &&
           ox == sx && oy == -sy;
}

// FIX-GT7-278: the requested aspect remains exact when the scene width is aligned.
constexpr bool Is16By10(float aspect) {
    return aspect > 1.5999f && aspect < 1.6001f;
}

// FEAT-GT7-670: keep the projection and the UI panel independent. An aligned
// scene width can differ slightly from the requested display aspect.
constexpr bool NativeTallMenus(const char* setting) {
    return !setting || *setting != '0';
}

constexpr bool FullHeight(float aspect, Extent output, const char* setting) {
    return Is16By10(aspect) && NativeTallMenus(setting) && output.height != 0 &&
           float(output.width) / output.height > 1.59f &&
           float(output.width) / output.height < 1.61f;
}

// FIX-GT7-672: these are resources on the guest's UI canvas, not screen
// dimensions. Glass can cover the whole page or stop below the system bar.
inline constexpr Extent Canvas{1920, 1080};
inline constexpr std::uint32_t BarRows = 80;

// FIX-GT7-673: allow two filter texels on either side and up to seven
// extra texels when aligning the tile origin. Clip after aligning so the
// last column is still covered when the display width is not a multiple of 8.
constexpr std::uint32_t CursorSpan(std::uint32_t pixels, std::uint32_t sprite,
                                   std::uint32_t canvas) {
    const auto scaled = (std::uint64_t{pixels} * sprite + canvas - 1) / canvas;
    return (static_cast<std::uint32_t>(scaled) + 19u) & ~7u;
}

constexpr int CursorOrigin(int pixel, int limit) {
    return std::clamp((pixel - 2) & ~7, 0, limit);
}

// FIX-GT7-675: match HudSpan on the output, then map it to the active
// surface. Reject a stale registration or short alias before rounding rows.
constexpr float GrainBand(Extent scene, Extent output) {
    if (scene.height < 64 || !FullHeight(1.6f, scene, nullptr) || !output.height) return 0.f;
    const float band = float(output.width) * 9.f / 16.f / float(output.height);
    return band >= 0.89f && band <= 0.91f ? band * scene.height : 0.f;
}

constexpr bool FullPage(std::uint64_t width, std::uint64_t height) {
    return width == Canvas.width && height == Canvas.height;
}

// FIX-GT7-674: the instructor uses the bottom four ninths of the UI canvas.
inline constexpr std::uint32_t InstructorRows = Canvas.height * 4 / 9;
constexpr bool InstructorPanel(std::uint64_t width, std::uint64_t height) {
    return width == Canvas.width && height == InstructorRows;
}

constexpr bool MenuGlass(std::uint64_t width, std::uint64_t height) {
    return FullPage(width, height) || (width == Canvas.width && height == Canvas.height - BarRows);
}

constexpr bool CircuitArtwork(std::uint64_t width, std::uint64_t height) {
    return width == 2 * Canvas.width && height == 2 * Canvas.height;
}

// FIX-GT7-671: both ends of the World Circuits blur use half the UI
// canvas, independent of the active display or its backing allocation.
constexpr bool Backdrop(std::uint64_t width, std::uint64_t height) {
    return width == Canvas.width / 2 && height == Canvas.height / 2;
}

// FIX-GT7-984: GT7 ships two artwork resolutions. The rounded event
// photograph is half the size of the corresponding mission poster.
constexpr bool MissionArtwork(std::uint32_t indices, std::uint64_t width, std::uint64_t height) {
    if (indices == 4) return FullPage(width, height) || CircuitArtwork(width, height);
    return indices == 30 && (Backdrop(width, height) || FullPage(width, height));
}

// FIX-GT7-984: the locked tile samples half a 432-unit cover plus its border.
// This is the guest blur viewport, independent of the shared scratch allocation.
constexpr bool MissionCard(std::uint64_t width, std::uint64_t height) {
    constexpr auto side = Canvas.height / 5 + 1;
    return width == side && height == side;
}

// PERF-GT7-988: preserve the complete bilinear footprint at both edges.
// A clipped card can extend past the last row. Only clamp-to-edge is eligible.
struct CaptureSpan {
    std::uint32_t start;
    std::uint32_t length;
};

constexpr CaptureSpan MissionSpan(float low, float high, std::uint32_t size) {
    if (!(low < high && low < 1.f && high > 0.f && low >= -1.f && high <= 2.f) ||
        !size || size > 65536) {
        return {};
    }
    const auto first = static_cast<std::uint32_t>(std::max(0.f, low) * size);
    const auto last = static_cast<std::uint32_t>(std::min(1.f, high) * size);
    const auto start = first > 2 ? first - 2 : 0;
    return {start, std::min(size, last + 3) - start};
}

// A reduced race target can lag the game signal by a frame. At native
// resolution the two sizes coincide and only the session tells them apart.
enum class Layout { Fitted, Track, Menu };

constexpr Layout ActiveLayout(Extent scene, Extent output, Extent track, bool track_requested) {
    if (!scene.width || !scene.height) return Layout::Fitted;
    const bool native = scene.width == output.width && scene.height == output.height;
    const bool reduced = track.width != output.width || track.height != output.height;
    if (native && (reduced || !track_requested)) return Layout::Menu;
    if (scene.width == track.width && scene.height == track.height) return Layout::Track;
    return Layout::Fitted;
}

// FEAT-GT7-670: the title logo is resampled with the interface (68:25,
// rounded to texels). Never match a thumbnail or a small piece of text.
constexpr bool TitleLogo(Extent texture, std::uint32_t screen_width) {
    const auto w = texture.width, h = texture.height;
    return screen_width && w >= screen_width / 3 && w <= screen_width &&
           25ull * w + 40 >= 68ull * h && 25ull * w <= 68ull * h + 40;
}

constexpr float Projection(bool track, bool full_height, Extent output) {
    return track || full_height ? float(output.width) / output.height : 16.f / 9.f;
}

/// The largest 16:9 extent inside the display: the display's height on one wider than 16:9
/// (2560x1440 in 3440x1440), its width on a taller one (1920x1080 in 1920x1200).
constexpr Extent Panel(std::uint32_t display_width, std::uint32_t display_height) {
    return {std::min(display_width, (display_height * 16 + 4) / 9),
            std::min(display_height, (display_width * 9 + 8) / 16)};
}

/// Whether the display and its 16:9 interface panel differ in size.
constexpr bool Shaped(std::uint32_t display_width, std::uint32_t display_height) {
    const Extent panel = Panel(display_width, display_height);
    return panel.width < display_width || panel.height < display_height;
}

} // namespace Gt7MenuLayout
