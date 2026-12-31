// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-1283 (ryty_gpu/ryty_vr_color.h, which packs the words): the headset's color correction, on the picture's
// sRGB-encoded values: gains, contrast, saturation, gamma.
vec3 Colored(vec3 colour, uvec4 words) {
    if ((words.w & 1u) == 0u) {
        return colour;
    }
#define FACTOR(word, shift) (float((words[word] >> shift) & 0xffffu) / 8192.0)
    const bool swapped = (words.w & 2u) != 0u;
    vec3 c = swapped ? colour.bgr : colour;
    c *= vec3(FACTOR(0, 0), FACTOR(0, 16), FACTOR(1, 0));
    c = (c - 0.5) * FACTOR(1, 16) + 0.5;
    c = mix(vec3(dot(c, vec3(0.2126, 0.7152, 0.0722))), c, FACTOR(2, 0));
    c = pow(clamp(c, 0.0, 1.0), vec3(FACTOR(2, 16)));
#undef FACTOR
    return swapped ? c.bgr : c;
}
