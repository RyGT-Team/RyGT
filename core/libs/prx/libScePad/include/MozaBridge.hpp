#ifndef CORE_LIBS_PRX_LIBSCEPAD_MOZABRIDGE_HPP
#define CORE_LIBS_PRX_LIBSCEPAD_MOZABRIDGE_HPP

#include <cstddef>
#include <cstdint>

#include "prx/libScePad/include/WheelInput.hpp"

// FEAT-RT-177: a MOZA wheel's state as GT7 1.73 reads it (GamePadDeviceMoza). Axes are signed: -32768 is a released pedal.
#pragma pack(push, 1)
struct MozaState {
    std::uint64_t time;
    std::uint16_t steering;       // 32768 in the middle, over the rotation the game asked for
    std::int16_t clutchPaddles;   // the game takes the higher of this and `clutch`
    std::int16_t throttle;
    std::int16_t leftPaddle;
    std::int16_t rightPaddle;
    std::int16_t brake;
    std::int16_t handbrake;
    std::int16_t clutch;
    std::uint8_t unknown;
    std::uint8_t buttons[16];     // one bit each; also the H-shifter, see MozaButton
    float angle;                  // degrees, as the wheel stands
    std::uint8_t rest[19];
};
#pragma pack(pop)
static_assert(offsetof(MozaState, steering) == 0x08 && offsetof(MozaState, clutch) == 0x16);
static_assert(offsetof(MozaState, buttons) == 0x19 && offsetof(MozaState, angle) == 0x29);

// The game clears 50 bytes for the state and reads the first 45.
inline constexpr std::size_t MozaStateSize = 0x32;

// `steering` is the wheel's place on the game's scale (Pad::SteeringForGame); the angle is the wheel's own.
inline void FillMozaState(MozaState& out, const WheelState& wheel, int steering, int rotation) {
    MozaState state{};
    const auto pedal = [](std::uint16_t value) { return static_cast<std::int16_t>(static_cast<int>(value) - 32768); };
    const auto press = [&state](int button) { state.buttons[button / 8] |= static_cast<std::uint8_t>(1 << (button % 8)); };
    state.steering = static_cast<std::uint16_t>(steering < -32768 ? 0 : steering > 32767 ? 65535 : steering + 32768);
    state.clutchPaddles = state.leftPaddle = state.rightPaddle = -32768;
    state.throttle = pedal(wheel.throttle);
    state.brake = pedal(wheel.brake);
    state.clutch = pedal(wheel.clutch);
    state.handbrake = pedal(wheel.handbrake);
    state.angle = static_cast<float>(wheel.steering) / 65536.0f * static_cast<float>(rotation);
    // The pad's buttons, and the ones GT7 takes a MOZA wheel's for. 58 and 59 are the paddles, which it also reads as R1 and L1.
    constexpr struct { std::uint32_t pad; int moza; } Buttons[] = {
        {0x0010, 0}, {0x0040, 1}, {0x0080, 2}, {0x0020, 3},     // up, down, left, right
        {0x4000, 4}, {0x2000, 5}, {0x1000, 6}, {0x8000, 7},     // cross, circle, triangle, square
        {0x0400, 8}, {0x0800, 9}, {0x0100, 10}, {0x0200, 11},   // L1, R1, L2, R2
        {0x0002, 12}, {0x0004, 13}, {0x0008, 15},               // L3, R3, Options
    };
    for (const auto& button : Buttons) {
        if ((wheel.buttons & button.pad) != 0) press(button.moza);
    }
    // The H-shifter: 50 is reverse, 51 to 57 are first to seventh. The game reads exactly one, so the lowest held gear counts.
    if ((wheel.gear & Pad::GearRMask) != 0) {
        press(50);
    } else {
        for (int gear = 0; gear < 7; ++gear) {
            if ((wheel.gear >> gear & 1) == 0) continue;
            press(51 + gear);
            break;
        }
    }
    auto* const to = reinterpret_cast<std::uint8_t*>(&out);
    const auto* const from = reinterpret_cast<const std::uint8_t*>(&state);
    for (std::size_t i = 0; i < MozaStateSize; ++i) to[i] = from[i];
}

#endif
