// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-GT7-949: the head's place when a rig shakes its driver. Two things without a call to OpenXR, so that they can be tested alone:
// how large and how fast the shake is, and a filter that leaves small quick shifts out (SHADGT_VR_HEAD_CALM=<mm>, off).

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace Vulkan::RytyVr::Shake {

using Place = std::array<double, 3>; ///< metres

inline Place Less(const Place& a, const Place& b) {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}
inline double Length(const Place& a) {
    return std::hypot(a[0], a[1], a[2]);
}

/// Goes along with a place and its speed: with what is slower than about `hertz`. A plain mean trails a steady lean by its speed, and
/// what it trails by looked like a shake. This one does not.
struct Along {
    Place at{}, speed{}; ///< metres, metres a second
    double time = 0;     ///< seconds, of the newest place
    bool begun = false;

    /// False: it began anew, after a gap or a jump (the middle was set anew).
    bool Take(const Place& place, double when, double hertz) {
        const double after = when - time;
        if (begun && after <= 0.0 && after > -0.05) return false; // the same again
        const Place off = Less(place, At(when));
        if (!begun || after <= 0.0 || after > 0.1 || Length(off) > 0.10) {
            at = place, speed = {}, time = when, begun = true;
            return false;
        }
        const double keeps = std::exp(-2.0 * std::numbers::pi * hertz * after);
        const Place now = At(when);
        for (int i = 0; i < 3; ++i) {
            at[i] = now[i] + (1.0 - keeps * keeps) * off[i];
            speed[i] += (1.0 - keeps) * (1.0 - keeps) * off[i] / after;
        }
        time = when;
        return true;
    }
    Place At(double when) const { ///< a little before or after the newest too
        const double by = std::clamp(when - time, -0.1, 0.1);
        return {at[0] + speed[0] * by, at[1] + speed[1] * by, at[2] + speed[2] * by};
    }
};

/// Of a place told once a refresh: its speed, and what of it is quicker than about 3 Hz.
struct Meter {
    Place last{};
    Along slow;
    bool above = false;
    unsigned count = 0, turns = 0;
    double seconds = 0, path = 0, quick = 0, quick_most = 0;

    void Take(const Place& at, double when) {
        const double after = when - slow.time;
        const Place off = Less(at, slow.At(when)); // before it goes along
        const bool on = slow.Take(at, when, 3.0);
        const double way = Length(Less(at, last));
        last = at;
        if (!on) return;
        path += way, seconds += after;
        const double length = Length(off);
        quick += length * length, quick_most = std::max(quick_most, length), ++count;
        if (off[1] > 0.0 != above) above = !above, ++turns; // up and down: what a seat does most
    }
    double Speed() const { return seconds > 0 ? path / seconds : 0; }                  ///< metres a second
    double Quick() const { return count != 0 ? std::sqrt(quick / count) : 0; }          ///< metres, the root of the mean square
    double Hertz() const { return seconds > 0 ? 0.5 * turns / seconds : 0; }            ///< of the quick part, up and down
    void Clear() { count = turns = 0, seconds = path = quick = quick_most = 0; }
};

/// Leaves out what a shake adds to where the head goes anyway, up to `least` metres: no place is further than that from the true one, and
/// nothing is made larger. Never turns: those the headset's software corrects itself.
struct Calm {
    Along way;

    /// `hertz`: what is slower goes through. Lower: calmer, but a lean is left behind for longer, though never by more than `least`.
    void Follow(const Place& at, double when, double hertz = 1.0) { way.Take(at, when, hertz); }
    /// What to add to the place of that time. Places for several times, before and after the newest, lie on one line.
    Place Off(const Place& at, double when, double least) const {
        if (!way.begun || least <= 0.0) return {};
        const Place off = Less(at, way.At(when));
        const double far_off = Length(off), out = far_off <= least ? -1.0 : -least / far_off;
        return {off[0] * out, off[1] * out, off[2] * out};
    }
};

} // namespace Vulkan::RytyVr::Shake
