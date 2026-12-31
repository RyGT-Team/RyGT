// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Ryty {

// FEAT-RT-183: the in-game Wheel & FFB window: the wheel's position, the pedals and the force
// feedback live, drawn over the game every frame (ryty_wheel_overlay.cpp). It starts closed; Num *
// shows and hides it, as does the box in the Controllers window (F3).
bool WheelOverlayOpen();
void ToggleWheelOverlay();
void DrawWheelOverlay();

} // namespace Ryty
