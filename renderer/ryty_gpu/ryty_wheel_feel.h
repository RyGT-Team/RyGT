// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-1102: lets the driver feel the end of the grip come. GT7's force is that of the front tyres alone. It grows with the corner up
// to some 2 degrees of slip, stays the same up to 8, where the tyres have long given all they have, and then falls away. Of the rear axle
// it says nothing: when the rear steps out the wheel only goes light. In a real car the seat tells it, and the wheel turns to where the
// car really goes by itself.
//
// So this works out from the car's motion (the game's data packet, once a step) how far each axle is on its way to the end of its grip:
//   - rear: from about 80 % of its grip on a force builds up that turns the wheel into the slide, more the faster the rear goes out, and
//     sooner when the driven wheels spin. In a corner that is first a little more weight, then a pull to the way out.
//   - front: past its best angle the wheel goes light, bit by bit, before the game lets go of it.
// More weight: the rear is going. Less weight: the front is. No Windows and no game in here: tools/wheel/feel_test.cpp drives a car of
// its own with it, feel_replay.cpp runs a recording through it.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include "ryty_gpu/ryty_rig_core.h"

namespace RytyWheel {

struct Feel {
    float push{};         ///< added to the game's force: share of full force, + against a right turn, as the game's
    float weight = 1.0f;  ///< the game's force times this
    float rear{}, front{}; ///< slip angles in degrees, for recordings
};

class CarFeel {
public:
    float amount = 0.0f; ///< FfbFeel / 100; 0: nothing changes

    /// The car after a step of the game; `hand`: the wheel, degrees, + right.
    Feel Step(double time, const RytyRig::Car& car, float hand) {
        const float dt = float(time - last);
        last = time;
        // A pause, another race, the car put back on the road: from the start again, the force comes back over half a second.
        if (!car.Driving() || !(dt > 0.0f && dt < 0.25f) || amount <= 0.0f) {
            rear = growth = push = there = 0.0f;
            if (!car.on_track || car.loading) {
                waits = true;
                // The next race may be on a wet road or other tyres: they give differently. The car's own ratio stays, if it was sure.
                if (known > 0.8f) middle = ratio;
                Unlearn();
            }
            // The game ends its force some 15 ms after the pause begins: the weight comes back slowly, or that force would come as a bump.
            weight = dt > 0.0f && dt < 0.25f && car.paused ? weight + (1.0f - weight) * Share(dt, 0.15f) : 1.0f;
            return {0.0f, weight};
        }
        if (car.model != model) { // another car steers otherwise
            model = car.model;
            middle = 15.0;
            Unlearn();
        }
        // A kart's axles are close together. Everything else is near enough to 2.6 m.
        const float tyre = car.radius[2];
        half = tyre > 0.05f && tyre < 0.2f ? 0.53f : 1.3f;
        // The computer drives (a rolling start, a demonstration): the car doesn't steer as the wheel does, and the wheel is left alone.
        const float turned = car.steering * Degrees, held = std::clamp(hand, -180.0f, 180.0f); // the game's number ends at half a turn
        // The two may meet for a moment while it drives: they must agree closely for a second before the wheel counts (again).
        const float apart = std::fabs(turned - held);
        strange = apart > 10.0f + 0.4f * std::fabs(held) ? strange + dt : 0.0f;
        agree = apart < 10.0f + 0.1f * std::fabs(held) ? agree + dt : 0.0f;
        if (strange > 0.15f) waits = true, agree = 0.0f;
        else if (agree > 1.0f) waits = false;
        there = waits ? std::max(there - dt / 0.1f, 0.0f) : std::min(there + dt / 0.5f, 1.0f);
        const float speed = std::max(car.forward, 5.0f);
        // Slow or backwards the angles say nothing about grip, nor do they on the roof or in the air (falling free, heave is -9.8).
        const float upright = std::clamp((std::cos(car.roll) * std::cos(car.pitch) - 0.5f) / 0.25f, 0.0f, 1.0f);
        const float down = std::clamp((car.heave + 8.0f) / 3.0f, 0.0f, 1.0f);
        ground += (std::min(upright, down) - ground) * Share(dt, 0.030f);
        const float counts = there * ground * std::clamp((car.forward - 6.0f) / 6.0f, 0.0f, 1.0f);
        // Dirt, grass, sand and snow give their grip at two to three times the angle.
        const auto loose_wheels = [&](int a, int b) {
            const auto loose = [](char on) { return on == 'D' || on == 'G' || on == 'S' || on == 's' ? 0.5f : 0.0f; };
            return loose(car.surface[a]) + loose(car.surface[b]);
        };
        soft_front += (loose_wheels(0, 1) - soft_front) * Share(dt, 0.2f);
        soft_rear += (loose_wheels(2, 3) - soft_rear) * Share(dt, 0.2f);

        const float back = std::atan2(car.right - half * car.yaw_rate, speed) * Degrees;
        const float ahead = std::atan2(car.right + half * car.yaw_rate, speed) * Degrees;
        const float before = rear;
        rear += (std::clamp(back, -60.0f, 60.0f) - rear) * Share(dt, 0.012f);
        growth += (std::clamp((rear - before) / dt, -60.0f, 60.0f) - growth) * Share(dt, 0.03f);
        turning += (std::clamp((car.yaw_rate - yaw_before) / dt, -30.0f, 30.0f) - turning) * Share(dt, 0.02f);
        yaw_before = car.yaw_rate;
        Learn(car, hand, ahead, dt);
        const float front = hand / ratio - ahead;

        // The rear. Driven wheels that spin have less left to hold the car in the corner: it starts sooner.
        const float spin = std::clamp((std::max(car.wheel[2] * car.radius[2], car.wheel[3] * car.radius[3]) / std::max(car.speed, 5.0f) - 1.05f) / 0.15f, 0.0f, 1.0f);
        const float begins = Begins * (1.0f + 2.0f * soft_rear);
        const float beyond = std::max(std::fabs(rear) - begins * (1.0f - 0.5f * spin), 0.0f), side = rear < 0.0f ? 1.0f : -1.0f;
        const float going = std::max(-side * growth, 0.0f) * std::clamp((std::fabs(rear) - 0.4f * begins) / (0.6f * begins), 0.0f, 1.0f); // only on its way out
        const float pull = 0.24f * (1.0f - std::exp(-beyond / 4.0f)) + std::min(going * 0.004f, 0.08f);
        // It pulls to where the car goes, not further: once the front wheels point there it is over, or a wheel left alone would swing.
        const float open = std::clamp((side * front + 1.0f) / 2.0f, 0.0f, 1.0f);
        const float want = side * pull * amount * counts * (1.0f - known * (1.0f - open));
        push += (want - push) * Share(dt, 0.010f);

        // The front.
        const float past = std::clamp((std::fabs(front) / (1.0f + 1.5f * soft_front) - 4.0f) / 7.0f, 0.0f, 1.0f);
        const float light = 1.0f - 0.8f * past * past * (3.0f - 2.0f * past) * amount * counts * known;
        weight += (light - weight) * Share(dt, 0.030f);
        return {push, weight, rear, front};
    }
    /// Forgets everything but the amount.
    void Restart() {
        const float kept = amount;
        *this = CarFeel{};
        amount = kept;
    }
    float Ratio() const { return ratio; }
    float Known() const { return known; }

private:
    static constexpr float Degrees = 57.29578f;
    static constexpr float Begins = 2.5f;  ///< degrees: the rear has some 80 % of its grip there, all of it at 5 to 6 (measured, two cars)
    static float Share(float dt, float time) { return 1.0f - std::exp(-dt / time); }

    void Unlearn() {
        aa = af = ff = ah = fh = hh = 0.0;
        most = Usual, steady = known = 0.0f;
    }

    /// How many degrees of the wheel turn the front wheels by one. Cars differ (10 to 25), and the game doesn't say. While there is grip to
    /// spare, the front tyres' own slip grows with their side force: hand = ratio * (the way the front axle goes + a little for that force).
    /// The two are fitted over some seconds, the force as the front axle's: the car's and that of the turning that grows. (The game's sway is
    /// what the tyres give: on a banked road it has the car's weight in it already.)
    void Learn(const RytyRig::Car& car, float hand, float ahead, float dt) {
        const float force = car.sway + half * turning;
        // Another car hits it, or it lands: that says nothing about the steering.
        calm = std::fabs(car.right - right_before) > 0.4f + 25.0f * dt ? 0.0f : calm + dt;
        right_before = car.right;
        // Grip to spare: well under the most this car has shown of late, be it a kart, a road car in the rain or a race car.
        if (calm > 0.5f) steady += (std::fabs(car.sway) - steady) * Share(dt, 0.15f);
        most = std::max(most * std::exp(-dt / 90.0f), std::min(steady, 40.0f));
        const float spare = std::max(0.6f * most, 2.5f);
        if (there >= 1.0f && ground > 0.99f && calm > 0.5f && soft_front < 0.05f && soft_rear < 0.05f && car.forward > 8.0f && car.forward < Fast &&
            std::fabs(rear) < 2.0f && std::fabs(force) < spare && car.brake < 0.05f && car.surge < 3.0f && std::fabs(hand) < 200.0f && std::fabs(ahead) < 12.0f) {
            const double keep = std::exp(-dt / 40.0f);
            // The faster, the more of the hand's angle is the tyres' slip and the less the bend.
            const float tells = dt * std::clamp((Fast - car.forward) / 12.0f, 0.0f, 1.0f);
            aa = aa * keep + ahead * ahead * tells, af = af * keep + ahead * force * tells, ff = ff * keep + force * force * tells;
            ah = ah * keep + ahead * hand * tells, fh = fh * keep + force * hand * tells, hh = hh * keep + hand * hand * tells;
        }
        // It starts from 15 : 1, or what this car had in the race before, and a middling tyre, held there by a moment's worth of a gentle bend.
        const double span = (half / 1.3) * (half / 1.3); // a kart's angles are smaller
        const double a = aa + PriorA * span, f = ff + PriorF, h = ah + PriorA * span * middle, g = fh + PriorF * middle * Give, whole = a * f - af * af;
        if (whole > 1e-6) ratio = float(std::clamp((h * f - g * af) / whole, 8.0, 30.0));
        // At one speed the two always grow together, and nothing tells them apart: only what the force doesn't explain counts.
        const double sure = (aa - af * af / (ff + PriorF)) / (Enough * span);
        // And the hand must be explained by it: a car that is pushed about with the hands still has angles, too.
        const double tyre = f > 0.0 ? (g - ratio * af) / f : 0.0;
        const double miss = hh - 2.0 * (ratio * ah + tyre * fh) + ratio * ratio * aa + 2.0 * ratio * tyre * af + tyre * tyre * ff;
        known = float(std::clamp(sure, 0.0, 1.0) * std::clamp((0.3 - miss / (hh + 1.0)) / 0.2, 0.0, 1.0));
    }

    static constexpr float Fast = 36.0f;   ///< m/s: at this speed and above it learns nothing about the steering
    static constexpr double PriorA = 0.25, PriorF = 5.0; ///< how firmly it holds on to where it starts from
    static constexpr double Give = 0.25;   ///< degrees of front slip for 1 m/s2 of a middling tyre
    static constexpr double Enough = 1.2;  ///< of the front axle's angle, squared, over time: then the ratio is sure
    float half = 1.3f; ///< metres from the middle to an axle; cars differ by some 0.2, that is 0.2 degrees in a fast corner
    float ground = 1.0f, soft_front{}, soft_rear{};
    std::int32_t model{};
    static constexpr float Usual = 8.0f;   ///< m/s2: the side force a car is taken to have until it shows more or less
    float turning{}, yaw_before{}, agree{}, right_before{}, calm{}, steady{}, most = Usual;
    bool waits{true};
    double middle = 15.0; ///< the ratio it starts from
    double last{-1.0}, aa{}, af{}, ff{}, ah{}, fh{}, hh{};
    float rear{}, growth{}, push{}, weight = 1.0f, there{}, strange{}, ratio = 15.0f, known{};
};

} // namespace RytyWheel
