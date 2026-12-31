// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// DIAG-GT7-990, test builds only (RYGT_VR_DEV): only files that have it include this.
#include <array>

#include "common/assert.h"
#include "common/types.h"
#include "ryty_gpu/ryty_vr_ab.h"
#include "video_core/renderer_vulkan/second_queue.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

/// DIAG-GT7-990 (SHADGT_VR_AB_CARD=1 with RYGT_VR_AB): the time in which one of the card's queues really works, for each side of a
/// comparison by turns. As CardTime does it: each submission goes between two command buffers of one time stamp each, recorded once,
/// so nothing is added inside the lists: no barrier, no split. Work put into the submission outside the renderer's lists is in it, too.
/// What two submissions share counts once, the gaps between them not at all.
/// What it cannot see:
/// - time the card gives to other programs (the headset's compositor) while a submission is under way counts as the game's;
/// - the card's clock: it goes up and down with load, power and heat, and with it the time for the same work. A side that leaves the card
///   more rest may be clocked lower and look dearer than it is. DIAG-GT7-959 logs the clock;
/// - what the graphics queue waits for between submissions (the compute queue, the recorder) is a gap: only the pictures a second show it;
/// - the two queues share the card: compute work beside the graphics makes both slower, and their times can't be added up;
/// - work submitted past the scheduler (the headset's own copies, the window, the second queue of PERF-SGT-496) is left out.
class CardByTurns {
public:
    static constexpr u32 Slots = 512; ///< submissions on their way

    CardByTurns(vk::Device device_, u32 family, double ns_a_tick, bool compute_)
        : device{device_}, ms_a_tick{ns_a_tick / 1e6}, compute{compute_} {
        const auto [pool_result, pool] = device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = Slots * 2});
        const auto [commands_result, commands] = device.createCommandPool({.queueFamilyIndex = family});
        ASSERT_MSG(pool_result == vk::Result::eSuccess && commands_result == vk::Result::eSuccess, "DIAG-GT7-990: no pools for the time stamps");
        queries = pool;
        const auto [result, buffers] = device.allocateCommandBuffers({
            .commandPool = commands,
            .level = vk::CommandBufferLevel::ePrimary,
            .commandBufferCount = Slots * 2,
        });
        ASSERT_MSG(result == vk::Result::eSuccess, "DIAG-GT7-990: no command buffers for the time stamps");
        for (u32 i = 0; i < Slots; ++i) {
            auto& slot = slots[i];
            slot.before = buffers[i * 2];
            slot.after = buffers[i * 2 + 1];
            bool ok = slot.before.begin(vk::CommandBufferBeginInfo{}) == vk::Result::eSuccess;
            slot.before.resetQueryPool(queries, i * 2, 2);
            slot.before.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, queries, i * 2);
            ok &= slot.before.end() == vk::Result::eSuccess;
            ok &= slot.after.begin(vk::CommandBufferBeginInfo{}) == vk::Result::eSuccess;
            slot.after.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, queries, i * 2 + 1);
            ok &= slot.after.end() == vk::Result::eSuccess;
            ASSERT_MSG(ok, "DIAG-GT7-990: the time stamps cannot be recorded");
        }
    }

    /// The thread that submits: the stamps for the submission that signals `tick`, or none. `done(tick)`: whether the card is through with one.
    struct Stamps {
        vk::CommandBuffer before, after;
    };
    Stamps Next(u64 tick, RytyVr::Ab::CardMark mark, auto&& done) {
        for (; read != next && done(slots[read % Slots].tick); ++read) {
            Read(read % Slots);
        }
        if (next - read == Slots) {
            return {};
        }
        auto& slot = slots[next++ % Slots];
        slot.tick = tick;
        slot.mark = mark;
        return {slot.before, slot.after};
    }

private:
    struct Slot {
        vk::CommandBuffer before, after;
        u64 tick = 0;
        RytyVr::Ab::CardMark mark;
    };

    void Read(u32 at) {
        std::array<u64, 2> ticks{};
        if (device.getQueryPoolResults(queries, at * 2, 2, sizeof(ticks), ticks.data(), sizeof(u64), vk::QueryResultFlagBits::e64) !=
            vk::Result::eSuccess) {
            return;
        }
        RytyVr::Ab::AddCard(compute, slots[at].mark, double(busy.Add(ticks[0], ticks[1])) * ms_a_tick);
    }

    vk::Device device;
    double ms_a_tick;
    bool compute;
    vk::QueryPool queries; ///< never freed: it lives as long as the program
    std::array<Slot, Slots> slots;
    u64 next = 0, read = 0;
    CardBusy busy;
};

} // namespace Vulkan
