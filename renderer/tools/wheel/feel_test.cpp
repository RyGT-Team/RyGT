// SPDX-License-Identifier: GPL-2.0-or-later
// feel_test: CarFeel (FEAT-GT7-1102) without a game: a simple car on two axles, a wheel with weight, and a driver whose hands give way.
// Looks for: nothing on a straight and in a gentle corner; the right side; the bounds; a hand off the wheel in a slide must not make it swing.
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include "ryty_gpu/ryty_wheel_feel.h"
#include "ryty_gpu/ryty_wheel_force.h"
using namespace RytyWheel;
static int bad = 0;
static void Check(bool good, const char* what) { std::printf("%s  %s\n", good ? "ok  " : "BAD ", what), bad += !good; }
struct Sim {
    double t = 1; float v = 25, side = 0, yaw = 0, hand = 0, hand_speed = 0, grip_rear = 1, gas = 0, force = 0; CarFeel feel = [] { CarFeel half; half.amount = .5f; return half; }(); Feel now; ForceShaper shaper{ForceSettings{}};
    float most_push = 0, least = 1; int turns = 0; bool other = false, waves = false; float other_hand = 0; float last_dir = 0; float ratio = 15; RytyRig::Car set; float half = 1.3f; int late = 0; std::deque<Feel> old_feel; std::deque<float> old_force; float swing = 0;
    static float Tyre(float slip) { const float x = slip / 0.095f; return 9.0f * std::sin(1.45f * std::atan(1.35f * x)); } // m/s2, best at 5 to 6 degrees
    // `hold`: the driver's torque on the wheel, Nm, for (time, hand)
    void Run(float seconds, const std::function<float(double, float, float)>& hold, bool on = true) {
        for (int i = 0, n = int(seconds * 1000); i < n; ++i) {
            t += .001; if (waves) v = 20 + 9 * std::sin(float(t) * .37f); const float d = hand / ratio / 57.29578f;
            const float af = d - std::atan2(side + half * yaw, v), ar = -std::atan2(side - half * yaw, v), ff = Tyre(af) / 2, fr = Tyre(ar) / 2 * grip_rear;
            side += (ff + fr - v * yaw) * .001f; yaw += (ff - fr) * half / (half * half * .95f) * .001f;
            if (i % 11 == 0) {
                RytyRig::Car c = set; c.on_track = true; c.forward = v, c.right = side, c.speed = v, c.yaw_rate = yaw, c.sway = ff + fr; c.packet = i; c.steering = std::clamp((other ? other_hand : hand) / 57.29578f, -3.14159f, 3.14159f); const float w = half < 1 ? .13f : .33f; c.radius = {w, w, w, w}; c.wheel = {v / w, v / w, v / w * (1 + gas), v / w * (1 + gas)};
                now = feel.Step(t, c, hand); most_push = std::max(most_push, std::fabs(now.push)), least = std::min(least, now.weight);
                // The game's force as measured: flat from 2 to 8 degrees, then away.
                const float a = std::fabs(af) * 57.29578f; force = (af < 0 ? -1.f : 1.f) * .32f * std::min(a / 2.f, 1.f) * (a > 8 ? std::max(.3f, 1 - (a - 8) / 6) : 1.f);
                // The real chain: the packet and the force reach the wheel `late` steps of the game after the movement.
                old_feel.push_back(now), old_force.push_back(force); while (int(old_feel.size()) > late + 1) old_feel.pop_front(), old_force.pop_front();
                shaper.Force(t, old_force.front(), true);
            }
            shaper.Steering(t, hand);
            if (on && !old_feel.empty()) shaper.Car(t, old_feel.front());
            const float played = shaper.Output(t) * 25.0f; // Nm, + turns the wheel left
            const float torque = -played + hold(t, hand, hand_speed) - .35f * hand_speed / 57.3f; // bearing and Tuner's damping
            hand_speed += torque / .06f * 57.29578f * .001f; hand += hand_speed * .001f; hand = std::clamp(hand, -450.f, 450.f); swing = std::max(swing, std::fabs(hand));
            if (std::fabs(hand_speed) > 40 && (hand_speed > 0) != (last_dir > 0)) ++turns, last_dir = hand_speed;
        }
    }
};
static auto Hands(float want, float stiff) { return [=](double, float hand, float speed) { return std::clamp((want - hand) * stiff - speed * stiff * .08f, -14.f, 14.f); }; }
int main() {
    { Sim s; s.Run(3, Hands(0, .5f)); Check(s.most_push < .001f && s.least > .999f, "straight: nothing added"); }
    { Sim s; s.Run(4, Hands(18, .5f)); std::printf("      gentle corner: rear %.1f, front %.1f deg, push %.3f, weight %.2f\n", s.now.rear, s.now.front, s.now.push, s.now.weight); Check(s.most_push < .01f && s.now.weight > .97f, "gentle corner: nothing added"); }
    { Sim s; s.Run(3, Hands(36, .5f)); const float before = s.now.push; s.grip_rear = .8f; s.Run(.35f, Hands(36, .5f)); std::printf("      rear loses a fifth of its grip in a right corner: rear %.1f deg, push %.3f -> %.3f\n", s.now.rear, before, s.now.push); Check(s.now.push > before + .02f, "right corner, rear goes: turns the wheel left"); }
    { Sim s; s.Run(3, Hands(-36, .5f)); s.grip_rear = .8f; s.Run(.35f, Hands(-36, .5f)); Check(s.now.push < -.02f, "left corner, rear goes: turns the wheel right"); }
    { Sim s; s.waves = true; s.Run(30, [](double t, float hand, float speed) { return Hands(22 * std::sin(float(t)), .5f)(t, hand, speed); }); s.waves = false; s.v = 25; s.Run(3, Hands(170, .5f)); std::printf("      too much steering: front %.1f deg, weight %.2f, ratio %.1f (%.2f sure)\n", s.now.front, s.now.weight, s.feel.Ratio(), s.feel.Known()); Check(s.now.weight < .75f, "front past its best: lighter"); }
    { Sim s; s.ratio = 21; s.waves = true; s.Run(30, [](double t, float hand, float speed) { return Hands(40 * std::sin(float(t) * .8f), .5f)(t, hand, speed); }); std::printf("      a car of 21 : 1 is taken for %.1f : 1\n", s.feel.Ratio()); Check(std::fabs(s.feel.Ratio() - 21) < 2.5f, "the steering's ratio is found"); }
    { Sim s; s.Run(2, Hands(36, .5f)); s.other = true, s.other_hand = -90; s.grip_rear = .7f; s.Run(.4f, Hands(36, .5f)); s.most_push = 0; s.Run(1, Hands(36, .5f)); Check(s.most_push < .0001f, "somebody else steers: nothing added"); }
    const auto slide = [](Sim& s) { s.feel.amount = 1; s.Run(2, Hands(36, .5f)); s.grip_rear = .85f; s.most_push = 0; s.least = 1; s.Run(.35f, Hands(36, .5f)); return s.most_push; };
    { Sim road, roof, air, dirt; roof.set.roll = 3.1f; air.set.heave = -9.8f; dirt.set.surface = {'D', 'D', 'D', 'D'}; road.set.surface = {'T', 'T', 'T', 'T'};
      const float a = slide(road), b = slide(roof), c = slide(air), d = slide(dirt); std::printf("      a slide: on the road %.3f, on the roof %.3f, in the air %.3f, on dirt %.3f\n", a, b, c, d); Check(a > .03f && b < .0001f && c < .0001f && d < a * .5f, "nothing on the roof and in the air, less on dirt"); }
    { Sim s; s.set.roll = .54f; Check(slide(s) > .03f, "a banked corner (31 degrees) counts"); }
    { Sim s; s.half = .53f; s.v = 12; s.feel.amount = 1; s.Run(4, Hands(40, .5f)); std::printf("      kart, clean corner: push %.3f, rear %.1f deg\n", s.most_push, s.now.rear); Check(s.most_push < .03f, "kart: nothing in a clean corner"); }
    { Sim s; s.waves = true; s.ratio = 12; s.set.model = 1; const auto wave = [](double t, float hand, float speed) { return Hands(40 * std::sin(float(t) * .8f), .5f)(t, hand, speed); }; s.Run(20, wave); const float first = s.feel.Ratio(); s.ratio = 25; s.set.model = 2; s.Run(20, wave); std::printf("      from a car of 12 : 1 (%.1f) to one of 25 : 1: %.1f\n", first, s.feel.Ratio()); Check(std::fabs(first - 12) < 2 && std::fabs(s.feel.Ratio() - 25) < 4, "another car: learned anew"); }
    { for (const float v : {20.f, 30.f}) { Sim s; s.v = v; s.Run(1, Hands(0, .5f)); s.Run(.8f, Hands(v < 25 ? 55 : 28, 2.f)); std::printf("      quick turn-in at %.0f km/h: push up to %.1f Nm, rear %.1f deg\n", v * 3.6f, s.most_push * 25, s.now.rear); } }
    // The computer's steering passes the still hand while the car slides: no pull in between.
    { Sim s; s.Run(3, Hands(36, .5f)); s.other = true; s.other_hand = -90; s.Run(.5f, Hands(36, .5f)); s.grip_rear = .7f; s.most_push = 0; for (int i = 0; i < 60; ++i) { s.other_hand = 120 - 4.f * i; s.Run(.02f, Hands(36, .5f)); } Check(s.most_push < .0001f, "the computer's steering passes the hand: nothing added"); }
    // The slider for smoothing to 0 and up again: no knock from a force long gone.
    { ForceShaper s{ForceSettings{}}; double t = 1; const auto run = [&](double seconds, float force) { float most = 0; for (int i = 0; i < int(seconds * 1000); ++i) { t += .001; if (i % 11 == 0) s.Force(t, force, true); s.Steering(t, 0); most = std::max(most, std::fabs(s.Output(t))); } return most; };
      run(2, .4f); s.settings.smoothing = 0; run(1, .4f); run(2, 0); s.settings.smoothing = .5f; Check(run(.2, 0) < .001f, "smoothing up again: no knock"); }
    // Only fast corners: they say little about the ratio, and it must know that.
    { Sim s; s.v = 45; s.Run(40, [](double t, float hand, float speed) { return Hands(26 * std::sin(float(t) * .9f), .5f)(t, hand, speed); }); std::printf("      fast corners only: ratio %.1f (%.2f sure)\n", s.feel.Ratio(), s.feel.Known()); Check(std::fabs(s.feel.Ratio() - 15) < 2.5f && s.feel.Known() < .3f, "nothing made up at speed"); }
    // Hit from the side with the hands still, before anything is learned: nothing may count as sure. (A recording at Daytona did that.)
    { Sim s; s.Run(4, Hands(0, 2.f)); for (int i = 0; i < 5; ++i) { s.side -= 2.f; s.Run(3, Hands(0, 2.f)); } const float sure = s.feel.Known(); s.least = 1; s.Run(3, Hands(45, .5f)); std::printf("      hit five times: ratio %.1f (%.2f sure), then in a corner least weight %.2f\n", s.feel.Ratio(), sure, s.least); Check(sure < .2f && s.least > .95f, "a hit teaches nothing"); }
    // The same car on dirt first, then on tarmac.
    { Sim s; s.waves = true; s.set.surface = {'D', 'D', 'D', 'D'}; s.Run(15, [](double t, float hand, float speed) { return Hands(60 * std::sin(float(t) * .8f), .5f)(t, hand, speed); }); Check(s.feel.Known() < .05f, "loose ground teaches nothing"); }
    // After a race the game leaves its force on at 0: a wheel turned in the menu must feel nothing of RyGT's damping, and it is back in the next race.
    { ForceShaper s{ForceSettings{}}; double t = 1; const auto run = [&](double seconds, int state) { float most = 0; for (int i = 0; i < int(seconds * 1000); ++i) { t += .001; if (i % 11 == 0) { s.Force(t, 0, true); if (state < 2) s.Car(t, Feel{}, state == 0); } s.Steering(t, 90 * std::sin(float(t) * 6)); const float o = std::fabs(s.Output(t)); if (i > int(seconds * 500)) most = std::max(most, o); } return most; };
      const float race = run(2, 0), pause = run(2, 1), again = run(2, 0), menu = run(2, 2); std::printf("      a wheel swung by hand: race %.3f, pause %.4f, race %.3f, menu without news %.4f\n", race, pause, again, menu); Check(race > .01f && pause < .0001f && again > .01f && menu < .0001f, "no damping in menus"); }
    // Another race with the same car on another road: the ratio stays, what was learned of the tyres goes.
    { Sim s; s.ratio = 21; s.waves = true; const auto wave = [](double t, float hand, float speed) { return Hands(40 * std::sin(float(t) * .8f), .5f)(t, hand, speed); }; s.Run(30, wave); const float first = s.feel.Ratio(); RytyRig::Car none; none.model = s.set.model; none.loading = true; s.feel.Step(s.t + .01, none, 0); const float sure = s.feel.Known(); s.Run(3, wave); std::printf("      next race: ratio %.1f, then %.1f (%.2f sure at the start)\n", first, s.feel.Ratio(), sure); Check(sure == 0 && std::fabs(s.feel.Ratio() - first) < 3, "another race: the ratio stays, the tyres are learned anew"); }
    // A number that is none: it stays in the filters until they start again, then the force is back within a second.
    { ForceSettings f; f.gain = .8f; ForceShaper s{f}; CarFeel c; c.amount = .7f; double t = 1; bool broken = false, clean = true; float last = 0; const float none = std::nanf("");
      for (int i = 0; i < 4000; ++i) { t += .001; if (i % 11 == 0) { s.Force(t, .3f, true); Feel n; if (i > 2000 && i < 2020) n.push = none; s.Car(t, n); } s.Steering(t, 0); float o = s.Output(t); if (!std::isfinite(o)) { broken = true, o = 0, s.Restart(), c.Restart(); } else if (std::fabs(o) > .3f) clean = false; last = o; }
      Check(broken && clean && std::fabs(last - .24f) < .01f && s.settings.gain == .8f && c.amount == .7f, "a number that is none: no force, then all as before"); }
    { Sim s; s.feel.amount = 0; s.Run(3, Hands(60, .5f)); s.grip_rear = .6f; s.Run(1, Hands(60, .5f)); Check(s.most_push == 0 && s.least == 1, "off: nothing changes"); }
    { Sim s; s.feel.amount = 1; s.Run(2, Hands(60, .5f)); s.grip_rear = .4f; s.gas = .4f; s.Run(3, Hands(60, .5f)); std::printf("      worst case: push %.3f, weight %.2f\n", s.most_push, s.least); Check(s.most_push <= .33f && s.least >= .15f, "bounds"); }
    // The rear goes in a corner and the driver only holds on loosely: does the wheel find the way out by itself, and does it settle?
    for (const float speed : {16.f, 25.f, 38.f}) for (const float amount : {0.f, .5f, 1.f}) {
        Sim s; s.feel.amount = amount; s.v = speed; const float want = std::min(75.f, 22500.f / (speed * speed)); s.Run(3, Hands(want, .5f)); s.grip_rear = .72f; s.gas = .1f; s.turns = 0; float body = 0, back = 1e9f, first = -1;
        for (int i = 0; i < 40; ++i) { s.Run(.05f, Hands(want, .06f)); body = std::max(body, std::fabs(std::atan2(s.side, s.v)) * 57.3f); back = std::min(back, s.hand); if (first < 0 && s.hand < want - 10) first = i * .05f; if (i == 12) s.grip_rear = 1; }
        const int swings = s.turns; s.turns = 0; s.Run(3, Hands(0, .06f)); std::printf("      loose hands, %3.0f km/h, amount %.1f: the car turns up to %4.1f deg sideways, the wheel goes from %.0f to %.0f by itself (moves after %.2f s), %d swings, later %d\n", speed * 3.6f, amount, body, want, back, first, swings, s.turns);
        Check(s.turns <= 3, "settles");
    }
    // Hands off after a slide at speed, with the delay of the real chain: taken together it must not swing further than without the effect.
    // (At 160 km/h this car already swings without it; which single case comes out larger there is chance.)
    float all[3]{};
    for (const int late : {2, 3}) for (const float speed : {20.f, 30.f, 38.f, 45.f}) { float swing[3]; int k = 0; for (const float amount : {0.f, .5f, 1.f}) {
        Sim s; s.feel.amount = amount; s.waves = true; s.Run(20, [](double t, float hand, float speed) { return Hands(22 * std::sin(float(t) * .8f), .5f)(t, hand, speed); }); s.waves = false; s.side = s.yaw = s.hand = s.hand_speed = 0; s.v = speed; s.late = late; const float want = std::min(60.f, 20000.f / (speed * speed)); s.Run(2, Hands(want, .5f)); s.grip_rear = .75f; s.Run(.35f, Hands(want, .1f)); s.grip_rear = 1; s.Run(1, Hands(0, 0)); s.swing = 0; s.Run(4, Hands(0, 0)); swing[k++] = s.swing; }
        std::printf("      hands off, %3.0f km/h, %d steps late: after a second the wheel still swings by %.0f / %.0f / %.0f degrees at amount 0 / 0.5 / 1\n", speed * 3.6f, late, swing[0], swing[1], swing[2]); for (int i = 0; i < 3; ++i) all[i] += swing[i]; if (speed < 40) Check(swing[1] <= swing[0] * 1.15f + 3 && swing[2] <= swing[0] * 1.15f + 3, "no more swinging than without"); }
    Check(all[1] <= all[0] * 1.1f && all[2] <= all[0] * 1.1f, "taken together no more swinging than without");
    std::printf(bad ? "%d BAD\n" : "all good\n", bad);
    return bad;
}
