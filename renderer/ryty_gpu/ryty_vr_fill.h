// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-GT7-930 (SHADGT_VR_FILL=1): a picture made up for a refresh of the headset the game has none for, from the last one.
// Until then the last one was shown again: the world stood still for a refresh and jumped with the next. Every picture keeps how far
// each of its pixels goes in a step of the race (from the game's own depth and motion), the headset's thread moves them on.
// The own car, its hands and wipers, and the display's panels stay as they are, and so does the head's place the picture was drawn for:
// the headset's software turns it as it does a repeated one. Nothing waits for a later picture, so nothing is shown later than before.
//
// PERF-GT7-1170 (SHADGT_VR_FILL=2): where the next picture is finished already and only not due yet, the one between is made from both: the
// next one taken back by its own motion, which leads exactly there, and what it hides from the last one moved on. Else as above.
//
// FEAT-GT7-1195 (SHADGT_VR_FILL=3): as 2, and the game makes a picture for every second refresh only (EverySecond in ryty_vr.h).

#pragma once

#include <array>
#include <atomic>
#include <cstdlib>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

#include <vk_mem_alloc.h>

namespace Vulkan::RytyVr::Fill {

/// Of the wide view [0] and the sharp one [1], two layers each, GENERAL: what the game drew this picture with.
struct Inputs {
    struct View {
        VkImageView depth{}, motion{}, whole{}, scene{}; ///< scene: before the display's panels
        VkImageView stencil{};                           ///< of the same picture as the depth
        u32 side = 0;
        std::array<float, 2> jitter{}; ///< PERF-GT7-1171: how far it was drawn aside for the TAA, in its own pixels. The game's motion has it in it
    };
    std::array<View, 2> views;
    bool near_goes = false; ///< PERF-GT7-952: what moves inside the own car goes on too (the made-up picture has to follow the head)
    bool drops = false; ///< the stencil's bit 2 is set where drops lie on the own car's glass
    float nearest = 0.004f, farthest = 75000.0f; ///< the two planes of the depth
    std::array<u32, 4> color{}; ///< FEAT-GT7-1283: the picture's color correction
};
/// Where an eye was and what it saw.
struct Eye {
    std::array<float, 4> turned{0, 0, 0, 1};
    std::array<float, 3> at{};
    std::array<float, 4> tangents{}; ///< left, right, up, down: of the whole wide view
};
/// Which part of the wide view a view shows: its middle (0 to 1) and how much it enlarges.
struct Part {
    float x = 0.5f, y = 0.5f, zoom_x = 1.0f, zoom_y = 1.0f;
};
struct Image {
    VkImage image{};
    VmaAllocation memory{};
    VkImageView view{};
};
/// What a picture for the headset keeps.
struct Kept {
    struct View {
        Image way, under;
        u32 side = 0;
        Part part;
    };
    std::array<View, 2> views;
    std::array<Eye, 2> eyes;
    u64 steps = 0;     ///< the race's
    u64 from = 0;      ///< PERF-GT7-1170: the step its motion begins at, the one before it was drawn for; 0: none
    bool lies = false; ///< the depth is there for the next one
    bool ready = false; ///< one can be made up from it
};

inline const u32 g_method = [] {
    const char* const env = std::getenv("SHADGT_VR_FILL");
    return env && env[0] >= '1' && env[0] <= '3' ? u32(env[0] - '0') : 0u;
}();
inline u32 Method() { ///< SHADGT_VR_FILL: 1 from the last picture, 2 between two where both are there, 3 the same at half the rate, 0 off
    return g_method;
}
inline bool WithNext() { ///< 2 or 3
    return g_method >= 2;
}
inline bool Wanted() {
    return Method() != 0;
}
inline std::atomic<bool> g_checked{}; ///< a test's pictures are being taken: on, whichever side it is
bool On();     ///< and not the old side of a comparison (RYGT_VR_AB=t)
bool Blends(); ///< PERF-GT7-1170: On() with method 2 or 3 (RYGT_VR_AB=G: against method 1)

/// Test builds: the card's time for a part of the work on each picture: 0 and 1 the copies before the panels (wide, sharp), 2 Keep.
void TimeFrom(VkDevice device, VkCommandBuffer commands, u32 part);
void TimeTo(VkCommandBuffer commands, u32 part);

/// Before the first picture: the programs, which take over 100 ms.
void Prepare(VkDevice device);

/// Into the picture's commands, at their end. `before`: what the one drawn before it kept.
void Keep(VmaAllocator allocator, VkDevice device, VkCommandBuffer commands, const Inputs& in, Kept& kept, const Kept* before, const std::array<Eye, 2>& eyes, const Part& sharp, u64 steps);

/// PERF-GT7-949: how far each eye has gone since the picture was drawn, in metres, seen from the eye as it was. follow: the picture goes by it.
struct Shift {
    std::array<std::array<float, 3>, 2> eyes{};
    bool follow = false;
};
/// Into the headset thread's commands: the picture `steps` later. `last`: the picture's views, as storage images. False: nothing was recorded.
bool MakeUp(VmaAllocator allocator, VkDevice device, VkCommandBuffer commands, const Kept& kept, const std::array<VkImageView, 2>& last, u32 steps, const Shift& shift, bool paint,
            std::array<VkImage, 2>& made, u32 set = 0); ///< set 1: the recorder's own, for a check

/// PERF-GT7-1170: one of the two pictures another is made between.
struct Between {
    const Kept* kept = nullptr;
    std::array<VkImageView, 2> picture{}; ///< its views, as storage images
    float steps = 0; ///< from it to the one to be made: below 0 for the later picture
    Shift shift; ///< from its eyes to those of the one to be made, seen from the latter
    std::array<std::array<float, 4>, 2> turn{{{0, 0, 0, 1}, {0, 0, 0, 1}}}; ///< from its eyes to those
    bool no_strips = true; ///< PERF-GT7-1174, of the later one: what hid a place is not taken from the earlier picture as what lies behind it
};
/// As MakeUp. The one made looks where `next` does, its sharp part too. `last`: none if it is not to be used. `used_last`: whether it was (no memory for its images).
bool Blend(VmaAllocator allocator, VkDevice device, VkCommandBuffer commands, const Between& next, const Between* last, bool paint, std::array<VkImage, 2>& made, u32 set = 0, bool* used_last = nullptr);

} // namespace Vulkan::RytyVr::Fill
