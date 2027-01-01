// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <imgui.h>

#include "video_core/renderer_vulkan/vk_instance.h"
#include "vulkan/vulkan_handles.hpp"

union SDL_Event;

namespace Vulkan {
struct Frame;
}

namespace ImGui::Core {

void Initialize(const Vulkan::Instance& instance, const Frontend::WindowSDL& window,
                u32 image_count, vk::Format surface_format,
                const vk::AllocationCallbacks* allocator = nullptr);

void OnResize();

void OnSurfaceFormatChange(vk::Format surface_format, bool hdr);

void Shutdown(const vk::Device& device);

bool ProcessEvent(SDL_Event* event);

void AcquireGamepadInputCapture();
void ReleaseGamepadInputCapture();
bool IsGamepadInputCaptured();

// FEAT-SGT-339: the PC keyboard types in the on-screen keyboard's text field. The IME UIs call
// NoteImeTextEntry every frame they draw the field (typing: it takes the keyboard; active: the ImGui
// widget is active). While a text field is shown, a printable key starts typing (TakeImeTypingRequest)
// and is kept from the pad bindings; the characters typed before the widget is active are kept and
// handed back to it (FeedImeTypedText).
void NoteImeTextEntry(bool typing, bool active);
bool TakeImeTypingRequest();
void FeedImeTypedText();

ImGuiID NewFrame(bool is_reusing_frame = false);

void Render(const vk::CommandBuffer& cmdbuf, const vk::ImageView& image_view,
            const vk::Extent2D& extent, bool black = false); ///< black: cleared, no layer drawn

bool MustKeepDrawing(); // Force the emulator redraw

} // namespace ImGui::Core
