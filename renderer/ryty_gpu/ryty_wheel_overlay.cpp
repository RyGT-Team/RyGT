// FEAT-RT-178: the in-game Wheel & FFB window (ryty_wheel_overlay.h): the steering wheel's
// position, the pedals, and the force feedback live, in a small card in the window's top right
// corner, over the game. It shows what the game asks the wheel for (constant force, wave,
// spring, damper, inertia, friction and the vibration stream) and what goes to the wheel (the
// renderer's smooth force, wave and vibration, and WheelInput's forces).
//
// The numbers come from libScePad (PadWheelTelemetry, NID E1A7Zf0tCCc) and from the renderer's
// Play thread (ryty_wheel.cpp). Nothing here touches the wheel.

#include "ryty_gpu/ryty_wheel_overlay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>

#include <imgui.h>

#include "ryty_gpu/ryty_wheel.h"

namespace Ryty {
namespace {

std::atomic<bool> g_open{false};
std::atomic<bool> g_toggled{false};   // the player has shown or hidden it
std::atomic<bool> g_shown_once{false}; // it has opened by itself once

ImU32 Col(int r, int g, int b, float alpha = 1.0f) {
    return IM_COL32(r, g, b, static_cast<int>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f));
}
ImVec4 Rgbf(int r, int g, int b, float alpha = 1.0f) {
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, alpha);
}

ImU32 kText = 0; // set from the style's text colour in DrawWheelOverlay

constexpr int kScope = 96; // samples of the scope (one a frame)

// A pedal bar: label, bar and percent, on one row of the card's width.
void BarRow(ImDrawList* dl, float s, float width, const char* label, float amount, ImU32 colour) {
    amount = std::clamp(amount, 0.0f, 1.0f);
    const float row = 15.0f * s;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    dl->AddText({at.x, at.y + 1.0f * s}, kText, label);
    const float left = at.x + 56.0f * s;
    const float right = at.x + width - 42.0f * s;
    const float top = at.y + 2.0f * s, bottom = at.y + row - 1.0f * s;
    dl->AddRectFilled({left, top}, {right, bottom}, Col(45, 45, 48));
    if (amount > 0.0f) {
        dl->AddRectFilled({left, top}, {left + (right - left) * amount, bottom}, colour);
    }
    dl->AddRect({left, top}, {right, bottom}, Col(80, 80, 86));
    char text[16];
    std::snprintf(text, sizeof(text), "%3.0f%%", amount * 100.0f);
    const ImVec2 size = ImGui::CalcTextSize(text);
    dl->AddText({at.x + width - size.x, at.y + 1.0f * s}, kText, text);
    ImGui::Dummy({width, row});
}

// The force played on the wheel: -1..1 from the middle to the left or the right.
void ForceBar(ImDrawList* dl, float s, float width, float value, ImU32 colour) {
    value = std::clamp(value, -1.0f, 1.0f);
    const float row = 18.0f * s;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float left = at.x, right = at.x + width;
    const float top = at.y + 2.0f * s, bottom = at.y + row - 2.0f * s;
    const float middle = (left + right) * 0.5f;
    dl->AddRectFilled({left, top}, {right, bottom}, Col(45, 45, 48));
    const float end = middle + value * (right - left) * 0.5f;
    if (value != 0.0f) {
        dl->AddRectFilled({std::min(middle, end), top}, {std::max(middle, end), bottom}, colour);
    }
    dl->AddLine({middle, top}, {middle, bottom}, Col(150, 150, 158), std::max(1.0f, 1.0f * s));
    dl->AddRect({left, top}, {right, bottom}, Col(80, 80, 86));
    ImGui::Dummy({width, row});
}

// The last two seconds of force and vibration, -100% at the top and +100% at the bottom is not
// needed: the zero line is the middle, the ends are full force either way.
void Scope(ImDrawList* dl, float s, float width, const std::array<float, kScope>& force,
           const std::array<float, kScope>& vibration, int head) {
    const float height = 42.0f * s;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(at, {at.x + width, at.y + height}, Col(16, 17, 20));
    dl->AddLine({at.x, at.y + height * 0.5f}, {at.x + width, at.y + height * 0.5f}, Col(60, 60, 66),
                std::max(1.0f, s));
    dl->AddRect(at, {at.x + width, at.y + height}, Col(70, 70, 76));
    const auto line = [&](const std::array<float, kScope>& values, ImU32 colour, float thickness) {
        std::array<ImVec2, kScope> points{};
        for (int i = 0; i < kScope; ++i) {
            const float v = std::clamp(values[(head + i) % kScope], -1.0f, 1.0f);
            points[i] = {at.x + width * (static_cast<float>(i) + 0.5f) / kScope,
                         at.y + height * 0.5f - v * height * 0.44f};
        }
        dl->AddPolyline(points.data(), kScope, colour, 0, thickness);
    };
    line(vibration, Col(255, 170, 70), std::max(1.0f, 1.2f * s));
    line(force, Col(240, 240, 240), std::max(1.0f, 1.6f * s));
    ImGui::Dummy({width, height});
}

} // namespace

bool WheelOverlayOpen() {
    return g_open.load(std::memory_order_relaxed);
}

void ToggleWheelOverlay() {
    g_toggled.store(true, std::memory_order_relaxed);
    g_open.store(!g_open.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

void DrawWheelOverlay() {
    RytyWheel::PadTelemetry pad{};
    const bool havePad = RytyWheel::ReadPadTelemetry(pad);
    const bool connected = havePad && pad.connected != 0;
    // The first wheel that connects opens the window by itself, once. After the player has
    // shown or hidden it (F1, or the box in the Controllers window), it stays as they left it.
    if (!g_shown_once.load(std::memory_order_relaxed) && connected) {
        g_shown_once.store(true, std::memory_order_relaxed);
        if (!g_toggled.load(std::memory_order_relaxed)) {
            g_open.store(true, std::memory_order_relaxed);
        }
    }
    if (!g_open.load(std::memory_order_relaxed)) {
        return;
    }

    const RytyWheel::OutputTelemetry out = RytyWheel::Output();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float s = std::clamp(viewport->Size.y / 1080.0f, 0.75f, 2.4f);
    const float text_px = 14.0f * s;
    const float global = ImGui::GetFontSize() / std::max(1.0f, ImGui::GetStyle().FontSizeBase);
    ImGui::PushFont(nullptr, text_px / std::max(0.01f, global));

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {14.0f * s, 10.0f * s});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {4.0f * s, 4.0f * s});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 7.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    constexpr int kStyleVars = 4;
    ImGui::PushStyleColor(ImGuiCol_WindowBg, Rgbf(24, 24, 27));
    ImGui::PushStyleColor(ImGuiCol_Border, Rgbf(70, 70, 74));
    ImGui::PushStyleColor(ImGuiCol_Text, Rgbf(230, 230, 230));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, Rgbf(150, 150, 150));
    constexpr int kStyleColors = 4;

    ImGui::SetNextWindowPos({viewport->Pos.x + viewport->Size.x - 14.0f * s,
                             viewport->Pos.y + 14.0f * s},
                            ImGuiCond_Always, {1.0f, 0.0f});
    ImGui::SetNextWindowBgAlpha(0.86f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin("Wheel & FFB##ryGT", nullptr, flags)) {
        const float width = 348.0f * s;
        kText = ImGui::GetColorU32(ImGuiCol_Text);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImGui::Dummy({width, 0.0f});

        // Heading and which driver path plays the wheel.
        const char* status = !havePad ? "no telemetry" : !connected ? "no wheel"
                             : pad.moza  ? "MOZA"
                             : pad.t300  ? "T300RS"
                             : pad.fanatec ? "Fanatec"
                                          : "wheel";
        ImGui::TextColored(Rgbf(240, 96, 96), "WHEEL & FFB");
        const ImVec2 status_size = ImGui::CalcTextSize(status);
        ImGui::SameLine(width - status_size.x);
        if (connected) {
            ImGui::TextUnformatted(status);
        } else {
            ImGui::TextDisabled("%s", status);
        }

        // The steering wheel and its numbers.
        const float wheel_size = 74.0f * s;
        const ImVec2 wheel_at = ImGui::GetCursorScreenPos();
        const ImVec2 centre{wheel_at.x + wheel_size * 0.5f, wheel_at.y + wheel_size * 0.5f};
        const float radius = wheel_size * 0.38f;
        const int rotation = pad.rotation > 0 ? pad.rotation : 900;
        const float angle = std::clamp(static_cast<float>(pad.steering) / 65536.0f *
                                           static_cast<float>(rotation),
                                       -180.0f, 180.0f);
        const float dim = connected ? 1.0f : 0.45f;
        dl->AddCircleFilled(centre, radius, Col(30, 30, 34, 0.85f * dim), 48);
        dl->AddCircle(centre, radius, Col(120, 120, 130, dim), 48, std::max(1.0f, 2.0f * s));
        const float rad = angle * 3.14159265f / 180.0f;
        for (int spoke = 0; spoke < 3; ++spoke) {
            const float a = rad + static_cast<float>(spoke) * (6.2831853f / 3.0f);
            const ImVec2 dir{std::sin(a), -std::cos(a)};
            dl->AddLine({centre.x + dir.x * radius * 0.22f, centre.y + dir.y * radius * 0.22f},
                        {centre.x + dir.x * radius * 0.92f, centre.y + dir.y * radius * 0.92f},
                        Col(140, 140, 150, dim), std::max(2.0f, 3.0f * s));
        }
        dl->AddCircleFilled(centre, radius * 0.16f, Col(70, 70, 78, dim), 16);
        {
            const ImVec2 dir{std::sin(rad), -std::cos(rad)};
            dl->AddLine({centre.x + dir.x * radius * 0.74f, centre.y + dir.y * radius * 0.74f},
                        {centre.x + dir.x * radius * 1.16f, centre.y + dir.y * radius * 1.16f},
                        Col(240, 96, 96, dim), std::max(2.0f, 3.0f * s));
        }
        ImGui::Dummy({wheel_size, wheel_size});
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::Text("%+.0f deg", angle);
        if (pad.gameRange > 0) {
            ImGui::TextDisabled("Lock %d deg, car %d deg", rotation, pad.gameRange);
        } else {
            ImGui::TextDisabled("Lock %d deg", rotation);
        }
        ImGui::TextDisabled("Game steering %+.0f%%", static_cast<float>(pad.steeringGame) / 327.68f);
        ImGui::EndGroup();

        // Pedals.
        BarRow(dl, s, width, "Throttle", static_cast<float>(pad.throttle) / 65535.0f, Col(80, 190, 100));
        BarRow(dl, s, width, "Brake", static_cast<float>(pad.brake) / 65535.0f, Col(220, 72, 72));
        BarRow(dl, s, width, "Clutch", static_cast<float>(pad.clutch) / 65535.0f, Col(90, 140, 220));
        BarRow(dl, s, width, "Handbrake", static_cast<float>(pad.handbrake) / 65535.0f, Col(235, 160, 50));

        ImGui::Separator();
        ImGui::TextColored(Rgbf(240, 96, 96), "FFB");

        // What the wheel plays: the renderer's smooth force when it runs (MOZA, Fanatec), else
        // the force on WheelInput's haptic (after FfbGain, detail and damping).
        const bool smooth = out.playing;
        const float played = smooth ? out.force
                             : pad.playedActive ? static_cast<float>(pad.playedConstant) / 32767.0f
                                                : static_cast<float>(pad.forceConstant) / 32767.0f;
        ForceBar(dl, s, width, played, smooth ? Col(206, 40, 52) : Col(120, 120, 128));
        if (smooth) {
            ImGui::Text("Output %+.0f%%  (shaper %+.0f%%, wave %+.0f%%, vib %+.0f%%)", played * 100.0f,
                        out.shaper * 100.0f, out.wave * 100.0f, out.vibration * 100.0f);
        } else if (pad.playedActive) {
            ImGui::Text("Output %+.0f%%  (libScePad force)", played * 100.0f);
        } else {
            ImGui::TextDisabled("Output %+.0f%%  (no force)", played * 100.0f);
        }

        // The constant force the game asks for: from the smooth path, else from libScePad's
        // reports of any wheel.
        const bool game_plays = smooth ? out.gamePlaying : pad.forcesActive != 0;
        const float game_force = smooth ? out.gameForce : static_cast<float>(pad.forceConstant) / 32767.0f;
        if (pad.moza) {
            if (game_plays) {
                ImGui::Text("Game const %+.0f%%  (strength %.0f%%)", game_force * 100.0f,
                            pad.mozaStrength * 100.0f);
            } else {
                ImGui::TextDisabled("Game const off  (strength %.0f%%)", pad.mozaStrength * 100.0f);
            }
        } else if (game_plays) {
            ImGui::Text("Game const %+.0f%%", game_force * 100.0f);
        } else {
            ImGui::TextDisabled("Game const off");
        }

        // GT7's own MOZA driver: the wave it plays, and its vibration stream.
        if (pad.moza) {
            static const char* const kShapes[] = {"square", "sine", "triangle", "saw up", "saw down"};
            if (pad.wavePlaying && pad.waveShape >= 0 && pad.waveShape < 5) {
                ImGui::TextDisabled("Wave %s, size %.0f%%, offset %+.0f%%, %d ms",
                                    kShapes[pad.waveShape], pad.waveSize * 100.0f,
                                    pad.waveOffset * 100.0f, pad.wavePeriod);
            } else {
                ImGui::TextDisabled("Wave off");
            }
        }
        if (pad.moza || pad.streamFrequency > 0) {
            if (pad.streamFrequency > 0) {
                ImGui::Text("Vibration %d Hz  scale %.2f  raw %.0f%%  out %.0f%%", pad.streamFrequency,
                            pad.streamScale, pad.streamRawPeak * 100.0f, pad.streamOutPeak * 100.0f);
            } else {
                ImGui::TextDisabled("Vibration off");
            }
        }

        // The forces the game asks for: spring, damper, friction on any wheel; GT7's MOZA
        // driver adds inertia, after its strength.
        float effects[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (int i = 0; i < std::min(pad.conditionCount, 8); ++i) {
            const int type = std::clamp(pad.conditionType[i], 0, 3);
            const float coefficient = std::max(std::fabs(pad.conditionPositive[i]),
                                               std::fabs(pad.conditionNegative[i]));
            effects[type] = std::max(effects[type], coefficient);
        }
        if (pad.moza && pad.conditionCount > 0) {
            ImGui::TextDisabled("Game effects: spring %.0f%%, damper %.0f%%, inertia %.0f%%, friction %.0f%%",
                                effects[0] * 100.0f, effects[1] * 100.0f, effects[2] * 100.0f,
                                effects[3] * 100.0f);
        } else if (pad.forcesActive) {
            ImGui::TextDisabled("Effects: spring %.0f%%, damper %.0f%%, friction %.0f%%",
                                static_cast<float>(pad.forceSpring) / 327.67f,
                                static_cast<float>(pad.forceDamper) / 327.67f,
                                static_cast<float>(pad.forceFriction) / 327.67f);
        } else {
            ImGui::TextDisabled("Effects off");
        }

        // What is set on the wheel's haptic: after FfbGain, road detail and damping.
        const float shown_spring = pad.playedActive ? static_cast<float>(pad.playedSpring) / 327.67f
                                                    : static_cast<float>(pad.forceSpring) / 327.67f;
        const float shown_damper = pad.playedActive ? static_cast<float>(pad.playedDamper) / 327.67f
                                                    : static_cast<float>(pad.forceDamper) / 327.67f;
        const float shown_friction = pad.playedActive ? static_cast<float>(pad.playedFriction) / 327.67f
                                                      : static_cast<float>(pad.forceFriction) / 327.67f;
        if (pad.playedActive || pad.forcesActive || smooth) {
            ImGui::TextDisabled("Wheel gets: const %+.0f%%, spring %.0f%%, damper %.0f%%, friction %.0f%%",
                                played * 100.0f, shown_spring * 100.0f, shown_damper * 100.0f,
                                shown_friction * 100.0f);
        } else {
            ImGui::TextDisabled("Wheel gets: none");
        }

        // The last two seconds of the played force (white) and its vibration (orange).
        static std::array<float, kScope> trace_force{};
        static std::array<float, kScope> trace_vibration{};
        static int trace_head = 0;
        trace_force[trace_head] = played;
        trace_vibration[trace_head] = smooth ? out.vibration : 0.0f;
        trace_head = (trace_head + 1) % kScope;
        Scope(dl, s, width, trace_force, trace_vibration, trace_head);

        // The settings the wheel plays with.
        ImGui::TextDisabled("Gain %d%%  Damp %d%%  Detail %d%%  Smooth %d%%  Vib %d%%", out.gainPercent,
                            out.dampingPercent, out.detailPercent, out.smoothingPercent, pad.ffbVibration);

        ImGui::Separator();
        if (pad.mozaPaused) {
            ImGui::TextColored(Rgbf(255, 120, 110), "PAUSED by the game (Moza_FfDevicePause)");
        }
        ImGui::TextDisabled("F1 shows and hides this window.");
    }
    ImGui::End();
    ImGui::PopStyleColor(kStyleColors);
    ImGui::PopStyleVar(kStyleVars);
    ImGui::PopFont();
}

} // namespace Ryty
