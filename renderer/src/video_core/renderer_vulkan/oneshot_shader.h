// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace Vulkan {
// Source GT7 thumbnail passes are drawn only once; missing either shader can
// permanently omit the saved color image. Other shader hashes remain unchanged.
// FIX-GT7-206: the Scapes photo's own passes too. A shot draws them once, with fragment shaders
// nothing earlier in the session used; skipped while those translated (SHD-005), the first shot
// after every launch was saved black and the later ones were right. 0xf84c7aae draws into the
// 1920x1152 scene target, 0xc4831cd0, 0x997852a8 and 0xf8a8c4e7 after it (all with vertex
// shader 0x3863962b, as the thumbnail's 0x9b9bf2a4).
// FIX-GT7-207: that vertex shader too. The translation skip (SHD-005) looks at each stage's own
// hash, so a draw whose vertex shader still translated was skipped though its fragment shader is
// listed, and a player still saw the first photo black.
constexpr bool IsGt7OneShotShader(std::uint64_t hash) {
    return hash == 0x9b9bf2a4ull || hash == 0x40327433ull || hash == 0xf84c7aaeull ||
           hash == 0xc4831cd0ull || hash == 0x997852a8ull || hash == 0xf8a8c4e7ull ||
           hash == 0x3863962bull;
}
}
