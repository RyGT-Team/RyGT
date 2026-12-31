// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
// DIAG-SGT-522 (RYTY_REPLAY_STAMPS=1, ryty-replay only): when a list of the compute queue begins and ends, told by the card itself: it writes
// into memory the processor watches. Against that, when the driver's semaphore says so.
#pragma once
#ifdef RYGT_REPLAY
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <immintrin.h>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan::ReplayStamps {
inline bool On() {
    static const bool on = std::getenv("RYTY_REPLAY_STAMPS") != nullptr;
    return on;
}
constexpr u32 Slots = 256;
struct State {
    vk::Buffer buffer{};
    volatile u32* words = nullptr;
    vk::CommandPool pool{};
    std::array<vk::CommandBuffer, Slots * 2> lists{};
    std::array<std::atomic<s64>, Slots> handed{};
    bool tried = false;
    std::atomic<bool> ready{};
};
inline State g_state;
inline s64 Now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

inline bool Make(vk::PhysicalDevice card, vk::Device device, u32 family) {
    auto& s = g_state;
    if (std::exchange(s.tried, true)) return s.ready;
    const auto buffer = device.createBuffer({.size = Slots * 128, .usage = vk::BufferUsageFlagBits::eTransferDst}).value;
    const auto needs = device.getBufferMemoryRequirements(buffer);
    const auto kinds = card.getMemoryProperties();
    constexpr auto wanted = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent | vk::MemoryPropertyFlagBits::eHostCached;
    for (u32 kind = 0; kind < kinds.memoryTypeCount; ++kind) {
        if (!(needs.memoryTypeBits >> kind & 1) || (kinds.memoryTypes[kind].propertyFlags & wanted) != wanted) continue;
        const auto memory = device.allocateMemory({.allocationSize = needs.size, .memoryTypeIndex = kind}).value;
        (void)device.bindBufferMemory(buffer, memory, 0);
        s.words = static_cast<volatile u32*>(device.mapMemory(memory, 0, VK_WHOLE_SIZE).value);
        s.buffer = buffer;
        s.pool = device.createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = family}).value;
        const auto lists = device.allocateCommandBuffers({.commandPool = s.pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = Slots * 2}).value;
        for (u32 i = 0; i < Slots * 2; ++i) s.lists[i] = lists[i];
        s.ready = true;
        return true;
    }
    return false;
}
/// The two lists around list `value`. The submitting thread's.
inline std::array<vk::CommandBuffer, 2> Around(u64 value) {
    auto& s = g_state;
    const u32 slot = u32(value % Slots);
    for (u32 end = 0; end < 2; ++end) {
        const auto list = s.lists[slot * 2 + end];
        (void)list.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        const vk::MemoryBarrier2 before{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite};
        if (end) list.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        list.fillBuffer(s.buffer, slot * 128 + end * 64, 4, u32(value));
        const vk::MemoryBarrier2 after{.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                       .dstStageMask = vk::PipelineStageFlagBits2::eHost, .dstAccessMask = vk::AccessFlagBits2::eHostRead};
        list.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
        (void)list.end();
    }
    return {s.lists[slot * 2], s.lists[slot * 2 + 1]};
}
inline void Handed(u64 value) { g_state.handed[value % Slots].store(Now(), std::memory_order_release); }

/// The waiting thread: when the marks and when the semaphore came, from the hand-over on.
template <typename Refreshed>
void Watch(u64 value, Refreshed&& done) {
    auto& s = g_state;
    if (!s.ready.load(std::memory_order_acquire)) return;
    const u32 slot = u32(value % Slots);
    s64 begun = 0, ended = 0, told = 0;
    const s64 from = Now();
    const bool late_begin = s.words[slot * 32] == u32(value);
    while (Now() - from < 5'000'000) {
        const s64 now = Now();
        if (!begun && s.words[slot * 32] == u32(value)) begun = now;
        if (!ended && s.words[slot * 32 + 16] == u32(value)) ended = now;
        if (!told && done()) told = now;
        if (told && ended) break;
        _mm_pause();
    }
    const s64 handed = s.handed[slot].load(std::memory_order_acquire);
    static std::array<double, 3> sum{};
    static u32 count = 0, late = 0;
    if (!told || !ended || !begun || handed > ended) return;
    if (late_begin) { // it had begun before anybody looked
        ++late;
        return;
    }
    sum[0] += double(begun - handed) / 1000, sum[1] += double(ended - begun) / 1000, sum[2] += double(told - ended) / 1000;
    if (++count % 200 == 0) {
        std::fprintf(stderr, "[stamps] %u lists (%u seen too late): %.1f us from the hand-over to its begin, %.1f on the card, %.1f more until the semaphore says so\n", count, late, sum[0] / 200, sum[1] / 200, sum[2] / 200);
        sum = {};
    }
}
} // namespace Vulkan::ReplayStamps
#endif