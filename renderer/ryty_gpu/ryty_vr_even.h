// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#ifdef RYGT_VR_DEV

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "common/types.h"
#include "ryty_gpu/native/safe_page_snapshot.h"
#include "ryty_gpu/ryty_vr_hud_log.h"
#include "ryty_gpu/ryty_vr_hud_steady.h"

/// DIAG-GT7-958 (RYGT_TEST_EVEN=1, development builds, GT7 1.73): does everything in a 90 Hz race move with each of its steps, or some of it
/// only with the clock's 60 ticks (move, move, stand still)? It only watches: no hook of its own, and every read may fail.
///
/// Each step the race writes one snapshot of every car and of the camera (ryty_vr_hud_steady.h), and the pictures show those. Here the
/// snapshots of the step before the last one are read, which are whole and not yet written over, and compared with the step before them.
///
/// Every 450 steps a line "[even]". For each thing: its mean way in a step; by how much a step's way is off the mean of the two beside it;
/// the share of steps with less than half of that mean, and with no way at all; and the mean way of every third step, for the three
/// possible beginnings, in % of the mean. Even: "100 100 100" and 0 % under half. With the ticks: "150 150 0" in some order and 33 %.
/// What follows the road or the driver (suspension, hands) is never even from step to step: there only the last three numbers count.
namespace Vulkan::RytyVr::Even {

using HudLog::Read;
using HudLog::V3;
using Turn = std::array<float, 4>;

constexpr u64 kNever = ~u64{0} - 8;
constexpr size_t kCars = 64;
constexpr double kMoves = 0.05; // m a step: slower ones are not counted
constexpr double kJump = 3.0;   // m a step: put somewhere else

// GTRender::AsyncCarRenderer: which slots of its ring are written (a bit each), the ring; in a snapshot the driver's bones and the wheels,
// each with a turn first and a place at +0x10. The wheels are where 0x225cf00 points to; the bones where a replay's frame has them.
constexpr u64 kRendererTable = 0x5839270, kWritten = 0x1800, kRing = 0x1810;
constexpr size_t kMore = 0x118, kBones = 0x1c0, kBoneSize = 0x20, kBoneCount = 28, kWheels = 0x12a0, kWheelSize = 0xd0;

inline bool Wanted() {
    static const bool on = [] {
        const char* const env = std::getenv("RYGT_TEST_EVEN");
        return env && env[0] == '1';
    }();
    return on;
}

/// The angle between two turns, rad; exactly 0 for the same one.
inline double Angle(const Turn& a, const Turn& b) {
    const double ax = a[0], ay = a[1], az = a[2], aw = a[3], bx = b[0], by = b[1], bz = b[2], bw = b[3];
    const V3 v{aw * bx - bw * ax - (ay * bz - az * by), aw * by - bw * ay - (az * bx - ax * bz), aw * bz - bw * az - (ax * by - ay * bx)};
    return 2 * std::atan2(v.Length(), std::abs(aw * bw + ax * bx + ay * by + az * bz));
}

/// The last ways of one thing.
struct Chain {
    u64 step = kNever;
    u32 have = 0;
    double one = 0, two = 0; ///< the last, and the one before it
};
struct Tally {
    u32 steps = 0, still = 0, inner = 0, low = 0;
    double sum = 0, off = 0;
    std::array<double, 3> by{};
    std::array<u32, 3> count{};
    std::array<float, 9> last{};

    /// 1: the way before this one was less than half of what lies beside it; 0: it was not; -1: not known. `counts`: else only noted.
    int Take(Chain& c, u64 step, double way, bool counts) {
        if (c.step + 1 != step) c.have = 0;
        int under = -1;
        if (counts) {
            if (const double beside = (c.two + way) / 2; c.have >= 2 && beside > 0) {
                under = c.one < beside / 2 ? 1 : 0;
                ++inner, low += u32(under), off += std::abs(c.one - beside) / beside;
            }
            ++steps, sum += way, still += way == 0;
            by[step % 3] += way, ++count[step % 3];
            std::shift_left(last.begin(), last.end(), 1);
            last.back() = float(way);
        }
        c = {step, std::min(c.have + 1, 2u), way, c.one};
        return under;
    }
};

struct Place {
    Turn turn{};
    V3 at;
};
struct Car {
    u64 object = 0, step = kNever;
    Place place;
    Chain chain;
    u32 inner = 0, low = 0;
};
struct Written { ///< what the race was told to write with a step
    u64 step = kNever;
    s32 car = -1, camera = -1;
    int steps = 0;
};
enum What { Eye, EyeTurn, Own, InCar, Wheel, Travel, Hands, Others, Count };
struct State {
    u64 race = 0, eye_object = 0, eye_step = kNever, parts_object = 0, parts_step = kNever, in_car_step = kNever;
    std::array<Written, 8> written{};
    Place eye;
    V3 in_car;
    std::array<Car, kCars> cars{};
    std::array<Turn, 4> wheel_turns{};
    std::array<V3, 4> wheel_places{};
    std::array<Turn, kBoneCount> bones{};
    std::array<Chain, Count> chains{};
    std::array<Tally, Count> tallies{};
    u32 looked = 0, unread = 0, most_cars = 0;
};

inline V3 Vector(const u8* at) {
    std::array<float, 3> v;
    std::memcpy(v.data(), at, sizeof(v));
    return {v[0], v[1], v[2]};
}

inline void Tell(State& s) {
    static constexpr struct {
        const char* name;
        const char* unit;
        double scale;
    } kinds[Count]{{"camera", "cm", 100},          {"camera's turn", "mrad", 1000}, {"own car", "cm", 100},         {"camera in the car", "mm", 1000},
                   {"wheel's spin", "mrad", 1000}, {"wheels' travel", "mm", 1000},  {"driver's hands", "mrad", 1000}, {"other cars", "cm", 100}};
    std::array<char, 3600> text;
    size_t used = 0;
    HudLog::Add(text, used, "%u steps looked at, %u not readable, %u cars", s.looked, s.unread, s.most_cars);
    for (size_t i = 0; i < Count; ++i) {
        const Tally& t = s.tallies[i];
        if (t.steps == 0) continue;
        const double mean = t.sum / t.steps, whole = mean > 0 ? 100 / mean : 0.0, inner = std::max(t.inner, 1u);
        const auto third = [&](size_t n) { return t.count[n] ? t.by[n] / t.count[n] * whole : 0.0; };
        HudLog::Add(text, used, " | %s: %.3f %s a step (%u), off its neighbours %.1f %%, under half %.1f %%, none %.1f %%, by threes %.0f %.0f %.0f, last", kinds[i].name,
                    mean * kinds[i].scale, kinds[i].unit, t.steps, t.off / inner * 100, t.low / inner * 100, 100.0 * t.still / t.steps, third(0), third(1), third(2));
        for (const float way : t.last) HudLog::Add(text, used, " %.2f", way * kinds[i].scale);
    }
    double worst = 0;
    for (Car& car : s.cars) {
        if (car.inner >= 100) worst = std::max(worst, 100.0 * car.low / car.inner);
        car.inner = car.low = 0;
    }
    HudLog::Add(text, used, " | the worst single car: under half %.1f %%", worst);
    std::fprintf(stderr, "[even] %s\n", text.data());
    std::fflush(stderr);
    s.tallies = {};
    s.looked = s.unread = s.most_cars = 0;
}

/// The race is about to make a step, after HudSteady::NoteStep, on the same thread. `game`: where the game's address 0 is.
inline void Step(const u8* race_at, int steps, const u8* game) {
    if (!Wanted() || !HudSteady::g_steps_on) return; // that one is on with 1.73 only
    static State s;
    const u64 race = reinterpret_cast<u64>(race_at);
    if (s.race != race || !RytyGt7RaceOnTrack()) {
        s = {};
        s.race = race;
        return;
    }
    const u64 now = HudSteady::g_steps.count.load(std::memory_order_relaxed);
    Written& next = s.written[now % s.written.size()];
    next.step = now, next.steps = steps;
    std::memcpy(&next.car, race_at + 0x148, 4), std::memcpy(&next.camera, race_at + 0x1d8, 4); // as NoteStep
    if (now < 3) return;
    const u64 step = now - 2;
    const Written old = s.written[step % s.written.size()];
    if (old.step != step || old.steps != 1 || old.car < 0 || old.car >= 5 || old.camera < 0 || old.camera >= 5 ||
        HudSteady::g_steps.car[size_t(old.car)].load(std::memory_order_relaxed) != step ||
        HudSteady::g_steps.camera[size_t(old.camera)].load(std::memory_order_relaxed) != step) {
        return; // several steps at once, none, or written over: the chains begin anew by themselves
    }
    ++s.looked;

    // The camera.
    u64 holder = 0;
    int set = -1;
    std::array<u8, 0x20> seen;
    const u64 camera = Read(race + 0x9ae18, holder) && holder ? HudLog::FindCamera(holder, set) : 0;
    if (!camera || !Read(camera - HudSteady::kCameraRing + u64(old.camera) * HudSteady::kCameraStride, seen)) {
        ++s.unread;
        return;
    }
    Place eye;
    std::memcpy(eye.turn.data(), seen.data(), 16);
    eye.at = Vector(&seen[0x10]);

    // The cars, as the picture's tick goes through them (0x1d03fc0 to 0x1d04099). The lists are the game's and may change meanwhile.
    u64 scene = 0, list = 0;
    s32 which = -1;
    std::array<u64, 2> ends{};
    std::array<u64, kCars * 3> items{};
    if (!Read(race + 0x9c5e8, scene) || !Read(scene + 0x180e0, list) || !Read(list + 0x118, which) || which < 0 || which > 2 ||
        !Read(list + 0xb8 + u64(which) * 0x20, ends) || ends[0] < 0x10000 || ends[1] <= ends[0] || ends[1] - ends[0] > sizeof(items) ||
        (ends[1] - ends[0]) % 0x18 != 0 || !Native::CopyPageWithoutFault(items.data(), reinterpret_cast<const void*>(ends[0]), size_t(ends[1] - ends[0]))) {
        ++s.unread;
        return;
    }
    struct Found {
        u64 object = 0;
        Place place;
    };
    std::array<Found, kCars> found{};
    size_t count = 0, own = kCars;
    double nearest = 4.0; // m: the driver sits in the player's car
    const u64 table_wanted = reinterpret_cast<u64>(game) + kRendererTable;
    for (size_t i = 0; i < size_t(ends[1] - ends[0]) / 0x18; ++i) {
        const u64 object = items[i * 3];
        u64 table = 0;
        u32 written = 0;
        std::array<u8, 0x130> body;
        if (!object || !Read(object, table) || table != table_wanted || !Read(object + kWritten, written) || !(written >> old.car & 1) ||
            !Read(object + kRing + u64(old.car) * HudSteady::kCarStride, body)) {
            continue;
        }
        Found& one = found[count];
        one.object = object;
        std::memcpy(one.place.turn.data(), body.data(), 16);
        one.place.at = Vector(&body[0x10]) + Vector(&body[kMore]); // as 0x2243510
        if (const double away = (one.place.at - eye.at).Length(); away < nearest) nearest = away, own = count;
        ++count;
    }
    s.most_cars = std::max(s.most_cars, u32(count));

    bool moving = false;
    for (size_t i = 0; i < count; ++i) {
        const Found& one = found[i];
        Car* car = nullptr;
        for (Car& known : s.cars) {
            if (known.object == one.object) {
                car = &known;
                break;
            }
            if (!car && (known.object == 0 || known.step + 900 < step)) car = &known; // free, or long gone
        }
        if (!car) continue;
        if (car->object != one.object) *car = {.object = one.object};
        if (car->step + 1 == step) {
            const double way = (one.place.at - car->place.at).Length();
            if (way < kJump) {
                // One that stands still for a step only is still under way.
                const bool counts = std::max({way, car->chain.one, car->chain.two}) > kMoves;
                if (i == own) moving = counts;
                const int under = s.tallies[i == own ? Own : Others].Take(car->chain, step, way, counts);
                if (under >= 0 && i != own) ++car->inner, car->low += u32(under);
            }
        }
        car->step = step, car->place = one.place;
    }

    const auto take = [&](What what, double way) { s.tallies[what].Take(s.chains[what], step, way, moving); };
    if (s.eye_object == camera && s.eye_step + 1 == step) {
        if (const double way = (eye.at - s.eye.at).Length(); way < kJump) take(Eye, way), take(EyeTurn, Angle(s.eye.turn, eye.turn));
    }
    const bool same_eye = s.eye_object == camera;
    s.eye_object = camera, s.eye_step = step, s.eye = eye;

    if (own < count) {
        const Found& mine = found[own];
        const std::array<double, 4> turn{mine.place.turn[0], mine.place.turn[1], mine.place.turn[2], mine.place.turn[3]};
        const V3 in_car = HudLog::Into(turn, eye.at - mine.place.at);
        if (same_eye && s.parts_object == mine.object && s.in_car_step + 1 == step) take(InCar, (in_car - s.in_car).Length());
        s.in_car = in_car, s.in_car_step = step;

        std::array<u8, HudSteady::kCarStride> all;
        if (Read(mine.object + kRing + u64(old.car) * HudSteady::kCarStride, all)) {
            std::array<Turn, 4> wheel_turns;
            std::array<V3, 4> wheel_places;
            std::array<Turn, kBoneCount> bones;
            for (size_t n = 0; n < wheel_turns.size(); ++n) {
                const u8* const wheel = &all[kWheels + n * kWheelSize];
                std::memcpy(wheel_turns[n].data(), wheel, 16);
                const V3 at = Vector(wheel + 0x10); // in the car's axes, or in the world's: then taken into the car's
                wheel_places[n] = at.Length() < 4.0 ? at : HudLog::Into(turn, at - mine.place.at);
            }
            for (size_t n = 0; n < bones.size(); ++n) std::memcpy(bones[n].data(), &all[kBones + n * kBoneSize], 16);
            if (s.parts_object == mine.object && s.parts_step + 1 == step) {
                double travel = 0, hands = 0;
                for (size_t n = 0; n < wheel_places.size(); ++n) travel += (wheel_places[n] - s.wheel_places[n]).Length() / double(wheel_places.size());
                for (size_t n = 0; n < bones.size(); ++n) hands += Angle(s.bones[n], bones[n]);
                take(Wheel, Angle(s.wheel_turns[0], wheel_turns[0])), take(Travel, travel), take(Hands, hands);
            }
            s.wheel_turns = wheel_turns, s.wheel_places = wheel_places, s.bones = bones, s.parts_step = step;
        }
        s.parts_object = mine.object;
    }
    if (s.looked >= 450) Tell(s);
}

} // namespace Vulkan::RytyVr::Even

#endif
