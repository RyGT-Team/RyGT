// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450
#extension GL_GOOGLE_include_directive : require

layout (location = 0) in vec2 frag_uv;
vec2 uv; // FEAT-SGT-201: where in the picture (frag_uv inside the band of a fitted menu)
layout (location = 0) out vec4 color;

layout (binding = 0) uniform sampler2D texSampler;
layout (binding = 1) uniform sampler2D uiSampler; // ryGT HDR-UI: the UI layer
// GT7-UW: the HUD drawn over black and over white, laid over the picture at 16:9.
layout (binding = 2) uniform sampler2D hudBlack;
layout (binding = 3) uniform sampler2D hudWhite;
// GT7-UW: HUD pieces placed elsewhere: src (x, y, w, h of the 16:9 HUD), dst (of the output).
struct HudWidget {
    vec4 src;
    vec4 dst;
};
layout (std140, binding = 4) uniform HudLayout {
    uvec4 count;
    HudWidget widgets[16];
#ifdef GT7_HDR_MAPS // FIX-GT7-302
    uvec4 map_rects[6]; // FIX-GT7-854: Shader::Gt7Map::MaxMaps
#endif
} layout_;
// FEAT-SGT-235: a fitted menu's top bar (menu_edges.comp): x = 1 while it is moved to the
// screen's top, yzw = the colour for the rows the move opens.
layout (std430, binding = 5) readonly buffer MenuEdges {
    vec4 menu_bar;
};
// FEAT-SGT-235: the race HUD's menu bar (hud_bar.comp): x = 1 while it is moved to the
// screen's top.
layout (std430, binding = 6) readonly buffer HudBar {
    vec4 hud_bar;
    vec4 hud_bar_state;
    vec4 hud_layout_info; // FIX-GT7-672
};

#ifdef GT7_HDR_MAPS // FIX-GT7-302
layout (binding = 7) uniform sampler2D map_planes[12];
#endif
layout (push_constant) uniform settings {
    // Must match PostProcessingConstants (PostProcessingPass::Settings first) in pp_pass.cpp.
    // Flags are uint (u32 on the C++ side).
    float gamma;
    uint hdr;
    uint srgb_input;
    float hdr_peak_nits;
    float hdr_gain;
    uint sdr_input;
    float sdr_white_nits;
    uint hdr_input_709;
    uint ui_layer;
    float ui_white_nits;
    float hdr_saturation;
    // GT7-UW: the HUD laid over the picture between hud_x0 and hud_x1 of the width.
    uint hud;
    float hud_x0;
    float hud_x1;
    // FIX-SGT-200: and between hud_y0 and hud_y1 of the height (a screen taller than 16:9).
    float hud_y0;
    float hud_y1;
    float dlss_sharpening;
    // ryGT WIDE-042: the ambient sides (outside side_x0..side_x1 of the width) dimmed by side_dim.
    float side_x0;
    float side_x1;
    float side_dim;
    // FEAT-SGT-201: a menu fitted at 16:9 on a taller screen, between content_y0 and content_y1.
    float content_y0;
    float content_y1;
#ifdef GT7_HDR_MAPS
    float map_white_nits;
#endif
} pp;

#define A_GPU 1
#define A_GLSL 1
#include "fsr/ffx_a.h"
#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) {
    return texelFetch(texSampler, clamp(p, ivec2(0), textureSize(texSampler, 0) - 1), 0);
}
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) { }
#include "fsr/ffx_fsr1.h"

// ryGT: SMPTE ST 2084 (PQ) and the BT.2390 roll-off of highlights above the display's peak.
const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
float pq_to_nits(float e) {
    float p = pow(max(e, 0.0), 1.0 / m2);
    return 10000.0 * pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
}
float nits_to_pq(float n) {
    float y = pow(clamp(n, 0.0, 10000.0) / 10000.0, m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}
float eetf(float e, float max_lum) {
    max_lum = min(max_lum, 0.95); // keeps the knee below 1 (a peak of 10000 divided by zero)
    e = clamp(e, 0.0, 1.0);
    float ks = 1.5 * max_lum - 0.5;
    if (e <= ks) {
        return e;
    }
    float t = (e - ks) / (1.0 - ks);
    float t2 = t * t, t3 = t2 * t;
    return (2.0 * t3 - 3.0 * t2 + 1.0) * ks + (t3 - 2.0 * t2 + t) * (1.0 - ks) +
           (-2.0 * t3 + 3.0 * t2) * max_lum;
}
const mat3 bt709_to_bt2020 = mat3(0.6274, 0.0691, 0.0164,
                                  0.3293, 0.9195, 0.0880,
                                  0.0433, 0.0114, 0.8956);
vec3 hdr_adjust(vec3 pq) {
    // FIX-GT7-255: nothing to adjust (the default): the game's codes as they are. Through nits and
    // back, the dark channels of saturated colours moved by up to 2 of 1023 codes.
    if (pp.hdr_peak_nits <= 0.0 && pp.hdr_gain == 1.0 && pp.hdr_saturation == 1.0 &&
        pp.hdr_input_709 == 0u) {
        return pq;
    }
    vec3 nits = vec3(pq_to_nits(pq.r), pq_to_nits(pq.g), pq_to_nits(pq.b)) * pp.hdr_gain;
    // Saturation around the BT.2020 luminance.
    float lum = dot(nits, vec3(0.2627, 0.6780, 0.0593));
    nits = max(vec3(lum) + (nits - vec3(lum)) * pp.hdr_saturation, vec3(0.0));
    if (pp.hdr_input_709 != 0u) {
        nits = max(bt709_to_bt2020 * nits, vec3(0.0));
    }
    if (pp.hdr_peak_nits <= 0.0) {
        return vec3(nits_to_pq(nits.r), nits_to_pq(nits.g), nits_to_pq(nits.b));
    }
    // On the brightest channel, so the hue is kept.
    float peak = max(max(nits.r, nits.g), nits.b);
    if (peak <= 0.0) {
        return vec3(0.0);
    }
    float e = nits_to_pq(peak);
    float mapped = pq_to_nits(eetf(e, nits_to_pq(pp.hdr_peak_nits)));
    nits *= mapped / peak;
    return vec3(nits_to_pq(nits.r), nits_to_pq(nits.g), nits_to_pq(nits.b));
}

const float cutoff = 0.0031308, a = 1.055, b = 0.055, d = 12.92;
vec3 gamma(vec3 rgb) {
    return mix(
        a * pow(rgb, vec3(1.0 / (2.4 + 1.0 - pp.gamma))) - b,
        d * rgb / pp.gamma,
        lessThan(rgb, vec3(cutoff))
    );
}

// Exact inverse of gamma() at unit gamma, for buffers that are sRGB encoded but must be sampled
// through a UNORM view because Vulkan has no sRGB variant of the 10-bit format.
vec3 degamma(vec3 rgb) {
    return mix(
        pow(max(rgb + b, 0.0) / a, vec3(2.4)),
        rgb / d,
        lessThan(rgb, vec3(d * cutoff))
    );
}

#ifdef GT7_HDR_MAPS // FIX-GT7-302
// FIX-GT7-673: the second pair contains the isolated pointer over black and
// white above a copy of the unmodified pixels behind it. Only the menu seam
// needs that copy. The normal HUD already has the correct order everywhere else.
vec3 menu_sample(sampler2D hud, sampler2D tile, vec2 p, bool cursor) {
    if (cursor) {
        const vec2 size = vec2(textureSize(tile, 0));
        const vec2 extent = vec2(textureSize(hud, 0));
        const vec2 local = clamp(p * extent, vec2(0.5), extent - 0.5) - vec2(layout_.map_rects[1].xy);
        const vec2 span = vec2(size.x, size.y * 0.5);
        if (all(greaterThanEqual(local, vec2(0.5))) && all(lessThanEqual(local, span - 0.5))) {
            return textureLod(tile, (local + vec2(0.0, span.y)) / size, 0.0).rgb;
        }
    }
    return textureLod(hud, p, 0.0).rgb;
}
#define MENU_BLACK(p) menu_sample(hudBlack, map_planes[2], p, use_cursor)
#define MENU_WHITE(p) menu_sample(hudWhite, map_planes[3], p, use_cursor)

// The guest's mode-12 compositor blends in encoded sRGB at its interface white.
vec3 compose_map(vec3 scene, vec2 coord, uint index, sampler2D color_plane,
                 sampler2D coverage_plane) {
    const vec4 rect = vec4(layout_.map_rects[index]);
    const vec2 position = coord * vec2(textureSize(hudBlack, 0)) - rect.xy;
    if (any(lessThan(position, vec2(0.0))) || any(greaterThanEqual(position, rect.zw))) {
        return scene;
    }
    const vec2 tex_coord = position / rect.zw;
    const vec3 foreground = texture(color_plane, tex_coord).rgb;
    const float coverage = texture(coverage_plane, tex_coord).r;
    if (coverage == 0.0 && all(equal(foreground, vec3(0.0)))) {
        return scene;
    }
    const mat3 scene_to_srgb = mat3(66.419868, -4.9818835, -0.72614729,
                                  -23.506264, 45.315804, -4.0238914,
                                   -2.9135957, -0.33391985, 44.750038);
    const mat3 srgb_to_scene = mat3(0.62740171, 0.069095492, 0.016393706,
                                   0.32929197, 0.91954446, 0.088028125,
                                   0.043306127, 0.011360223, 0.89557832);
    const vec3 normalized_nits = vec3(pq_to_nits(scene.r), pq_to_nits(scene.g),
                                      pq_to_nits(scene.b)) / 10000.0;
    const vec3 linear_srgb = max(scene_to_srgb * normalized_nits * (250.0 / pp.map_white_nits), 0.0);
    const vec3 encoded_srgb = mix(1.055 * pow(linear_srgb, vec3(1.0 / 2.4)) - 0.055,
                                  12.92 * linear_srgb, lessThan(linear_srgb, vec3(cutoff)));
    const vec3 mapped = foreground + (1.0 - coverage) * encoded_srgb;
    const vec3 nits = max(srgb_to_scene * degamma(mapped), 0.0) * pp.map_white_nits;
    return vec3(nits_to_pq(nits.r), nits_to_pq(nits.g), nits_to_pq(nits.b));
}
#endif
bool inside(vec2 p, vec4 rect) {
    return p.x >= rect.x && p.y >= rect.y && p.x < rect.x + rect.z && p.y < rect.y + rect.w;
}

// FIX-GT7-307: only the rounded end of Continue overlaps the standings.
// A rectangular cut also takes the corner of the numeric gap above it.
bool continue_edge(vec2 p) {
    vec2 d = p * vec2(1920.0, 1080.0) - vec2(386.0, 540.0);
    const float radius = 33.5; // Include the filtered fringe of the 32-unit cap.
    return p.x < 370.0 / 1920.0 && dot(d, d) <= radius * radius;
}

// FIX-GT7-852: keep Settings with the pause buttons where the list crosses
// the dashboard. Exclude its moved copy and retain the original pixels.
bool pause_control(vec2 p, float list_end) {
    // FIX-GT7-857: the list shadow extends beyond both edges of the panel.
    return continue_edge(p) || (p.x >= 932.0 / 1920.0 && p.x < 1272.0 / 1920.0 &&
                                p.y >= 0.55 && p.y < list_end);
}

// FIX-GT7-859: below the bar shadow the title gradient has no colour
// against black. The white pointer is the only ink crossing this seam.
bool pointer_at_seam(vec2 p) {
    return all(greaterThan(textureLod(hudBlack, p, 0.0).rgb, vec3(0.05)));
}

void main() {
    uv = frag_uv;
    bool bar = false;
    vec4 bar_color = vec4(0.0, 0.0, 0.0, 1.0);
    if (pp.content_y1 - pp.content_y0 < 0.9999) {
        // FEAT-SGT-235: a menu fitted at 16:9 on a taller screen. With GT7's menu bar at its top
        // (menu_edges.comp), the bar goes to the screen's top edge and the rest of the picture to
        // the bottom edge, so both keep their place from the edges as at 16:9 (the world map's
        // Dashboard and News, a page's bottom panel or button bar). The rows between, and the
        // bar's 12-row shadow, take one colour: the row just past them, averaged over the width.
        // Without the bar the picture stays in the middle between black bars.
        const float height = pp.content_y1 - pp.content_y0;
        const float gap = pp.content_y0 / height; // in the picture's units
        const float from_top = frag_uv.y / height;
        if (menu_bar.x != 0.0) {
            const float cut = 80.0 / 1080.0;
            const float extra = 2.0 * gap;
            uv = vec2(frag_uv.x, clamp(from_top - extra, 0.0, 1.0));
            if (from_top < cut) {
                uv.y = from_top;
            } else if (from_top < cut + extra + 12.0 / 1080.0) {
                bar = true;
                bar_color = vec4(menu_bar.yzw, 1.0);
            }
        } else {
            const float y = from_top - gap;
            bar = y < 0.0 || y > 1.0;
            uv = vec2(frag_uv.x, clamp(y, 0.0, 1.0));
        }
    }
    vec4 color_linear = bar ? bar_color : texture(texSampler, uv);
    if (!bar && pp.dlss_sharpening > 0.0) {
        ivec2 pixel = clamp(ivec2(uv * textureSize(texSampler, 0)), ivec2(0),
                            textureSize(texSampler, 0) - 1);
        vec3 sharpened;
        FsrRcasF(sharpened.r, sharpened.g, sharpened.b, uvec2(pixel),
                 uvec4(floatBitsToUint(pp.dlss_sharpening), 0u, 0u, 0u));
        color_linear.rgb = sharpened;
    }
    if (pp.side_dim < 1.0 && (uv.x < pp.side_x0 || uv.x > pp.side_x1)) {
        color_linear.rgb *= pp.side_dim;
    }
    if (pp.hud != 0u && !bar) {
        // Where on the 16:9 HUD this pixel shows: a placed piece's, else the centred HUD's
        // (but not what a piece shows elsewhere).
        // FIX-GT7-277: keep the pit controls centered and extend the mattes.
        // FIX-GT7-293: keep a result together from the first dimmed frame.
        // The selected Retry/Exit button distinguishes it from tyre selection.
        // FEAT-GT7-670: hold the trophy row at the same anchor throughout the
        // dialogue and button phases, even if the race widgets disappear first.
        // FIX-GT7-672: before the mattes close, the clock displaces the race
        // widgets. Only accept that early signal while they are still active.
        const bool race_widgets = (pp.hud & 2u) != 0u;
        const bool result_hud = (pp.hud & 4u) == 0u &&
            ((race_widgets && (hud_bar_state.z != 0.0 || hud_layout_info.w != 0.0)) ||
             ((pp.hud & 8u) != 0u && hud_bar_state.z < 2.0 &&
              (hud_layout_info.w > 0.0 || (hud_bar_state.z == 1.0 && hud_bar.y != 0.0))));
        // FIX-GT7-858: missions can show Try Again without race widgets.
        const bool replay_inset = (pp.hud & (2u | 8u)) != 0u && (pp.hud & 4u) == 0u &&
                                  hud_bar_state.z >= 2.0;
        // FIX-GT7-852: a nested window replaces the HUD with a 16:9 picture.
        // Its top centre can contain scenery, not the plain pause dimmer.
        const bool pause_panel = (pp.hud & 4u) != 0u && hud_bar_state.w == -1.0;
        const bool letterboxed = (race_widgets && (hud_bar.y != 0.0 || pause_panel)) || result_hud;
        const bool matte_extension = letterboxed && !result_hud &&
                                     (uv.y < pp.hud_y0 || uv.y > pp.hud_y1);
        const bool letterbox_content = letterboxed && !matte_extension;
        if (matte_extension) {
            color_linear.rgb = vec3(0.0);
        }
        bool shown = letterbox_content;
        vec2 hud_uv = letterbox_content
                          ? vec2(uv.x, (uv.y - pp.hud_y0) / (pp.hud_y1 - pp.hud_y0))
                          : vec2(0.0);
        // FEAT-GT7-670: carry POSITION/LAP and the standings into the pits
        // at their race anchor. Leave the tyre panel and track map together.
        const float band_height = pp.hud_y1 - pp.hud_y0;
        if (letterboxed && !result_hud && !pause_panel && uv.x < 420.0 / 1920.0) {
            const float end = (uv.x < 370.0 / 1920.0 ? 690.0 : 135.0) / 1080.0;
            if (uv.y < pp.hud_y0 + end * band_height) {
                hud_uv = vec2(uv.x, uv.y / band_height);
                shown = hud_uv.y < end;
                if (!shown && uv.x >= 370.0 / 1920.0) {
                    color_linear.rgb = vec3(0.0);
                }
            }
        }
        if (result_hud) {
            // Keep the medal and clock centred. Extend only the blank space
            // between them and the two rows anchored at the screen edges.
            const float band = pp.hud_y1 - pp.hud_y0;
            if (hud_bar_state.z < 0.0) {
                // FIX-GT7-863: keep the trophies at the top, the place or
                // time centred, and the instructor with the bottom row.
                // Join the anchors continuously as the medal spins behind them.
                const float shift = pp.hud_y0 / band;
                const float top = uv.y / band;
                hud_uv.y = top - shift * clamp((top - 0.20) / (0.20 + shift), 0.0, 1.0);
                hud_uv.y -= shift * clamp((hud_uv.y - 0.60) / (0.05 + shift), 0.0, 1.0);
            } else if (hud_uv.y < 0.25) {
                hud_uv.y = min(uv.y / band, 0.25);
            } else if (hud_uv.y > 0.60) {
                // FIX-GT7-674: anchor the instructor and Retry/Exit together.
                // Only the gap between NEW RECORD and the portrait grows.
                const float shift = pp.hud_y0 / band;
                hud_uv.y -= shift * clamp((hud_uv.y - 0.60) / (0.05 + shift), 0.0, 1.0);
            }
        }
        // FEAT-SGT-201: a full-screen overlay (the pause menu's dimming) is part of the HUD too, so
        // moved pieces would take their share of it along. When two spots a race HUD leaves empty
        // (top centre, bottom right between the dashboard and the course map) are both covered,
        // the HUD shows as the plain centred band.
        const float cover_top =
            dot(texture(hudWhite, vec2(0.5, 0.03)).rgb - texture(hudBlack, vec2(0.5, 0.03)).rgb,
                vec3(1.0 / 3.0));
        const float cover_bottom =
            dot(texture(hudWhite, vec2(0.75, 0.95)).rgb - texture(hudBlack, vec2(0.75, 0.95)).rgb,
                vec3(1.0 / 3.0));
        // FIX-SGT-236: with the pieces chosen from the race's state (count.y), only while none
        // is shown apart: in a race the rear-view mirror, a competitor's label or the large gauges
        // cover these spots too, and the pieces must stay at the edges. Outside the race (the
        // pre-race page, the pause menu) the two spots decide as before.
        const bool overlay = !letterboxed && (layout_.count.y == 0u || layout_.count.x == 0u) &&
                             cover_top < 0.9 && cover_bottom < 0.9;
        const bool paused_hud = (pp.hud & 4u) != 0u && !letterboxed;
        const bool pause_footer = paused_hud && hud_bar_state.w == -2.0;
        const float footer_start = 860.0 / 1080.0; // In the gap above the adjustment strip.
        // FIX-GT7-281: A-9's title shadow spans the lap timer and track map. Move
        // the upper strip as one, ending above the countdown circle (row 420).
        // FIX-GT7-289: early pause can leave the title visible. Its shadow must
        // cover 30% of what the pause dimmer transmits, sampled at top centre.
        // FIX-GT7-284: a uniform Retry fade alone must not move the upper strip
        // across the Position widget. Test only the title's additional coverage.
        const float dimmer = paused_hud ? 1.0 - cover_top : hud_bar.w;
        const float title_threshold = mix(0.30, 1.0, clamp(dimmer, 0.0, 1.0));
        const bool challenge = race_widgets && !letterboxed &&
                               hud_bar.z > title_threshold;
        const float title_end = (400.0 / 1080.0) * band_height;
        // FIX-GT7-288: below the title, let the standings widget continue through
        // the vacated band so a multi-car list is not cut at row 400.
        const bool title_area = challenge && (uv.y < title_end ||
            (uv.x >= 370.0 / 1920.0 && uv.y < title_end + pp.hud_y0));
        if (title_area && uv.y < title_end) {
            hud_uv = vec2(uv.x, uv.y / band_height);
            shown = true;
        }
        // FIX-GT7-856: the Music Rally player and speedometer span several
        // standard widgets. Leave the pause controls in the middle.
        const bool music_race = (pp.hud & 2u) != 0u && !letterboxed && hud_bar.z == -1.0;
        const bool grid = (pp.hud & 8u) != 0u;
        // FIX-GT7-678: the music title changes how many black columns the fade
        // covers. Rewards has no menu bar or dialog, regardless of the title width.
        const bool rewards = (pp.hud & 1024u) != 0u;
        const bool tall_menu = grid && (pp.hud & 512u) != 0u; // FEAT-GT7-670
        const bool music_grid = grid && !letterboxed && hud_bar.z == -2.0;
        const uint count = (overlay || letterboxed || title_area || music_race) ?
                           0u : min(layout_.count.x, 16u);
        // FEAT-SGT-235: a HUD that starts with GT7's menu bar on a taller screen (the pre-race
        // page; hud_bar.comp): the bar goes to the screen's top edge and the rest of the HUD to
        // the bottom edge, as both touch the edges at 16:9. The rows between take the HUD's row
        // just under the bar (the top of what hangs from it, such as the pre-race page's
        // "World Circuits / Single Race" band), so that stays joined to the bar.
        // FIX-GT7-291: the demonstration hides the bottom controls while the top
        // bar remains opaque. Keep its anchor independent of the bottom probe.
        // FIX-GT7-864: a closing replay dimmer also covers the menu bar
        // probes. Keep its stamp, buttons and pointer on the same canvas.
        const bool standalone_bar = !rewards && !letterboxed && !replay_inset && grid && cover_top < 0.10;
        // FIX-GT7-853: after a scene-only gap in Circuit Experience, the music
        // half is already at the top. Move the whole opaque pre-race bar on
        // its first frame, keeping the filtered result when it disappears.
        const bool entering_bar = standalone_bar && hud_bar_state.x != 0.0 && hud_bar.y == 0.0;
        // FIX-GT7-672: opaque pages without the system bar must stay intact.
        // Its old eight-frame coverage latch alone would cut through the helmet
        // on Profile and through the car preview in Car Settings.
        // FIX-GT7-676: the logger and standings are opaque like the exit
        // dialog, but the outer fifths contain controls and graph scales.
        const bool full_dialog = standalone_bar && !tall_menu && hud_bar.z > 0.99 &&
                                 cover_bottom < 0.01 && hud_bar_state.w == -1.0;
        const bool tall_page = (!rewards && tall_menu && !letterboxed && !replay_inset &&
                                hud_bar_state.x != 0.0 && hud_layout_info.x <= 0.0) ||
                               (full_dialog && hud_layout_info.x < 0.0);
        // FIX-GT7-292: the replay footer darkens the bottom, unlike a uniform
        // fade. Anchor its gradient and controls together, below the central UI.
        const bool replay = !letterboxed && (pp.hud & 16u) != 0u && !replay_inset;
        const bool replay_footer = replay && cover_bottom + 0.02 < cover_top;
        // FIX-GT7-677: the bar latch can outlive the B-2 result. Once the
        // replay footer appears without a header, keep the trophies centred.
        const bool stale_bar = replay_footer && !tall_menu && !standalone_bar && hud_bar_state.x == 0.0;
        const bool menu_bar_hud = !rewards && !letterboxed && !replay_inset && !tall_page &&
                                  !music_grid && !stale_bar && (overlay || standalone_bar) && pp.hud_y0 > 0.0 &&
                                  (hud_bar.x != 0.0 || entering_bar);
#ifdef GT7_HDR_MAPS
        const bool use_cursor = tall_menu && menu_bar_hud && layout_.count.w != 0u;
#else
#define MENU_BLACK(p) texture(hudBlack, p).rgb
#define MENU_WHITE(p) texture(hudWhite, p).rgb
#endif
        // FIX-GT7-306: the camera target card crosses the footer cut and stays
        // visible when the playback controls fade out. Keep its anchor stable.
        const bool target_card = replay && uv.x < 400.0 / 1920.0 &&
                                 uv.y >= 0.50 && uv.y < 0.75;
        // FIX-SGT-244: a placed piece shows where it was placed. FEAT-SGT-235 (b5435f3f9) dropped
        // this loop: the pieces were still cut out of the centred HUD below and shown nowhere, so
        // a race at 1920x1200 had lost its position, lap time, maps and dashboard.
        for (uint i = 0u; i < count; ++i) {
            const HudWidget w = layout_.widgets[i];
            if (inside(uv, w.dst)) {
                hud_uv = w.src.xy + (uv - w.dst.xy) / w.dst.zw * w.src.zw;
                // FIX-GT7-852: a moved dashboard must not take part of the footer.
                if (pause_footer && hud_uv.y >= footer_start) {
                    continue;
                }
                // FIX-GT7-290: suppress the lifted copy of Continue.
                if (paused_hud && pause_control(hud_uv, hud_bar_state.w)) {
                    break;
                }
                shown = true;
                break;
            }
        }
        // FIX-GT7-307: the moved standings also cover the original button.
        // Give its centred pixels priority over the destination widget.
        const vec2 centered = vec2((uv.x - pp.hud_x0) / (pp.hud_x1 - pp.hud_x0),
                                   (uv.y - pp.hud_y0) / band_height);
        // FIX-GT7-678: the black song intro precedes the Rewards stage. Once the
        // stage opens, keep its fade continuous across the full width of the header.
        const bool music_area = !letterboxed && grid && (rewards || uv.x >= 0.5) &&
                                centered.y < 80.0 / 1080.0;
        const bool song_fade = music_area && hud_bar.y != 0.0 && hud_bar.w > 0.99;
        bool bar_fill = false;
        if ((pp.hud & 128u) != 0u) {
            // FIX-GT7-855: the full-height scene already contains the blur.
            // Help text slides through the last row. Sample the plain margin
            // outside the canvas so its letters cannot fill the lower band.
            const float edge = 0.5 / float(textureSize(hudBlack, 0).y);
            const bool outside = centered.y < 0.0 || centered.y >= 1.0;
            hud_uv = vec2(outside ? 0.03 : centered.x, clamp(centered.y, edge, 1.0 - edge));
            shown = true;
        } else if (music_race || music_grid) {
            // Extend only empty rows. On the grid the title gradient and
            // circuit map move together, above the car and button strip.
            const float t = uv.y / band_height;
            const float gap = pp.hud_y0 / band_height;
            const float y = music_grid ? t - clamp(t - 750.0 / 1080.0, 0.0, 2.0 * gap) :
                t - clamp(t - 400.0 / 1080.0, 0.0, gap) -
                    clamp(t - footer_start - gap, 0.0, gap);
            hud_uv = vec2(uv.x, y);
            shown = true;
        } else if (pause_footer && uv.y >= 1.0 - (1.0 - footer_start) * band_height) {
            hud_uv = vec2(uv.x, 1.0 - (1.0 - uv.y) / band_height);
            shown = true;
        } else if (paused_hud && pause_control(centered, hud_bar_state.w)) {
            hud_uv = centered;
            shown = true;
        } else if (full_dialog && !tall_page && !song_fade) {
            // FIX-GT7-859: the championship exit dialog includes the entire
            // blurred scene. Keep the dialog centred and extend the backdrop
            // continuously to both edges instead of repeating a scenery row.
            const float margin = 0.20;
            const float edge = margin * band_height + pp.hud_y0;
            hud_uv = vec2(uv.x, uv.y < edge ? uv.y * margin / edge :
                          uv.y > 1.0 - edge ? 1.0 - (1.0 - uv.y) * margin / edge : centered.y);
            shown = true;
        // FIX-GT7-962: the loading page outlives the menu layout. Let the
        // song use its top anchor through the black fade on both sides of the flip.
        } else if (tall_page && !(tall_menu && song_fade && hud_layout_info.x == 0.0)) {
            shown = centered.y >= 0.0 && centered.y <= 1.0;
            hud_uv = centered;
            if (!shown) {
                color_linear.rgb = vec3(centered.y < 0.0 ? hud_layout_info.y : hud_layout_info.z);
            }
        } else if (menu_bar_hud && uv.x >= pp.hud_x0 && uv.x <= pp.hud_x1) {
            const float band = pp.hud_y1 - pp.hud_y0;
            // FIX-GT7-671: keep the shadow with the bar. The first lights in
            // License Center already start inside the last rows of the shadow.
            const bool glass = tall_menu && (pp.hud & 32u) != 0u;
            const float cut = (tall_menu && !glass ? 89.0 : grid && !glass ? 88.5 : 80.0) / 1080.0 * band;
            const float extra = 1.0 - band;
            const float x = (uv.x - pp.hud_x0) / (pp.hud_x1 - pp.hud_x0);
            float split = cut;
            vec2 fill = vec2(x, (tall_menu ? 89.5 : grid ? 88.5 : 81.5) / 1080.0);
            // FIX-GT7-859: on the race grid the white pointer is the only
            // ink crossing the title gradient. Menus capture it separately.
            if (grid && !tall_menu &&
                uv.y >= cut && uv.y < cut + extra + band * (40.0 / 1080.0)) {
                // Keep the tail with the tip, including the wider right edge.
                // Shift the cut down only in the columns occupied by the arrow.
                const bool ink = pointer_at_seam(fill);
                if (ink || pointer_at_seam(fill - vec2(10.0 / 1920.0, 0.0)) ||
                           pointer_at_seam(fill - vec2(20.0 / 1920.0, 0.0))) {
                    split += band * (40.0 / 1080.0);
                    if (ink) {
                        fill.x += (x < 0.5 ? 1.0 : -1.0) * (36.0 / 1920.0);
                    }
                }
            }
            // FIX-GT7-672: a blurred header carries a few rows of the old
            // background across its edge. Keep the scene through that shadow.
            const float join = split + extra + (glass ? 14.0 / 1080.0 * band : 0.0);
            if (uv.y < split) {
                bar_fill = tall_menu && uv.y >= 85.0 / 1080.0 * band;
                hud_uv = vec2(x, uv.y / band);
                shown = true;
            } else if (uv.y < join) {
                if (glass) {
                    // FIX-GT7-672: below GT Auto's header, continue the glass
                    // with the missing rows of the actual scene. The captured
                    // part of the scene is bottom-aligned to meet these rows.
                    // Match the soft background on both sides of the seam. A
                    // sparse four-corner filter leaves moving edges doubled.
                    const vec2 step_uv = vec2(1.35 / 1920.0, 1.35 / 1080.0 * band);
                    vec3 blurred = vec3(0.0);
                    for (int j = -3; j <= 3; j += 2) {
                        for (int i = -3; i <= 3; i += 2) {
                            blurred += textureLod(texSampler, uv + vec2(i, j) * step_uv, 0.0).rgb;
                        }
                    }
                    // FIX-GT7-672: preserve the scene through a fading panel,
                    // including the short blend into the game's own blur.
                    const float weight = smoothstep(join - 6.0 / 1080.0 * band, join, uv.y);
                    vec3 glass_color = blurred * (1.0 / 16.0);
                    if (weight > 0.0) {
                        const vec2 p = vec2(x, (uv.y - extra) / band);
                        const vec3 black = MENU_BLACK(p);
                        const vec3 white = MENU_WHITE(p);
                        const float through = clamp(dot(white - black, vec3(1.0 / 3.0)), 0.0, 1.0);
                        glass_color = mix(glass_color, color_linear.rgb * through + black, weight);
                    }
                    color_linear.rgb = glass_color;
                    shown = false;
                } else if (tall_menu && (pp.hud & 64u) != 0u) {
                    // FIX-GT7-676: the grain replay (FIX-GT7-675) precedes the
                    // game's fade. Match the paper just below the gap in the
                    // display encoding, preserving the grain and the pointer.
                    if (hud_layout_info.x > 0.0) {
                        const vec2 paper = hud_layout_info.yz;
                        const float through = clamp(paper.y - paper.x, 0.0, 1.0);
                        const vec2 below = vec2(0.5, extra + band * (100.5 / 1080.0));
                        const float target = paper.x + through * textureLod(texSampler, below, 0.0).g;
                        const vec2 middle = vec2(0.5, split + 0.5 * extra);
                        const float grain = textureLod(texSampler, middle, 0.0).g;
                        // Ignore small variations in the unfaded paper texture.
                        if (grain > target + 0.01) {
                            color_linear.rgb *= target / grain;
                        }
                    }
                    shown = false;
                } else if (tall_menu && hud_layout_info.x == 2.0) {
                    // FIX-GT7-676: continue the shop's 18-row weave in phase
                    // with the panel. Above the logo only half a repeat fits.
                    // The other half is offset horizontally by half a tile.
                    float row = (uv.y - extra) * 1080.0 / band;
                    float phase = mod(row - 87.0, 18.0);
                    if (abs(x - 0.5) < 0.10) {
                        float dx = phase >= 9.0 ? 9.0 / 1920.0 : 0.0;
                        hud_uv = vec2(x + dx, max(89.5, 87.0 + mod(phase, 9.0)) / 1080.0);
                    } else {
                        hud_uv = vec2(x, (96.0 + mod(phase - 9.0, 18.0)) / 1080.0);
                    }
                    shown = true;
                } else {
                    bar_fill = tall_menu;
                    hud_uv = fill;
                    shown = true;
                }
            } else {
                hud_uv = vec2(x, (uv.y - extra) / band);
                shown = true;
            }
        } else if (music_area) {
            // FIX-GT7-310: the music notification grows left with the title
            // and outlives the Starting Grid header. Keep the upper right
            // anchored through loading and replay, including the vacated rows.
            const float y = uv.y / band_height;
            hud_uv = vec2(uv.x, y < 80.0 / 1080.0 ? y : 81.5 / 1080.0);
            shown = true;
        } else if (target_card || (replay_footer && uv.y >= 0.65)) {
            hud_uv = vec2(uv.x, 1.0 - (1.0 - uv.y) / band_height);
            shown = true;
        } else if (!shown && !letterboxed && !title_area && uv.x >= pp.hud_x0 &&
                   uv.x <= pp.hud_x1 && uv.y >= pp.hud_y0 && uv.y <= pp.hud_y1 &&
                   !(pause_footer && centered.y >= footer_start)) {
            hud_uv = centered;
            shown = true;
            for (uint i = 0u; i < count; ++i) {
                if (inside(hud_uv, layout_.widgets[i].src)) {
                    shown = false;
                    break;
                }
            }
        }
        if (!shown && (pp.hud & 2u) != 0u && !letterboxed && !paused_hud && !overlay) {
            // FIX-GT7-281: moved widgets already contain the fade. Only fill the gaps.
            color_linear.rgb *= 1.0 - hud_bar.w;
        }
        // FIX-GT7-281: the pause dimmer is already baked into the two HUD records.
        // Use its plain fill for gaps left by moving the widgets, including the
        // outer margins. The buttons remain in the middle and keep their original UVs.
        if (!shown && paused_hud) {
            hud_uv = vec2(0.5, 0.03);
            shown = true;
        }
        if (!shown && overlay && !menu_bar_hud && !tall_page) {
            // FEAT-SGT-201: outside the 16:9 band the overlay's nearest edge pixel, where it is the
            // overlay's plain black fill (the top-centre spot checked above): the pause menu's
            // dimming reaches the screen's edges as at 16:9. Coloured or textured UI (a header, a
            // button, a line) that only touches the band's edge is not stretched out.
            const vec3 ref_black = texture(hudBlack, vec2(0.5, 0.03)).rgb;
            const bool black_fill = max(ref_black.r, max(ref_black.g, ref_black.b)) < 0.01;
            const vec2 half_texel = 0.5 / vec2(textureSize(hudBlack, 0));
            const vec2 edge = clamp(vec2((uv.x - pp.hud_x0) / (pp.hud_x1 - pp.hud_x0),
                                         (uv.y - pp.hud_y0) / (pp.hud_y1 - pp.hud_y0)),
                                    half_texel, 1.0 - half_texel);
            const vec3 d_black =
                abs(texture(hudBlack, edge).rgb - texture(hudBlack, vec2(0.5, 0.03)).rgb);
            const vec3 d_white =
                abs(texture(hudWhite, edge).rgb - texture(hudWhite, vec2(0.5, 0.03)).rgb);
            if (black_fill && max(max(d_black.r, d_black.g), max(d_black.b, max(d_white.r,
                    max(d_white.g, d_white.b)))) < 0.02) {
                hud_uv = edge;
                shown = true;
            }
        }
        // FIX-GT7-858: align only the dimmer edges with the middle half of the display.
        // Leave the stamp, caption and buttons in their own layout.
        const float inset_edge = 0.5 * pp.hud_y0 + 2.0 / 1080.0;
        // FIX-GT7-983: the caption shares the instructor's bottom anchor.
        // Correct only the matte below the replay, never the portrait over it.
        if (replay_inset && (uv.y < 0.5 || !result_hud ||
                             (uv.y >= 0.75 && hud_bar_state.z != 5.0)) &&
            abs(abs(uv.y - 0.5) - 0.25) < inset_edge &&
            abs(uv.x - 0.5) < 0.25 + 2.0 / 1920.0) {
            hud_uv = uv;
            shown = true;
        }
        if (shown) {
#ifdef GT7_HDR_MAPS // FIX-GT7-302
            // FIX-GT7-854: keep the draw order and use constant sampler indices
            // so the pass needs no dynamic sampled-image array indexing.
            if (pp.hdr != 0u && pp.sdr_input == 0u) {
                const uint maps = layout_.count.z;
                if ((maps & 1u) != 0u) {
                    color_linear.rgb = compose_map(color_linear.rgb, hud_uv, 0u,
                                                   map_planes[0], map_planes[1]);
                }
                if ((maps & 2u) != 0u) {
                    color_linear.rgb = compose_map(color_linear.rgb, hud_uv, 1u,
                                                   map_planes[2], map_planes[3]);
                }
                if ((maps & 4u) != 0u) {
                    color_linear.rgb = compose_map(color_linear.rgb, hud_uv, 2u,
                                                   map_planes[4], map_planes[5]);
                }
                if ((maps & 8u) != 0u) {
                    color_linear.rgb = compose_map(color_linear.rgb, hud_uv, 3u,
                                                   map_planes[6], map_planes[7]);
                }
                if ((maps & 16u) != 0u) {
                    color_linear.rgb = compose_map(color_linear.rgb, hud_uv, 4u,
                                                   map_planes[8], map_planes[9]);
                }
                if ((maps & 32u) != 0u) {
                    color_linear.rgb = compose_map(color_linear.rgb, hud_uv, 5u,
                                                   map_planes[10], map_planes[11]);
                }
            }
#endif
            // Over black the HUD left its colour times its coverage; over white also
            // 1 - coverage. Blended as the game blends it, in the display buffer's encoding.
            vec3 black = MENU_BLACK(hud_uv);
            vec3 white = MENU_WHITE(hud_uv);
            if (bar_fill) {
                // FIX-GT7-671: reject narrow highlights and posts before extending
                // the background. Filter both passes to preserve HUD coverage.
                const vec2 dx = vec2(32.0 / 1920.0, 0.0);
                const vec3 bl = MENU_BLACK(hud_uv - dx);
                const vec3 br = MENU_BLACK(hud_uv + dx);
                const vec3 wl = MENU_WHITE(hud_uv - dx);
                const vec3 wr = MENU_WHITE(hud_uv + dx);
                black = clamp(black, min(bl, br), max(bl, br));
                white = clamp(white, min(wl, wr), max(wl, wr));
            }
            float transmission = dot(white - black, vec3(1.0 / 3.0));
            // FIX-GT7-862: remove the extra black layer behind the stamp,
            // preserving its premultiplied colour and the dimmed surround.
            if (replay_inset && hud_bar_state.z == 3.0 &&
                all(lessThan(abs(uv - 0.5), vec2(0.25)))) {
                transmission /= 1.0 - hud_bar.w;
            }
            color_linear.rgb = color_linear.rgb * clamp(transmission, 0.0, 1.0) + black;
        }
#ifdef GT7_HDR_MAPS
        if (use_cursor) {
            // FIX-GT7-673: move the pointer as one sprite through the space between
            // the header and the page. Interpolate its origin, never its height.
            const float top = uintBitsToFloat(layout_.map_rects[1].z);
            const float shift = (1.0 - band_height) * smoothstep(48.0 / 1080.0, 120.0 / 1080.0, top);
            const vec2 p = vec2(centered.x, (uv.y - shift) / band_height);
            const vec2 local = p * vec2(textureSize(hudBlack, 0)) - vec2(layout_.map_rects[1].xy);
            const vec2 size = vec2(textureSize(map_planes[2], 0));
            const vec2 span = vec2(size.x, size.y * 0.5);
            if (all(greaterThanEqual(local, vec2(0.0))) && all(lessThan(local, span))) {
                const vec2 q = clamp(local, vec2(0.5), span - 0.5) / size;
                const vec3 black = textureLod(map_planes[2], q, 0.0).rgb;
                const vec3 white = textureLod(map_planes[3], q, 0.0).rgb;
                const float through = clamp(dot(white - black, vec3(1.0 / 3.0)), 0.0, 1.0);
                color_linear.rgb = color_linear.rgb * through + black;
            }
        }
        // FIX-GT7-861: only the dialog uses centred coordinates. Keep the
        // dimmer, timer, map and instruments in their ordinary pause layout.
        if ((pp.hud & 256u) != 0u) {
            const float edge = 0.5 / float(textureSize(map_planes[10], 0).y);
            const bool outside = centered.y < 0.0 || centered.y >= 1.0;
            const vec2 p = vec2(outside ? 0.03 : centered.x, clamp(centered.y, edge, 1.0 - edge));
            const vec3 black = texture(map_planes[10], p).rgb;
            const vec3 white = texture(map_planes[11], p).rgb;
            color_linear.rgb = color_linear.rgb * clamp(dot(white - black, vec3(1.0 / 3.0)),
                                                        0.0, 1.0) + black;
        }
#endif
    }
    if ((pp.hdr != 0u) && (pp.sdr_input != 0u)) {
        // SDR frame on the HDR10 swapchain: BT.709 linear to BT.2020, at the SDR white level.
        vec3 lin = (pp.srgb_input != 0u) ? degamma(color_linear.rgb) : color_linear.rgb;
        vec3 nits = max(bt709_to_bt2020 * lin, vec3(0.0)) * pp.sdr_white_nits;
        color = vec4(nits_to_pq(nits.r), nits_to_pq(nits.g), nits_to_pq(nits.b), color_linear.a);
    } else if ((pp.hdr != 0u) && (pp.ui_layer != 0u)) {
        // HDR-UI: the scene (PQ) with the SDR UI layer over it, composed in linear light.
        vec3 scene = hdr_adjust(color_linear.rgb);
        vec3 scene_nits = vec3(pq_to_nits(scene.r), pq_to_nits(scene.g), pq_to_nits(scene.b));
        vec4 ui = texture(uiSampler, uv);
        float a = clamp(ui.a, 0.0, 1.0);
        vec3 ui_lin = a > 0.0 ? degamma(clamp(ui.rgb / a, 0.0, 1.0)) * a : vec3(0.0);
        vec3 nits = scene_nits * (1.0 - a) + max(bt709_to_bt2020 * ui_lin, vec3(0.0)) * pp.ui_white_nits;
        color = vec4(nits_to_pq(nits.r), nits_to_pq(nits.g), nits_to_pq(nits.b), 1.0);
    } else if (pp.hdr != 0u) {
        color = vec4(hdr_adjust(color_linear.rgb), color_linear.a);
    } else {
        if (pp.srgb_input != 0u) color_linear.rgb = degamma(color_linear.rgb);
        color = vec4(gamma(color_linear.rgb), color_linear.a);
    }
}
