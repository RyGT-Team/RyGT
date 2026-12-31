// REFACTOR-SGT-308: Rasterizer's resource, vertex, index and buffer binding, moved from vk_rasterizer.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


// PERF-028: quad lists are drawn as triangle lists through generated indices instead of the
// tessellation helper shaders. On GT Sport's Nurburgring the grass is drawn as quad lists, and
// through the helpers some patches got corners matching no vertex shader output (RenderDoc:
// 66 of 714 patches of one draw, with correct vertex data and sequential indices), stretching
// grass and terrain across the screen.
// Quad (v0, v1, v2, v3) becomes two triangles that keep its winding and its provoking vertex:
// v0 with the first-vertex convention, v3 with the last-vertex one (the OpenGL rule for
// independent quads). Which diagonal the PS4 itself splits along is not documented.
static constexpr std::array<u32, 6> QuadCornersFirstVertex{0, 1, 2, 0, 2, 3};
static constexpr std::array<u32, 6> QuadCornersLastVertex{0, 1, 3, 1, 2, 3};
static constexpr u64 MaxQuadListIndexBytes = 16ULL << 20;

static u32 g_written_next = 0;
namespace {

} // namespace


} // namespace Vulkan
