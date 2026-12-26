// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cmath>
#include <optional>
#include <utility>

#include "common/types.h"

namespace AmdGpu {

/// For a change that is measured in one run: the frames take turns by arm, a frame belongs to one arm as a whole.
/// The first three frames of a turn are not counted (the recorders still finish the turn before, and their memory
/// settles). One thread.
class FrameTurns {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr u32 MaxArms = 8;
    static constexpr u64 Settle = 3;

    struct Arm {
        double ms{};  ///< the counted frames' time
        u64 frames{}; ///< how many those are
        double Mean() const {
            return frames != 0 ? ms / double(frames) : 0.0;
        }
    };
    using Arms = std::array<Arm, MaxArms>;

    FrameTurns() = default;
    FrameTurns(u32 arms, u64 turn_) : count{arms}, turn{turn_} {}

    /// The frame with this number begins: its arm.
    u32 Begin(u64 frame, Clock::time_point now) {
        if (frame == last + 1 && last % turn >= Settle) {
            arms_[arm].ms += std::chrono::duration<double, std::milli>(now - at).count();
            ++arms_[arm].frames;
        }
        last = frame;
        at = now;
        arm = static_cast<u32>(frame / turn % count);
        return arm;
    }
    /// The arms since the last time, once every `period`.
    std::optional<Arms> Take(Clock::time_point now, Clock::duration period) {
        if (now - since < period) {
            return {};
        }
        const bool first = since == Clock::time_point{};
        since = now;
        auto taken = std::exchange(arms_, Arms{});
        if (first) {
            return {};
        }
        return taken;
    }

private:
    u32 count{1};
    u64 turn{16};
    u64 last{~u64{0} - 1};
    u32 arm{};
    Clock::time_point at{}, since{};
    Arms arms_{};
};

/// PERF-SGT-516: how sure the differences between arms are. Each turn of another arm is compared with the turn of arm 0 in the
/// same round, so what changes slowly along a lap drops out. Only whole turns count, and none with a hitch in it: those are
/// counted by arm instead. One thread.
class TurnPairs {
public:
    using Clock = FrameTurns::Clock;
    static constexpr double Hitch = 50.0; ///< ms

    struct Result {
        u64 pairs{};
        double difference{}; ///< ms a frame, this arm less arm 0
        double error{};      ///< its standard error
        u64 hitches{};       ///< turns of this arm with one
    };
    using Results = std::array<Result, FrameTurns::MaxArms>;

    explicit TurnPairs(u64 turn_, u32 arms_ = 2) : turn{turn_}, count{arms_} {}

    /// The frame with this number begins.
    void Begin(u64 frame, Clock::time_point now) {
        if (frame == last + 1 && last % turn >= FrameTurns::Settle) {
            const double took = std::chrono::duration<double, std::milli>(now - at).count();
            ms += took;
            ++frames;
            hitch |= took > Hitch;
        }
        if (frame / turn != last / turn) {
            EndTurn(static_cast<u32>(last / turn % count));
        }
        last = frame;
        at = now;
    }
    /// Since the last time, by arm.
    Results Take() {
        Results taken{};
        for (u32 i = 0; i < count; ++i) {
            const Sum sum = std::exchange(sums[i], Sum{});
            taken[i] = {sum.pairs, sum.mean, sum.pairs > 1 ? std::sqrt(sum.squares / double(sum.pairs - 1) / double(sum.pairs)) : 0.0,
                        sum.hitches};
        }
        return taken;
    }

private:
    struct Sum {
        u64 pairs{};
        double mean{}, squares{};
        u64 hitches{};
    };

    void EndTurn(u32 arm) {
        Sum& sum = sums[arm];
        sum.hitches += hitch;
        std::optional<double> now;
        if (!hitch && frames == turn - FrameTurns::Settle) {
            now = ms / double(frames);
        }
        if (arm == 0) {
            before = now;
        } else if (before && now) {
            const double value = *now - *before, off = value - sum.mean;
            sum.mean += off / double(++sum.pairs);
            sum.squares += off * (value - sum.mean);
        }
        ms = 0;
        frames = 0;
        hitch = false;
    }

    u64 turn;
    u32 count;
    u64 last{~u64{0} - 1};
    Clock::time_point at{};
    double ms{};
    u64 frames{};
    bool hitch{};
    std::optional<double> before; ///< the mean of this round's turn of arm 0
    std::array<Sum, FrameTurns::MaxArms> sums{};
};
} // namespace AmdGpu