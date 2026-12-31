// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <source_location>

#include "common/types.h"

namespace Vulkan {
struct RenderState;
}

/// DIAG-GT7-1176: who ends the eyes' pass though the next one goes on in the same pictures, and what the lists are sent for.
/// The functions are in vk_rasterizer_native_passes.cpp and exist in test builds only (RYGT_VR_DEV): call them from files that have it.
/// noexcept and out of line: a call to them adds no branch to its caller, which keeps its usage profile.
namespace Vulkan::PassEnds {

constexpr const char* QueueEmpty = "queue empty";
constexpr const char* QueueEmptySent = "queue empty, its signals sent before";

/// What the next list this thread sends is sent for (nullptr: nothing special, its caller's line says it).
void Because(const char* why) noexcept;
/// The same for a signal of the game that sends the list itself.
void BecauseOfSignal(bool readbacks, bool address_pending, bool held, bool spun, bool not_held, bool end_of_pipe) noexcept;
/// The rasterizer's scheduler sends a list / has sent it.
void Sending(const std::source_location& where) noexcept;
void Sent() noexcept;

/// An open pass ends / one begins.
void Ended(const RenderState& state, bool hud, const std::source_location& where) noexcept;
void Began(const RenderState& state, bool hud, u64 frame) noexcept;

/// The recorder: its queue is empty and the idle hook begins / work is there again.
void Idle() noexcept;
void Work() noexcept;
/// It waited before the idle hook (PERF-GT7-1177); whether a job came in time.
void Waited(bool came) noexcept;

} // namespace Vulkan::PassEnds
