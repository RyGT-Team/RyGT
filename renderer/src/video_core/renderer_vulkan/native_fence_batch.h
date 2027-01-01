// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <charconv>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace Vulkan {
inline std::int64_t NativeFenceBatchNs(std::string_view text) {
    constexpr std::int64_t Default = 2'000'000;
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == text.npos) return Default;
    text.remove_prefix(first);
    text = text.substr(0, text.find_last_not_of(" \t\r\n") + 1);
    double ms{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), ms);
    // Keep malformed settings from turning a batching interval into an indefinite wait.
    if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(ms) ||
        ms < 0 || ms > 1000) return Default;
    return static_cast<std::int64_t>(ms * 1'000'000.0);
}

inline bool SubmitNativeFence(bool pipelined, bool flush, bool hold_flush, bool readbacks, bool address_pending,
                               bool direct_hold, std::int64_t now, std::int64_t last_submit,
                               std::int64_t interval) {
    if (hold_flush || readbacks || address_pending || !direct_hold) return true;
    if (!flush) return false;
    if (!pipelined) return true; // no recorder-idle progress hook in this mode
    return interval <= 0 || last_submit <= 0 || now < last_submit || now - last_submit >= interval;
}

// PERF-SGT-558: FIX-SGT-273's immediate held-label flush exists for slow GPUs (e.g. Radeon 610M
// running 50-400 ms GPU-bound frames), where batching a held label delays it behind a whole GPU
// frame and drops GT7 HUD text. On a fast GPU that is CPU-bound (slow flip intervals >50 ms, but
// submitted command buffers finish on the GPU in ~0.5-3 ms), flushing every held label turns into
// ~150+ extra vkQueueSubmits per frame and can trap frame times above the 33 ms turn-off point.
//
// Entry requires both slow flip intervals (>50 ms) and real submit-to-completion GPU lag (>15 ms,
// or no recent completion sample for >2 s as a fail-safe). Once enabled, exit depends ONLY on flip
// interval recovery (<=33 ms) after a minimum dwell time, never on GPU lag dropping while frames
// remain slow: immediate flushing itself splits GPU work into smaller submits with lower per-submit
// lag, so gating exit on GPU lag would oscillate back and forth on slow GPUs.
struct HeldLabelLagGate {
    static constexpr double FlipSlowEnterMs = 50.0;
    static constexpr double FlipSlowExitMs = 33.0;
    static constexpr double GpuLagEnterMs = 15.0;
    static constexpr std::int64_t MinDwellNs = 4'000'000'000;
    static constexpr std::int64_t LagStaleNs = 2'000'000'000;

    bool active = false;
    std::int64_t entered_ns = 0;

    bool Update(double flip_avg_ms, double gpu_submit_lag_ms, bool has_recent_lag_sample,
                std::int64_t now_ns) noexcept {
        if (!std::isfinite(flip_avg_ms)) {
            return active;
        }
        if (!active) {
            const bool gpu_backlogged =
                !has_recent_lag_sample ||
                (std::isfinite(gpu_submit_lag_ms) && gpu_submit_lag_ms > GpuLagEnterMs);
            if (flip_avg_ms > FlipSlowEnterMs && gpu_backlogged) {
                active = true;
                entered_ns = now_ns;
            }
            return active;
        }
        const bool dwell_met = now_ns < entered_ns || (now_ns - entered_ns) >= MinDwellNs;
        if (flip_avg_ms <= FlipSlowExitMs && dwell_met) {
            active = false;
        }
        return active;
    }
};
} // namespace Vulkan
