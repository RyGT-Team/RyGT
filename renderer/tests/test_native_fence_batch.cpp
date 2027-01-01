// SPDX-License-Identifier: GPL-2.0-or-later
#include <cmath>
#include <limits>
#include <gtest/gtest.h>
#include "video_core/renderer_vulkan/native_fence_batch.h"

TEST(NativeFenceBatch, OnlyOptionalDirectHeldFlushesShareTheInterval) {
    using Vulkan::SubmitNativeFence;
    EXPECT_TRUE(SubmitNativeFence(true, true, false, false, false, true, 5'000'000, 0, 2'000'000));
    EXPECT_FALSE(SubmitNativeFence(true, true, false, false, false, true, 6'000'000, 5'000'000, 2'000'000));
    EXPECT_TRUE(SubmitNativeFence(true, true, false, false, false, true, 7'000'000, 5'000'000, 2'000'000));
    EXPECT_TRUE(SubmitNativeFence(true, true, false, false, false, true, 4'000'000, 5'000'000, 2'000'000));
    EXPECT_TRUE(SubmitNativeFence(true, true, false, false, false, true, 6'000'000, 5'000'000, 0));
    EXPECT_TRUE(SubmitNativeFence(true, false, true, false, false, true, 6'000'000, 5'000'000, 2'000'000));
    EXPECT_TRUE(SubmitNativeFence(true, false, false, true, false, true, 6'000'000, 5'000'000, 2'000'000));
    EXPECT_TRUE(SubmitNativeFence(true, false, false, false, true, true, 6'000'000, 5'000'000, 2'000'000));
    EXPECT_TRUE(SubmitNativeFence(true, false, false, false, false, false, 6'000'000, 5'000'000, 2'000'000));
    EXPECT_FALSE(SubmitNativeFence(true, false, false, false, false, true, 10'000'000, 5'000'000, 2'000'000));
    // Without an idle callback, a VO-label waiter can be the next operation.
    // Its preceding mandatory flush must never be batched.
    EXPECT_TRUE(SubmitNativeFence(false, true, false, false, false, true, 6'000'000, 5'000'000, 2'000'000));
}

TEST(NativeFenceBatch, ParsesAnExplicitOffAndRejectsMalformedIntervals) {
    using Vulkan::NativeFenceBatchNs;
    EXPECT_EQ(NativeFenceBatchNs(""), 2'000'000);
    EXPECT_EQ(NativeFenceBatchNs("0"), 0);
    EXPECT_EQ(NativeFenceBatchNs(" 2.5 "), 2'500'000);
    for (const auto value : {"-1", "nan", "inf", "1x", "2000", "1e1000"})
        EXPECT_EQ(NativeFenceBatchNs(value), 2'000'000);
}

TEST(NativeFenceBatch, CpuBoundSlowFramesDoNotTriggerHeldLabelFlush) {
    Vulkan::HeldLabelLagGate gate{};
    std::int64_t t = 1'000'000'000;
    // Fast GPU that is CPU-bound / shader-compile stalled: flip times 55-350 ms,
    // submit-to-completion GPU lag 0.5-4.0 ms -> must stay OFF.
    for (int i = 0; i < 120; ++i) {
        const double flip_ms = (i % 10 == 0) ? 350.0 : 65.0;
        const double gpu_lag_ms = 0.5 + (i % 4);
        EXPECT_FALSE(gate.Update(flip_ms, gpu_lag_ms, true, t));
        t += 65'000'000;
    }
    EXPECT_FALSE(gate.Update(65.0, 15.0, true, t));
}

TEST(NativeFenceBatch, SlowGpuDynamicFeedbackDoesNotOscillate) {
    // Reproduces Acidrain's review scenario on a slow GPU (e.g. Radeon 610M):
    // - Batched mode has ~20 ms submit-to-completion lag at 60 ms frame times.
    // - Immediate-flush mode splits submits so per-submit lag drops to ~5 ms while frames remain 60 ms.
    // The gate must turn ON once, stay stably ON with 0 oscillations while frames remain >33 ms,
    // and turn OFF cleanly only after frames recover <=33 ms and minimum dwell elapses.
    Vulkan::HeldLabelLagGate gate{};
    std::int64_t t = 10'000'000'000;
    int transitions = 0;
    bool prev = gate.active;

    for (int frame = 0; frame < 300; ++frame) {
        const double flip_ms = 60.0;
        const double observed_lag_ms = gate.active ? 5.0 : 20.0;
        const bool now_on = gate.Update(flip_ms, observed_lag_ms, true, t);
        if (now_on != prev) {
            ++transitions;
            prev = now_on;
        }
        EXPECT_TRUE(now_on) << "Dropped out of immediate-flush mode at frame " << frame;
        t += 60'000'000;
    }
    EXPECT_EQ(transitions, 1);

    // Even if flip time dips to 35 ms (still >33 ms) with 3 ms lag, stay ON.
    for (int frame = 0; frame < 60; ++frame) {
        EXPECT_TRUE(gate.Update(35.0, 3.0, true, t));
        t += 35'000'000;
    }
    EXPECT_EQ(transitions, 1);

    // Frames genuinely recover to 25 ms (<=33 ms) after >4 s dwell -> exits cleanly once.
    EXPECT_FALSE(gate.Update(25.0, 3.0, true, t));
    EXPECT_FALSE(gate.active);
}

TEST(NativeFenceBatch, MinDwellPreventsFlappingAndStaleSampleFailsSafe) {
    Vulkan::HeldLabelLagGate gate{};
    std::int64_t t = 5'000'000'000;

    // Stale GPU lag sample (no completion in >2 s while frames are >50 ms): fail safe and turn ON.
    EXPECT_TRUE(gate.Update(80.0, 0.0, /*has_recent_lag_sample=*/false, t));

    // Brief recovery to 20 ms after only 1 s (<4 s MinDwellNs): stays ON to prevent rapid flapping.
    EXPECT_TRUE(gate.Update(20.0, 2.0, true, t + 1'000'000'000));
    EXPECT_TRUE(gate.Update(20.0, 2.0, true, t + 3'999'999'999));

    // At exactly 4 s dwell with frames <=33 ms: turns OFF cleanly.
    EXPECT_FALSE(gate.Update(33.0, 2.0, true, t + Vulkan::HeldLabelLagGate::MinDwellNs));

    // Rejects NaN / Inf safely without flipping state unexpectedly.
    EXPECT_FALSE(gate.Update(std::nan(""), 30.0, true, t + 5'000'000'000));
    EXPECT_FALSE(gate.Update(60.0, std::numeric_limits<double>::infinity(), true, t + 6'000'000'000));
}
