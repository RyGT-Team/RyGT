// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Include vulkan-hpp header
#define VK_ENABLE_BETA_EXTENSIONS
#define VK_NO_PROTOTYPES
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#define VULKAN_HPP_NO_CONSTRUCTORS
#define VULKAN_HPP_NO_STRUCT_SETTERS
#define VULKAN_HPP_HAS_SPACESHIP_OPERATOR
#define VULKAN_HPP_NO_EXCEPTIONS
// Define assert-on-result to nothing to instead return the result for our handling.
#define VULKAN_HPP_ASSERT_ON_RESULT

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-value"
#include <vulkan/vulkan.hpp>
#pragma clang diagnostic pop

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1

VK_DEFINE_HANDLE(VmaAllocator)
namespace Vulkan {
/// FIX-SGT-542: what AMD's driver keeps in video memory first when it is full (AMD-VRAM-003). VMA takes the
/// priority of an allocation with memory of its own, and of a pool, from its create info, where one left out is
/// 0, the first to go: large render targets went before textures. Set one in every create info.
constexpr float NormalMemoryPriority = 0.5f; ///< Vulkan's default, and VMA's for its shared blocks
constexpr float TargetMemoryPriority = 1.0f; ///< drawn to every frame
vk::DeviceSize TrimEmptyVmaBlocks(VmaAllocator allocator);
vk::DeviceSize EmptyVmaBytesFreed();
}
