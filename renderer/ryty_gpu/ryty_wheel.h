// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"

namespace RytyWheel {

void Start(u8* exe_base); ///< FEAT-GT7-450: once, when the game's patches are applied
void CarData(const u8* packet, double seconds); ///< FEAT-GT7-1101: the game's Simulator Interface packet (ryty_rig_core.h), after each of its steps

// FEAT-RT-183: live wheel and force feedback numbers for the in-game Wheel & FFB window
// (ryty_wheel_overlay.cpp). PadTelemetry mirrors libScePad's WheelTelemetry (PadState.hpp):
// keep both the same, field for field.
struct PadTelemetry {
    int connected;           // 1: a wheel is connected
    int steering;            // raw wheel reading, -32768..32767 over the configured rotation
    int steeringGame;        // as the game is given it (car lock applied)
    int rotation;            // configured degrees lock to lock
    int gameRange;           // degrees the game set for this car, 0 = none
    int throttle, brake, clutch, handbrake; // 0..65535
    int gear;                // H-shifter bit mask, 0 = neutral
    int buttons;
    int vendor, product;
    int moza, fanatec, t300; // which driver path plays the wheel
    int ffbGain, ffbDamping, ffbDetail, ffbVibration;
    // GT7 1.73's own MOZA driver (MozaBridge.cpp)
    int mozaPaused;          // 1: Moza_FfDevicePause until Moza_FfDeviceContinue
    float mozaStrength;      // 0..1 (Moza_FfSetDeviceGain)
    int constantPlaying;
    float constantForce;     // -1..1 the game asks for, after its strength
    int waveShape;           // -1: none; 0 square, 1 sine, 2 triangle, 3/4 sawtooth up/down
    float waveSize, waveOffset; // after gain and strength
    int wavePeriod;          // ms
    int wavePlaying;
    int conditionCount;
    int conditionType[8];    // 0 spring, 1 damper, 2 inertia, 3 friction
    float conditionOffset[8];
    float conditionPositive[8];
    float conditionNegative[8];
    float conditionPositiveSaturation[8];
    float conditionNegativeSaturation[8];
    float conditionDeadBand[8];
    int streamFrequency;     // Hz, 0 = off
    float streamScale;       // Moza_FfSetHighFreqForceScaleFactor
    float streamRawPeak;     // last chunk's raw peak (before FfbVibration)
    float streamOutPeak;     // last chunk's peak sent to the wheel
    // What goes to the wheel through WheelInput (WheelForces)
    int forcesActive;
    int forceConstant;       // -32767..32767
    int forceSpring, forceDamper, forceFriction; // 0..32767
    // What is set on the wheel's haptic (WheelInput): after FfbGain, detail and damping.
    int playedActive;
    int playedConstant;      // -32767..32767
    int playedSpring, playedDamper, playedFriction; // 0..32767
};
static_assert(sizeof(PadTelemetry) == 400);

// The smooth force the renderer plays (the Play thread, when smoothing is on): -1..1.
struct OutputTelemetry {
    bool playing = false;   ///< the thread is running
    float shaper = 0.0f;    ///< the smoothed game force, after FfbGain and damping
    float wave = 0.0f;      ///< the wave played on top (after its gain)
    float vibration = 0.0f; ///< the vibration sample played on top
    float force = 0.0f;     ///< all of them together, as set on the wheel
    int magnitude = 0;      ///< the same in DirectInput's -10000..10000
    bool gamePlaying = false; ///< the game plays a constant force (smooth path: MOZA or Fanatec)
    float gameForce = 0.0f;   ///< that force, -1..1 before FfbGain
    // The settings the renderer read from ryty-wheel.ini (smoothing is only used here).
    int gainPercent = 100;
    int dampingPercent = 10;
    int detailPercent = 0;
    int smoothingPercent = 50;
};

/// FEAT-RT-183: libScePad's WheelTelemetry; false until the library is loaded and has the export.
bool ReadPadTelemetry(PadTelemetry& out);
/// FEAT-RT-183: what the Play thread last set on the wheel.
OutputTelemetry Output();

} // namespace RytyWheel
