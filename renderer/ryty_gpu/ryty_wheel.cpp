// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-450: force feedback for direct drive wheels.
//
// libScePad plays the game's force through SDL2 and DirectInput as it comes: about 70 values a second, changes under 0.3 % of
// full force left out, with damping from single steering readings on top. On a strong base each of those steps is a click and the
// damping is grain. The game's force stays as it is; only its way to the wheel changes: the game's reports are read on their way
// to libScePad, ForceShaper makes a smooth force of them, and a thread here sets it 500 times a second on the very effect SDL2
// created (SDL2 holds the wheel for itself alone, so a second device object would get no force). SDL2's own updates of that one
// effect are left out meanwhile; springs, dampers and everything else still go through it.
//
// FIX-GT7-790: another program that opens the wheel for its forces (SDL2 always does; the launcher's wheel page did at each controller
// that came or went) takes it from the game and stops its effects. SDL2 gets the wheel back at its next force, and every set succeeds
// again, but the effect may no longer play: the wheel turned freely until the end of the race. Guard looks 20 times a second and starts it
// again; the force comes back over 0.3 s. tools/wheel/wheel_share.cpp shows it on the wheel itself, with forces of 0.
//
// RYGT_WHEEL_SMOOTH=0: off, libScePad's own handling.
// DIAG-GT7-450: RYGT_WHEEL_TRACE=<file>: every report, wheel read and force played, with its time (Record).
// DIAG-GT7-450: RYGT_WHEEL_FAKE=<file>: a driver for tests (Fake). FIX-GT7-895: RYGT_TEST_BRAKE_STEP=1: its brake jumps.
// DIAG-GT7-450: RYGT_WHEEL_DRY=1: no force can reach a wheel: every effect made in this process is a stand-in that only records.
// Once that is proven to hold, the wheel's name is given to SDL2, so the whole path can be tested with nobody at the wheel.

#define INITGUID
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <dinput.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "common/game_title.h"
#include "ryty_gpu/ryty_rig_core.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_wheel.h"
#include "ryty_gpu/ryty_wheel_force.h"

namespace RytyWheel {
namespace {

using OutputReport = int PS4_SYSV_ABI (*)(u64, u64, u64, u64);
using ReadState = int PS4_SYSV_ABI (*)(int, u8*);
using ReadStates = int PS4_SYSV_ABI (*)(int, u8*, int);
OutputReport g_output{};
ReadState g_read{}, g_pad_read{};
ReadStates g_reads{}, g_pad_reads{};

constexpr int WheelHandle = 0x10;   // libScePad's PAD_WHEEL_HANDLE
constexpr size_t UniqueData = 0x6c; // PadData::device_unique_data: steering, gas, brake, 16 bits each

bool Set(const char* name) {
    const char* const value = std::getenv(name);
    return value && *value && *value != '0';
}

s64 Now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
double Seconds() {
    static const double rate = [] {
        LARGE_INTEGER r;
        QueryPerformanceFrequency(&r);
        return double(r.QuadPart);
    }();
    return double(Now()) / rate;
}

struct Record { // 32 bytes
    s64 time;
    u32 kind; ///< 0: the clock's rate, 1: force report, 3: wheel read, 7: force played (s32 of 10000, 1 if from here), 8: effect made,
              ///< 9: what the car's motion adds (Feel, 4 floats), 10: force of a MOZA base (floats: force, playing),
              ///< 11: its wave (floats: shape, size, offset, period; size -1: ended), 12: its degrees,
              ///< 13: its vibration chunk (floats: frequency, samples, playing)
    u32 thread;
    u8 bytes[16];
};
std::mutex g_trace_mutex;
std::FILE* g_trace{};

void Trace(u32 kind, const void* bytes, size_t size) {
    if (!g_trace) return;
    Record r{Now(), kind, GetCurrentThreadId(), {}};
    std::memcpy(r.bytes, bytes, std::min<size_t>(size, 16));
    std::scoped_lock lock{g_trace_mutex};
    std::fwrite(&r, sizeof(r), 1, g_trace);
}

// ---- what the game sends and reads

std::mutex g_shaper_mutex;
ForceShaper g_shaper{ForceSettings{}};
std::atomic<bool> g_smooth{};   ///< this file plays the constant force
std::atomic<bool> g_reports{};  ///< the game has sent one
std::atomic<bool> g_game_playing{}; ///< FEAT-RT-183: the force the game asks for, before FfbGain
std::atomic<float> g_game_force{};
std::atomic<bool> g_menu_spring{}; ///< FfbMenuSpring: the game's spring in menus and pauses stays
struct Slot {
    int level{};
    bool playing{};
};
std::array<Slot, 16> g_slots;
float g_range = 900.0f;         ///< lock to lock, as the game set it
float g_hand = 0.0f;            ///< where the wheel is, degrees, + right (with g_shaper_mutex)
CarFeel g_feel;                 ///< FEAT-GT7-1102, with g_shaper_mutex

/// The commands of a Fanatec wheel, as in libScePad's FanatecReport and DecodeFanatec; only the constant force matters here.
void Report(const u8* r, u64 length) {
    if (length < 8) return;
    const u8 first = r[1];
    if (first == 0xf8 && r[2] == 0x81) {
        const int range = r[3] | r[4] << 8;
        if (range >= 90 && range <= 2700) g_range = float(range);
        return;
    }
    if ((first & 0x0f) != 1 && (first & 0x0f) != 3) return;
    Slot& slot = g_slots[first >> 4];
    const bool was = slot.playing;
    slot.playing = !(first & 2) && r[2] == 0x08;
    slot.level = slot.playing ? (r[7] == 1 ? (r[3] | r[4] << 8) - 0x8000 : (int(r[3]) - 0x80) * 256) : 0;
    if (!was && !slot.playing) return;
    int sum = 0;
    bool playing = false;
    for (const Slot& s : g_slots) sum += s.level, playing |= s.playing;
    const float force = float(std::clamp(sum, -32767, 32767)) / 32767.0f;
    g_game_force.store(force, std::memory_order_relaxed);
    g_game_playing.store(playing, std::memory_order_relaxed);
    g_shaper.Force(Seconds(), force, playing);
    g_reports = true;
}

int PS4_SYSV_ABI OutputHook(u64 handle, u64 id, u64 report, u64 length) {
    if (int(handle) == WheelHandle && id == 0x30 && report > 0x10000 && length >= 2 && length <= 64) {
        const auto* const bytes = reinterpret_cast<const u8*>(report);
        Trace(1, bytes, length);
        {
            std::scoped_lock lock{g_shaper_mutex};
            Report(bytes, length);
        }
        // FIX-GT7-1107: in menus and pauses the game plays a spring to the middle, as stiff as it goes and held to a tenth of the wheel's
        // force. A strong direct drive wheel can swing to and fro on it. Unless the player wants it (FfbMenuSpring), the wheel gets the
        // command the game itself sends for driving: no stiffness.
        if (g_smooth && !g_menu_spring && length >= 8 && (bytes[1] & 0x0f) == 1 && bytes[2] == 0x0b && bytes[5]) {
            u8 calm[64];
            std::memcpy(calm, bytes, length);
            calm[5] = 0;
            return g_output(handle, id, reinterpret_cast<u64>(calm), length);
        }
    }
    return g_output(handle, id, report, length);
}

/// FEAT-GT7-1101: the player's car, as of the game's last step.
std::mutex g_car_mutex;
RytyRig::Car g_car;
double g_car_time = -1.0;

/// DIAG-GT7-1101 (RYGT_WHEEL_LINE=<file of floats x, z, speed in m/s, along a lap>): a driver that follows a recorded line. In the
/// RYGT_WHEEL_FAKE file the first word is then "line", behind it: <share of the line's speed> <gas at least> <degrees added to the
/// steering> <share of the steering it gives against a slide>. It drives as badly as it is told to, corner after corner the same.
struct LineDriver {
    std::vector<std::array<float, 3>> line;
    size_t at{};
    float hand{}, aim{}, gas{}, brake{};

    LineDriver() {
        const char* const path = std::getenv("RYGT_WHEEL_LINE");
        std::FILE* const file = path && *path ? std::fopen(path, "rb") : nullptr;
        if (!file) return;
        std::array<float, 3> point;
        while (std::fread(point.data(), sizeof(point), 1, file) == 1) line.push_back(point);
        std::fclose(file);
        std::fprintf(stderr, "[wheel] test: a line of %zu points\n", line.size());
    }
    void Drive(const RytyRig::Car& car, float dt, const std::array<float, 4>& how) {
        if (line.size() < 10 || !car.Driving()) return;
        const size_t n = line.size();
        const auto away = [&](size_t i) { return std::hypot(line[i % n][0] - car.position[0], line[i % n][1] - car.position[2]); };
        // The nearest point: near the last one, or anywhere when that is far away.
        size_t best = at;
        for (size_t i = 0; i < 80; ++i)
            if (away(at + i) < away(best)) best = (at + i) % n;
        if (away(best) > 40.0f)
            for (size_t i = 0; i < n; ++i)
                if (away(i) < away(best)) best = i;
        at = best;
        const auto ahead = [&](float metres) {
            size_t i = at;
            for (float gone = 0; gone < metres; i = (i + 1) % n) {
                const size_t next = (i + 1) % n;
                gone += std::max(0.05f, std::hypot(line[next][0] - line[i][0], line[next][1] - line[i][1]));
            }
            return i;
        };
        const float speed = std::max(car.forward, 1.0f);
        const auto& goal = line[ahead(6.0f + speed * 0.45f)];
        const float dx = goal[0] - car.position[0], dz = goal[1] - car.position[2]; // north is -z, yaw clockwise
        float turn = std::atan2(dx, -dz) - (car.yaw + std::atan2(car.right, speed));
        turn = std::remainder(turn, 6.2831853f);
        const float bend = 2.0f * std::sin(turn) / std::max(std::hypot(dx, dz), 3.0f), yaw_want = bend * speed;
        // Only what the rear tyres slip more than in a clean corner is a slide.
        const float rear = std::atan2(car.right - 1.25f * car.yaw_rate, std::max(speed, 5.0f)) * 57.29578f, slide = rear - std::clamp(rear, -4.0f, 4.0f);
        // The wheel turns some 15 times as far as the front wheels: what the bend needs, what is missing of the turn, and against a slide.
        const float want = std::clamp(15.0f * (bend * 2.6f * 57.29578f * (1.0f + speed * speed / 2500.0f) + (yaw_want - car.yaw_rate) * 57.29578f * 0.12f + slide * how[3]) + how[2], -400.0f, 400.0f);
        aim += (want - aim) * (1.0f - std::exp(-dt / 0.05f)); // arms, not a machine: nothing above some 3 Hz
        hand += std::clamp((aim - hand) * (1.0f - std::exp(-dt / 0.05f)), -600.0f * dt, 600.0f * dt);
        float pace = line[ahead(speed * 0.35f)][2] * how[0];
        if (away(at) > 12.0f) pace = std::min(pace, 14.0f); // beside the road: back to it first
        const float over = speed - pace;
        // The gas of somebody who feels the driven wheels spin; `how[1]` is somebody who doesn't.
        const float spin = std::max(car.wheel[2] * car.radius[2], car.wheel[3] * car.radius[3]) / speed - 1.06f;
        const float feels = std::clamp(1.0f - spin * 6.0f - std::fabs(slide) * 0.08f, 0.0f, 1.0f);
        const float gas_want = std::max(std::clamp(0.4f - over * 0.5f, 0.0f, feels), how[1]), brake_want = how[1] > 0.0f ? 0.0f : std::clamp(over * 0.35f - 0.3f, 0.0f, 1.0f);
        gas += std::clamp(gas_want - gas, -8.0f * dt, 2.0f * dt), brake += std::clamp(brake_want - brake, -8.0f * dt, 6.0f * dt);
    }
};

/// The file holds "<gas 0-1> <brake 0-1> <degrees> <seconds a swing takes> <degrees to hold>" and is read again twice a second;
/// the wheel goes to a new swing over a second. An empty file: nobody drives.
/// FIX-GT7-895 (RYGT_TEST_BRAKE_STEP=1): the brake jumps to its new value at once, so that a recording shows how fast the game lets
/// it go; smoothed over 0.3 s like the others it is always slower than that.
void Fake(u8* data) {
    static const char* const path = std::getenv("RYGT_WHEEL_FAKE");
    if (!path || !*path) return;
    static std::mutex mutex;
    static double read, last, phase;
    static float want[5]{}, have[5]{0.0f, 0.0f, 0.0f, 4.0f, 0.0f};
    static bool there = false, follows = false;
    static LineDriver driver;
    static std::array<float, 4> how{1.0f, 0.0f, 0.0f, 0.5f};
    std::scoped_lock lock{mutex};
    const double now = Seconds();
    if (now - read > 0.5) {
        read = now, there = false;
        if (std::FILE* const file = std::fopen(path, "r")) {
            float next[5];
            follows = std::fscanf(file, " line %f %f %f %f", &how[0], &how[1], &how[2], &how[3]) == 4;
            if (!follows) std::rewind(file);
            if (follows) there = true;
            else if (std::fscanf(file, "%f %f %f %f %f", next, next + 1, next + 2, next + 3, next + 4) == 5) std::memcpy(want, next, sizeof(want)), there = true;
            std::fclose(file);
        }
    }
    const float dt = float(std::clamp(now - last, 0.0, 0.1));
    last = now;
    if (!there) return;
    for (int i = 0; i < 5; ++i) have[i] += (want[i] - have[i]) * (1.0f - std::exp(-dt / 0.3f));
    static const bool brake_jumps = Set("RYGT_TEST_BRAKE_STEP");
    if (brake_jumps) have[1] = want[1];
    phase += dt / std::max(have[3], 0.1f);
    float degrees = have[4] + have[2] * float(std::sin(phase * 6.283185307));
    if (follows) {
        RytyRig::Car car;
        {
            std::scoped_lock look{g_car_mutex};
            car = g_car;
        }
        driver.Drive(car, dt, how);
        degrees = driver.hand, have[0] = want[0] = driver.gas, have[1] = want[1] = driver.brake;
    }
    const auto pedal = [](float v) { return u16(0xffff - u32(3276.0f + std::clamp(v, 0.0f, 1.0f) * 62259.0f)); };
    const u16 steering = u16(std::clamp(32768.0f + degrees / 450.0f * 32768.0f, 0.0f, 65535.0f)), gas = pedal(have[0]), brake = pedal(have[1]);
    std::memcpy(data, &steering, 2);
    std::memcpy(data + 2, &gas, 2);
    std::memcpy(data + 4, &brake, 2);
}

void Read(u8* data) {
    Fake(data);
    Trace(3, data, 12);
    u16 steering;
    std::memcpy(&steering, data, 2);
    std::scoped_lock lock{g_shaper_mutex};
    g_hand = (float(steering) - 32768.0f) / 65536.0f * g_range;
    g_shaper.Steering(Seconds(), g_hand);
}

/// FEAT-GT7-789: Options held for 0.7 s, on a controller or a wheel, makes where the head is the middle of the headset's view.
/// The game opens its pause menu as soon as the button goes down, so it gets a short press only once that is over, and a long one
/// not at all. Without a headset nothing changes.
void HoldOptions(int handle, u8* data) {
    constexpr u32 Options = 0x8; // PadData::buttons, the first word
    constexpr double Hold = 0.7, Tap = 0.1;
    struct Button {
        bool down = false, done = false;
        double since = 0.0, tap_until = 0.0;
    };
    static std::mutex mutex;
    static std::array<Button, 64> buttons;
    std::scoped_lock lock{mutex};
    Button& b = buttons[u32(handle) % buttons.size()];
    if (!Vulkan::RytyVr::HeadsetRuns()) {
        b = {};
        return;
    }
    u32 pressed;
    std::memcpy(&pressed, data, sizeof(pressed));
    const bool down = (pressed & Options) != 0;
    const double now = Seconds();
    if (down && !b.down) b.since = now, b.done = false;
    if (down && !b.done && now - b.since >= Hold) {
        b.done = true;
        Vulkan::RytyVr::AskRecentre();
        std::fprintf(stderr, "[wheel] Options held: the headset's view gets a new middle\n");
    }
    if (!down && b.down && !b.done) b.tap_until = now + Tap;
    b.down = down;
    pressed = now < b.tap_until ? pressed | Options : pressed & ~Options;
    std::memcpy(data, &pressed, sizeof(pressed));
}

int PS4_SYSV_ABI ReadHook(int handle, u8* data) {
    const int result = g_read(handle, data);
    if (handle == WheelHandle && result == 0 && data) Read(data + UniqueData);
    if (result == 0 && data) HoldOptions(handle, data);
    return result;
}
int PS4_SYSV_ABI ReadsHook(int handle, u8* data, int count) {
    const int result = g_reads(handle, data, count);
    if (handle == WheelHandle && result > 0 && data) Read(data + UniqueData);
    if (result > 0 && data) HoldOptions(handle, data);
    return result;
}
int PS4_SYSV_ABI PadReadHook(int handle, u8* data) {
    const int result = g_pad_read(handle, data);
    if (handle == WheelHandle && result == 0 && data) Read(data + UniqueData);
    if (result == 0 && data) HoldOptions(handle, data);
    return result;
}
int PS4_SYSV_ABI PadReadsHook(int handle, u8* data, int count) {
    const int result = g_pad_reads(handle, data, count);
    if (handle == WheelHandle && result > 0 && data) Read(data + UniqueData);
    if (result > 0 && data) HoldOptions(handle, data);
    return result;
}

/// Puts `to` wherever the game's own data holds `from` (its import table, filled by the loader).
u32 Swap(u8* exe_base, const void* from, const void* to) {
    if (!from) return 0;
    u32 count = 0;
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exe_base);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(exe_base + dos->e_lfanew);
    u8* const end = exe_base + nt->OptionalHeader.SizeOfImage;
    MEMORY_BASIC_INFORMATION info;
    for (u8* at = exe_base; at < end && VirtualQuery(at, &info, sizeof(info)); at = static_cast<u8*>(info.BaseAddress) + info.RegionSize) {
        if (info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) continue;
        u64* const words = static_cast<u64*>(info.BaseAddress);
        for (size_t i = 0; i < info.RegionSize / 8; ++i) {
            if (words[i] != reinterpret_cast<u64>(from)) continue;
            DWORD old = 0;
            if (!VirtualProtect(words + i, 8, PAGE_READWRITE, &old)) continue;
            words[i] = reinterpret_cast<u64>(to);
            VirtualProtect(words + i, 8, old, &old);
            ++count;
        }
    }
    return count;
}

// ---- the wheel's own effect

enum DeviceSlot { SetPropertySlot = 6, CreateEffectSlot = 18, SendCommandSlot = 22 };
enum EffectSlot { AddRefSlot = 1, ReleaseSlot = 2, SetParametersSlot = 6, StartSlot = 7, StopSlot = 8, StatusSlot = 9, UnloadSlot = 11 };
using CreateEffectFn = HRESULT(STDMETHODCALLTYPE*)(void*, REFGUID, const DIEFFECT*, IDirectInputEffect**, IUnknown*);
using SetPropertyFn = HRESULT(STDMETHODCALLTYPE*)(void*, const GUID&, const DIPROPHEADER*);
using SendCommandFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD);
using SetParametersFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputEffect*, const DIEFFECT*, DWORD);
using StartFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputEffect*, DWORD, DWORD);
using PlainFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputEffect*);
using CountFn = ULONG(STDMETHODCALLTYPE*)(IDirectInputEffect*);
using StatusFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputEffect*, DWORD*);

bool g_dry{};
struct DeviceTable {
    void** table{};
    CreateEffectFn create{};
    SetPropertyFn property{};
    SendCommandFn command{};
};
std::array<DeviceTable, 2> g_devices; ///< the two interfaces, A and W
void** g_effect_table{};
SetParametersFn g_set{};
StartFn g_start{};
PlainFn g_stop{}, g_unload{};
CountFn g_add{}, g_release{};
StatusFn g_status{};

std::mutex g_effect_mutex;                 ///< never held during a call into DirectInput
IDirectInputEffect* g_constant{};          ///< SDL2's constant force
std::atomic<bool> g_running{};             ///< it has been started
std::atomic<bool> g_busy{};                ///< our thread is setting it
std::atomic<bool> g_lost{};                ///< another program has the wheel (FIX-GT7-790)
std::atomic<double> g_refused{-10.0};      ///< when the wheel last refused a force from here: SDL2 then has it, and gets the wheel back
// FEAT-RT-183: what the Play thread last set on the wheel, for the in-game Wheel & FFB window.
std::atomic<bool> g_out_playing{};
std::atomic<float> g_out_shaper{}, g_out_wave{}, g_out_vibration{}, g_out_force{};
std::atomic<int> g_out_magnitude{};
std::atomic<int> g_cfg_gain{100}, g_cfg_damping{10}, g_cfg_detail{0}, g_cfg_smoothing{50};

bool Patch(void** slot, void* to) {
    DWORD old = 0;
    if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) return false;
    *slot = to;
    VirtualProtect(slot, 8, old, &old);
    return true;
}

s32 Magnitude(const DIEFFECT* effect) {
    return effect && effect->cbTypeSpecificParams >= sizeof(DICONSTANTFORCE) && effect->lpvTypeSpecificParams
               ? static_cast<const DICONSTANTFORCE*>(effect->lpvTypeSpecificParams)->lMagnitude
               : 0;
}
void TracePlayed(s32 magnitude, s32 own) {
    const s32 values[2]{magnitude, own};
    Trace(7, values, sizeof(values));
}

bool Takes(IDirectInputEffect* effect) {
    if (!g_smooth || !g_reports || Seconds() - g_refused < 1.0) return false;
    std::scoped_lock lock{g_effect_mutex};
    return effect == g_constant;
}
void Forget(IDirectInputEffect* effect) {
    {
        std::scoped_lock lock{g_effect_mutex};
        if (effect != g_constant) return;
        g_constant = nullptr;
        g_running = false;
    }
    for (int i = 0; i < 50 && g_busy; ++i) Sleep(1); // a set under way ends first; never waits for long
}

/// Starts the force again on a wheel that is back.
void Revive(IDirectInputEffect* effect) {
    {
        std::scoped_lock lock{g_shaper_mutex};
        g_shaper.FadeIn();
    }
    if (FAILED(g_start(effect, 1, 0))) {
        g_lost = true, g_refused = Seconds(); // SDL2 has the force now, and takes the wheel back with the next one
        return;
    }
    g_lost = false;
    g_refused = -10.0;
    static std::atomic<u32> told{};
    if (const u32 n = ++told; n <= 20 || n % 100 == 0) {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        std::fprintf(stderr, "[wheel] FIX-GT7-790 %02u:%02u:%02u.%03u another program had taken the wheel: the force is started again (%u)\n", unsigned(now.wHour),
                     unsigned(now.wMinute), unsigned(now.wSecond), unsigned(now.wMilliseconds), n);
    }
}

HRESULT STDMETHODCALLTYPE SetHook(IDirectInputEffect* effect, const DIEFFECT* values, DWORD flags) {
    if (Takes(effect)) return DI_OK;
    bool constant;
    {
        std::scoped_lock lock{g_effect_mutex};
        constant = effect == g_constant;
    }
    if (constant) TracePlayed(Magnitude(values), 0);
    if (!constant || !g_lost) return g_set(effect, values, flags);
    // SDL2 takes the wheel back. The force starts from 0; the thread here brings it back up.
    DIEFFECT none = *values;
    DICONSTANTFORCE zero{0};
    const bool fade = g_smooth && g_reports && values->cbTypeSpecificParams == sizeof(zero) && values->lpvTypeSpecificParams;
    if (fade) none.lpvTypeSpecificParams = &zero;
    const HRESULT result = g_set(effect, fade ? &none : values, flags);
    if (SUCCEEDED(result)) Revive(effect);
    return result;
}
HRESULT STDMETHODCALLTYPE StartHook(IDirectInputEffect* effect, DWORD iterations, DWORD flags) {
    const HRESULT result = g_start(effect, iterations, flags);
    std::scoped_lock lock{g_effect_mutex};
    if (effect == g_constant && SUCCEEDED(result)) g_running = true;
    return result;
}
HRESULT STDMETHODCALLTYPE StopHook(IDirectInputEffect* effect) {
    bool constant;
    {
        std::scoped_lock lock{g_effect_mutex};
        constant = effect == g_constant;
        if (constant) g_running = false;
    }
    if (constant) for (int i = 0; i < 50 && g_busy; ++i) Sleep(1);
    return g_stop(effect);
}
HRESULT STDMETHODCALLTYPE UnloadHook(IDirectInputEffect* effect) {
    Forget(effect);
    return g_unload(effect);
}
ULONG STDMETHODCALLTYPE ReleaseHook(IDirectInputEffect* effect) {
    Forget(effect);
    return g_release(effect);
}

/// Dry: an effect that does nothing.
class StandIn final : public IDirectInputEffect {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { return *out = nullptr, E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++count; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --count;
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE Initialize(HINSTANCE, DWORD, REFGUID) override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE GetEffectGuid(LPGUID) override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE GetParameters(LPDIEFFECT, DWORD) override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE SetParameters(LPCDIEFFECT, DWORD) override { return Answer(); }
    HRESULT STDMETHODCALLTYPE Start(DWORD, DWORD) override { return taken ? Answer() : (playing = true, DI_OK); }
    HRESULT STDMETHODCALLTYPE Stop() override { return playing = false, DI_OK; }
    HRESULT STDMETHODCALLTYPE GetEffectStatus(LPDWORD status) override { return *status = playing ? DIEGES_PLAYING : 0, Answer(); }
    HRESULT STDMETHODCALLTYPE Download() override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE Unload() override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE Escape(LPDIEFFESCAPE) override { return DI_OK; }

    static inline std::atomic<bool> taken{}; ///< wheel_test: another program has the wheel
    std::atomic<bool> playing{};

private:
    HRESULT Answer() { return taken ? (playing = false, DIERR_NOTEXCLUSIVEACQUIRED) : DI_OK; }
    std::atomic<ULONG> count{1};
};

template <int A>
HRESULT STDMETHODCALLTYPE CreateHook(void* device, REFGUID guid, const DIEFFECT* values, IDirectInputEffect** out, IUnknown* outer) {
    HRESULT result = DI_OK;
    if (g_dry) {
        if (!out) return E_POINTER;
        *out = new StandIn;
    } else {
        result = g_devices[A].create(device, guid, values, out, outer);
    }
    const u32 made[2]{guid.Data1, u32(result)};
    Trace(8, made, sizeof(made));
    if (FAILED(result) || !out || !*out || !IsEqualGUID(guid, GUID_ConstantForce)) return result;
    void** const table = *reinterpret_cast<void***>(*out);
    if (!g_effect_table) {
        g_set = reinterpret_cast<SetParametersFn>(table[SetParametersSlot]);
        g_start = reinterpret_cast<StartFn>(table[StartSlot]);
        g_stop = reinterpret_cast<PlainFn>(table[StopSlot]);
        g_unload = reinterpret_cast<PlainFn>(table[UnloadSlot]);
        g_add = reinterpret_cast<CountFn>(table[AddRefSlot]);
        g_release = reinterpret_cast<CountFn>(table[ReleaseSlot]);
        g_status = reinterpret_cast<StatusFn>(table[StatusSlot]);
        if (Patch(table + SetParametersSlot, reinterpret_cast<void*>(&SetHook)) && Patch(table + StartSlot, reinterpret_cast<void*>(&StartHook)) &&
            Patch(table + StopSlot, reinterpret_cast<void*>(&StopHook)) && Patch(table + UnloadSlot, reinterpret_cast<void*>(&UnloadHook)) &&
            Patch(table + ReleaseSlot, reinterpret_cast<void*>(&ReleaseHook))) {
            g_effect_table = table;
            std::fprintf(stderr, "[wheel] FEAT-GT7-450: the constant force is %s\n", g_smooth ? "smoothed here" : "left as it is");
        }
    }
    if (g_effect_table == table) {
        std::scoped_lock lock{g_effect_mutex};
        g_constant = *out;
        g_running = false;
    }
    TracePlayed(Magnitude(values), 0);
    return result;
}
template <int A>
HRESULT STDMETHODCALLTYPE PropertyHook(void* device, const GUID& property, const DIPROPHEADER* value) { // dry only
    const auto number = reinterpret_cast<uintptr_t>(&property);
    if (number == reinterpret_cast<uintptr_t>(&DIPROP_AUTOCENTER) || number == reinterpret_cast<uintptr_t>(&DIPROP_FFGAIN)) return DI_OK;
    return g_devices[A].property(device, property, value);
}
template <int A>
HRESULT STDMETHODCALLTYPE CommandHook(void*, DWORD) { // dry only
    return DI_OK;
}

template <int A, typename Interface>
bool HookDevices(HMODULE dinput, REFIID iid) {
    using Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
    const auto create = reinterpret_cast<Create>(GetProcAddress(dinput, "DirectInput8Create"));
    Interface* input = nullptr;
    if (!create || FAILED(create(GetModuleHandleA(nullptr), DIRECTINPUT_VERSION, iid, reinterpret_cast<void**>(&input), nullptr))) return false;
    std::remove_pointer_t<decltype([](Interface* i) {
        if constexpr (A == 0) return static_cast<IDirectInputDevice8A*>(nullptr);
        else return static_cast<IDirectInputDevice8W*>(nullptr);
    }(nullptr))>* device = nullptr;
    bool good = false;
    if (SUCCEEDED(input->CreateDevice(GUID_SysKeyboard, &device, nullptr))) { // every device shares the table; the keyboard is always there
        DeviceTable& t = g_devices[A];
        t.table = *reinterpret_cast<void***>(device);
        t.create = reinterpret_cast<CreateEffectFn>(t.table[CreateEffectSlot]);
        t.property = reinterpret_cast<SetPropertyFn>(t.table[SetPropertySlot]);
        t.command = reinterpret_cast<SendCommandFn>(t.table[SendCommandSlot]);
        good = Patch(t.table + CreateEffectSlot, reinterpret_cast<void*>(&CreateHook<A>));
        if (g_dry) {
            good = good && Patch(t.table + SetPropertySlot, reinterpret_cast<void*>(&PropertyHook<A>)) &&
                   Patch(t.table + SendCommandSlot, reinterpret_cast<void*>(&CommandHook<A>));
            // Proof on every joystick there is, none of them acquired: its table is the one that was changed.
            struct Check {
                Interface* input;
                void** table;
                bool good;
            } check{input, t.table, good};
            input->EnumDevices(DI8DEVCLASS_GAMECTRL,
                               [](auto instance, void* p) -> BOOL {
                                   Check& c = *static_cast<Check*>(p);
                                   decltype(device) stick = nullptr;
                                   if (FAILED(c.input->CreateDevice(instance->guidInstance, &stick, nullptr))) return c.good = false, DIENUM_STOP;
                                   c.good = c.good && *reinterpret_cast<void***>(stick) == c.table;
                                   stick->Release();
                                   return DIENUM_CONTINUE;
                               },
                               &check, DIEDFL_ATTACHEDONLY);
            IDirectInputEffect* effect = nullptr; // a keyboard has no effects: only the stand-in can come back
            good = check.good && SUCCEEDED(device->CreateEffect(GUID_Spring, nullptr, &effect, nullptr)) && effect;
            if (effect) effect->Release();
        }
        device->Release();
    }
    input->Release();
    return good;
}

/// Sets the force 500 times a second.
/// FEAT-RT-177: the wave GT7 plays on a MOZA base on top of the constant force, as libScePad's Pad::ForceWave.
struct ForceWave {
    int shape;
    float size, offset, phase;
    int period;
};
ForceWave g_wave{};        ///< with g_shaper_mutex
bool g_wave_plays = false; ///< with g_shaper_mutex
double g_wave_since = 0.0; ///< when it began, with g_shaper_mutex

/// Call with g_shaper_mutex held.
float Wave(double time) {
    if (!g_wave_plays || g_wave.period <= 0) return 0.0f;
    const double turns = (time - g_wave_since) * 1000.0 / g_wave.period + g_wave.phase;
    const float at = float(turns - std::floor(turns));
    float value = 0.0f;
    switch (g_wave.shape) {
    case 0: value = at < 0.5f ? 1.0f : -1.0f; break;
    case 1: value = std::sin(at * 6.2831853f); break;
    case 2: value = at < 0.25f ? at * 4.0f : at < 0.75f ? 2.0f - at * 4.0f : at * 4.0f - 4.0f; break;
    case 3: value = at * 2.0f - 1.0f; break;
    case 4: value = 1.0f - at * 2.0f; break;
    }
    return g_wave.offset + g_wave.size * value;
}

/// FEAT-RT-177: the vibration stream GT7 plays on a MOZA base (Pad::PlayVibration): samples of -1..1 at its frequency.
constexpr int VibCapacity = 8192;       // samples kept, a power of two
std::array<float, VibCapacity> g_vib{}; ///< with g_shaper_mutex
float g_vib_last = 0.0f;                ///< the last value played, held in a small gap, with g_shaper_mutex
double g_vib_base = 0.0;                ///< index of g_vib's oldest sample, with g_shaper_mutex
double g_vib_end = 0.0;                 ///< index of the next sample, with g_shaper_mutex
double g_vib_play = 0.0;                ///< index being played, with g_shaper_mutex
double g_vib_heard = 0.0;               ///< when the last chunk came, with g_shaper_mutex
double g_vib_time = 0.0;                ///< when the last tick was, with g_shaper_mutex
int g_vib_frequency = 0;                ///< with g_shaper_mutex
bool g_vib_plays = false;               ///< with g_shaper_mutex

/// Call with g_shaper_mutex held. Plays the samples in order at the stream's rate, averaging those of one tick (2 ms).
float Vibration(double time) {
    if (!g_vib_plays || g_vib_frequency <= 0) return 0.0f;
    const double dt = std::clamp(time - g_vib_time, 0.0, 0.02);
    g_vib_time = time;
    if (time - g_vib_heard > 0.15) { // the game has stopped sending samples
        g_vib_last = 0.0f;
        g_vib_play = g_vib_end;
        return 0.0f;
    }
    // FEAT-RT-183: after a long hold-up more than 0.1 s of samples can wait. Skip ahead to the newest
    // 0.02 s, so the delay does not stay and add up.
    if (g_vib_end - g_vib_play > 0.1 * g_vib_frequency) {
        g_vib_play = std::max(g_vib_base, g_vib_end - 0.02 * g_vib_frequency);
    }
    const double want = g_vib_play + dt * g_vib_frequency;
    const double from = std::max(g_vib_play, g_vib_base);
    const double to = std::min(want, g_vib_end);
    double sum = 0.0;
    int count = 0;
    for (double i = std::floor(from); i < to; i += 1.0) {
        sum += g_vib[static_cast<size_t>(static_cast<s64>(i)) & (VibCapacity - 1)];
        ++count;
    }
    if (count > 0) g_vib_last = float(sum / count);
    g_vib_play = std::clamp(want, g_vib_base, g_vib_end);
    return g_vib_last;
}

void Play() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    SetThreadDescription(GetCurrentThread(), L"RyGT wheel force");
    g_out_playing.store(true, std::memory_order_relaxed);
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    s32 played = 0x7fffffff;
    IDirectInputEffect* before = nullptr;
    double next = Seconds(), took = 0.0, worst = 0.0, told = next;
    u32 sets = 0, refused = 0;
    for (;;) {
        // A wheel slow to take a force gets fewer: never busy more than half of the time.
        next = std::max(next + std::max(0.002, took * 2.0), Seconds() - 0.002);
        LARGE_INTEGER due;
        due.QuadPart = -std::max<s64>(1, s64((next - Seconds()) * 1e7));
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 100);
        else Sleep(2);

        float force;
        {
            std::scoped_lock lock{g_shaper_mutex};
            const double now = Seconds();
            const float shaper = g_shaper.Output(now);
            const float wave = Wave(now);
            const float vibration = Vibration(now);
            // FIX-GT7-1110: no such number is known to get here, but the filters would keep it, and the wheel is strong: no force, and all
            // begins again from nothing. The next step of the game brings its force back, faded in.
            if (!std::isfinite(shaper) || !std::isfinite(wave) || !std::isfinite(vibration)) {
                force = 0.0f;
                g_shaper.Restart();
                g_feel.Restart();
                g_out_shaper.store(0.0f, std::memory_order_relaxed);
                g_out_wave.store(0.0f, std::memory_order_relaxed);
                g_out_vibration.store(0.0f, std::memory_order_relaxed);
                g_out_force.store(0.0f, std::memory_order_relaxed);
                static u32 broken = 0;
                if (++broken <= 5) std::fprintf(stderr, "[wheel] FIX-GT7-1110: a force that is no number was left out, the filters start again\n");
            } else {
                // FEAT-RT-183: the wave and vibration follow the gain in use, also while a slider moves during a race.
                const float scale = g_shaper.Reading() * g_shaper.Gain();
                force = std::clamp(shaper + (wave + vibration) * scale, -1.0f, 1.0f);
                // FEAT-RT-183: for the in-game Wheel & FFB window.
                g_out_shaper.store(shaper, std::memory_order_relaxed);
                g_out_wave.store(wave * scale, std::memory_order_relaxed);
                g_out_vibration.store(vibration * scale, std::memory_order_relaxed);
                g_out_force.store(force, std::memory_order_relaxed);
            }
        }
        if (!g_reports || Seconds() - g_refused < 1.0) continue;
        const s32 magnitude = s32(std::lround(force * 10000.0f));
        g_out_magnitude.store(magnitude, std::memory_order_relaxed);
        IDirectInputEffect* effect;
        {
            std::scoped_lock lock{g_effect_mutex};
            effect = g_running ? g_constant : nullptr;
            if (effect) g_add(effect), g_busy = true;
        }
        if (!effect) {
            before = nullptr;
            continue;
        }
        if (effect != before || magnitude != played) {
            DICONSTANTFORCE value{magnitude};
            DIEFFECT change{};
            change.dwSize = sizeof(change);
            change.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
            change.cbTypeSpecificParams = sizeof(value);
            change.lpvTypeSpecificParams = &value;
            const double begin = Seconds();
            // The value alone: with any other part a driver sends a second report, or starts the effect again.
            const HRESULT result = g_set(effect, &change, DIEP_TYPESPECIFICPARAMS);
            const double spent = Seconds() - begin;
            took += (spent - took) * 0.05, worst = std::max(worst, spent), ++sets;
            if (SUCCEEDED(result)) {
                played = magnitude;
                before = effect;
                TracePlayed(magnitude, 1);
            } else {
                g_refused = Seconds(); // SDL2's next update asks for the wheel again
                g_lost = true;
                before = nullptr;
                if (++refused <= 5) std::fprintf(stderr, "[wheel] the wheel refused a force: %08lx\n", static_cast<unsigned long>(result));
            }
        }
        g_busy = false;
        g_release(effect);
        if (Seconds() - told > 60.0) {
            std::fprintf(stderr, "[wheel] %.0f forces a second, %.2f ms each (worst %.1f), %u refused\n", sets / (Seconds() - told), took * 1000.0, worst * 1000.0, refused);
            told = Seconds(), sets = 0, worst = 0.0;
        }
    }
}

/// The file with the wheel's settings, which libScePad reads too (the launcher's wheel page), and a number that tells one version of it from
/// another. The launcher writes the game's own file; an older, shared one counts as long as that doesn't exist.
struct SettingsFile {
    std::string path;
    u64 version{}; ///< 0: no file
};
SettingsFile FindSettings() {
    char path[MAX_PATH]{};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string folder = path;
    folder.resize(folder.find_last_of("\\/") + 1);
    u64 which = 1;
    // FEAT-RT-176: the running game's own file; GT Sport was given GT7's.
    for (const std::string& name : {std::string(Common::CurrentGameSerial()) + ".ryty-wheel.ini", std::string("ryty-wheel.ini")}) {
        WIN32_FILE_ATTRIBUTE_DATA about{};
        if (GetFileAttributesExA((folder + name).c_str(), GetFileExInfoStandard, &about) && !(about.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            return {folder + name, ((u64{about.ftLastWriteTime.dwHighDateTime} << 32 | about.ftLastWriteTime.dwLowDateTime) ^ u64{about.nFileSizeLow} << 48 ^ which << 62) | 1};
        ++which;
    }
    return {};
}
std::atomic<bool> g_fanatec{true}; ///< the game is told it has a Fanatec wheel (Present)
std::atomic<bool> g_moza{false};   ///< FEAT-RT-177: or a MOZA base, whose force comes from libScePad's MozaBridge without reports
u64 g_settings_version = 0; ///< of the settings in use; only the start and then the guard's thread touch it

/// `whole`: false if a line that the launcher always writes is missing, as in a file still being written.
ForceSettings Settings(const std::string& path, float& feel, bool& menu_spring, bool& whole) {
    ForceSettings result;
    bool gain_said = false, invert_said = false;
    std::ifstream file{path};
    bool invert = false;
    std::string line;
    while (std::getline(file, line)) {
        line = line.substr(0, line.find_first_of("#;"));
        const size_t equals = line.find('=');
        if (equals == std::string::npos) continue;
        std::string key;
        for (const char c : line.substr(0, equals))
            if (!std::isspace(u8(c))) key += char(std::tolower(u8(c)));
        const int value = std::atoi(line.c_str() + equals + 1);
        if (key == "present") {
            const unsigned long vendor = std::strtoul(line.c_str() + equals + 1, nullptr, 16) & 0xffff;
            g_fanatec = vendor == 0x0eb7;
            g_moza = vendor == 0x346e;
        }
        if (key == "ffbgain") result.gain = float(std::clamp(value, 0, 200)) / 100.0f, gain_said = true;
        else if (key == "ffbinvert") invert = value != 0, invert_said = true;
        else if (key == "ffbdamping") result.damping = float(std::clamp(value, 0, 100)) / 100.0f;
        else if (key == "ffbdetail") result.detail = float(std::clamp(value, 0, 200)) / 100.0f;
        else if (key == "ffbfeel") feel = float(std::clamp(value, 0, 100)) / 100.0f;
        else if (key == "ffbmenuspring") menu_spring = value != 0;
        else if (key == "ffbsmoothing") result.smoothing = float(std::clamp(value, 0, 100)) / 100.0f;
    }
    whole = gain_said && invert_said;
    if (invert) result.gain = -result.gain;
    return result;
}
void Say(const ForceSettings& now, float feel) {
    std::fprintf(stderr, "[wheel] strength %.0f %%, damping %.0f %%, road detail %.0f %%, smoothing %.0f %%, grip feel %.0f %%, menu spring %s%s\n", std::fabs(now.gain) * 100, now.damping * 100,
                 now.detail * 100, now.smoothing * 100, feel * 100, g_menu_spring ? "on" : "off", now.gain < 0.0f ? ", reversed" : "");
}

/// FEAT-GT7-1102: the launcher's sliders during a race: looks once a second whether there is another version of the file.
void Reread() {
    static u64 seen = 0;
    static int turn = 0, still = 0;
    if (++turn % 20) return;
    const SettingsFile file = FindSettings();
    if (!file.version || file.version == g_settings_version) return;
    still = std::exchange(seen, file.version) == file.version ? still + 1 : 0;
    if (still < 1) return; // it may still be being written
    float feel = 0.0f;
    bool menu_spring = false, whole = false;
    const ForceSettings now = Settings(file.path, feel, menu_spring, whole);
    // Half a file would mean full strength, and the wrong way round for a reversed wheel. One written by hand may lack those lines: it counts
    // once it has stayed the same for some seconds.
    if ((!whole && still < 4) || FindSettings().version != file.version) return;
    g_settings_version = file.version;
    g_menu_spring = menu_spring;
    Say(now, feel);
    std::scoped_lock lock{g_shaper_mutex};
    g_shaper.settings = now;
    g_feel.amount = feel;
    // FEAT-RT-183: the Wheel & FFB window shows the settings in use, also when they move during a race.
    g_cfg_gain.store(static_cast<int>(std::lround(std::fabs(now.gain) * 100.0f)));
    g_cfg_damping.store(static_cast<int>(std::lround(now.damping * 100.0f)));
    g_cfg_detail.store(static_cast<int>(std::lround(now.detail * 100.0f)));
    g_cfg_smoothing.store(static_cast<int>(std::lround(now.smoothing * 100.0f)));
}

/// FIX-GT7-790: sees to it that the constant force plays while it should, whoever sets it.
void Guard() {
    SetThreadDescription(GetCurrentThread(), L"RyGT wheel guard");
    for (;; Sleep(50)) {
        Reread();
        IDirectInputEffect* effect;
        {
            std::scoped_lock lock{g_effect_mutex};
            effect = g_running ? g_constant : nullptr;
            if (effect) g_add(effect);
        }
        if (!effect) continue;
        DWORD status = 0;
        const HRESULT result = g_status(effect, &status);
        if (FAILED(result)) {
            g_lost = true, g_refused = Seconds();
        } else if (!(status & DIEGES_PLAYING)) {
            bool wanted;
            {
                std::scoped_lock lock{g_effect_mutex};
                wanted = g_running && g_constant == effect; // not one the game has just stopped
            }
            if (wanted) Revive(effect);
        } else {
            g_lost = false;
        }
        g_release(effect);
    }
}

void PlainForce(float force, bool playing) {
    const float said[2]{force, playing ? 1.0f : 0.0f};
    Trace(10, said, sizeof(said));
    const float value = std::clamp(force, -1.0f, 1.0f);
    g_game_force.store(value, std::memory_order_relaxed);
    g_game_playing.store(playing, std::memory_order_relaxed);
    std::scoped_lock lock{g_shaper_mutex};
    g_shaper.Force(Seconds(), value, playing);
    g_reports = true;
}
void PlainWave(const ForceWave& wave, bool playing) {
    const float said[4]{float(wave.shape), playing ? wave.size : -1.0f, wave.offset, float(wave.period)};
    Trace(11, said, sizeof(said));
    std::scoped_lock lock{g_shaper_mutex};
    if (playing && !g_wave_plays) g_wave_since = Seconds();
    g_wave = wave;
    g_wave_plays = playing;
}
void PlainSteering(float degrees) {
    Trace(12, &degrees, sizeof(degrees));
    std::scoped_lock lock{g_shaper_mutex};
    g_shaper.Steering(Seconds(), degrees);
}
void PlainVibration(const float* samples, int count, int frequency, bool playing) {
    const float said[4]{float(frequency), float(count), playing ? 1.0f : 0.0f, 0.0f};
    Trace(13, said, sizeof(said));
    std::scoped_lock lock{g_shaper_mutex};
    if (!playing || samples == nullptr || count <= 0 || frequency <= 0) {
        g_vib_plays = false;
        g_vib_frequency = 0;
        g_vib_base = g_vib_end = g_vib_play = 0.0;
        g_vib_last = 0.0f;
        return;
    }
    const double now = Seconds();
    if (!g_vib_plays || g_vib_frequency != frequency) {
        g_vib_plays = true;
        g_vib_frequency = frequency;
        g_vib_base = g_vib_end = g_vib_play = 0.0;
        g_vib_last = 0.0f;
        g_vib_time = now;
        std::fprintf(stderr, "[wheel] FEAT-RT-177: the vibration stream is played at %d Hz\n", frequency);
    }
    g_vib_heard = now;
    for (int i = 0; i < count; ++i) {
        g_vib[static_cast<size_t>(static_cast<s64>(g_vib_end)) & (VibCapacity - 1)] = samples[i];
        g_vib_end += 1.0;
    }
    if (g_vib_end - g_vib_base > VibCapacity) g_vib_base = g_vib_end - VibCapacity;
    if (g_vib_play < g_vib_base) g_vib_play = g_vib_base;
}
} // namespace

void CarData(const u8* packet, double seconds) {
#ifdef RYGT_VR_DEV
    // DIAG-GT7-977 (RYGT_TEST_CAR=1): once a second what the player's car does, to see whether a test race drives like a player
    static const bool tell = Set("RYGT_TEST_CAR");
    static double told = 0;
    if (RytyRig::Car seen; tell && seconds - told >= 1.0 && RytyRig::Decode(packet, seen)) {
        told = seconds;
        std::fprintf(stderr, "[wheel] DIAG-GT7-977: %.0f km/h, gear %d, %.0f of %.0f rpm, place %d, gas %.2f, brake %.2f, lap %d, model %d\n", seen.speed * 3.6f, seen.gear,
                     double(seen.rpm), double(seen.max_rpm), seen.place, seen.throttle, seen.brake, seen.laps_done + 1, int(seen.model));
    }
#endif
    if (!g_smooth && !std::getenv("RYGT_WHEEL_LINE")) return;
    RytyRig::Car car;
    if (!RytyRig::Decode(packet, car)) return;
    {
        std::scoped_lock lock{g_car_mutex};
        g_car = car;
        g_car_time = seconds;
    }
    if (!g_smooth) return;
    Feel now;
    float hand;
    {
        std::scoped_lock lock{g_shaper_mutex};
        hand = g_hand;
        now = g_feel.Step(seconds, car, hand);
        g_shaper.Car(Seconds(), now, car.Driving());
    }
    const float said[4]{now.push, now.weight, now.rear, now.front};
    Trace(9, said, sizeof(said));
}

void Start(u8* exe_base) {
    const char* const off = std::getenv("RYGT_WHEEL_SMOOTH");
    const bool smooth = !(off && *off == '0');
    const char* const path = std::getenv("RYGT_WHEEL_TRACE");
    g_dry = Set("RYGT_WHEEL_DRY");
    if (!smooth && !g_dry && !(path && *path)) return;
    if (path && *path && (g_trace = std::fopen(path, "wb"))) {
        LARGE_INTEGER rate;
        QueryPerformanceFrequency(&rate);
        Trace(0, &rate, 8);
    }
    const SettingsFile file = FindSettings();
    bool menu_spring = false, whole = false;
    g_shaper.settings = Settings(file.path, g_feel.amount, menu_spring, whole);
    g_menu_spring = menu_spring;
    Say(g_shaper.settings, g_feel.amount);
    // If the launcher was writing it just now, the guard reads it again.
    g_settings_version = FindSettings().version == file.version && whole ? file.version : 0;
    // FEAT-RT-183: the settings the Wheel & FFB window shows.
    g_cfg_gain.store(static_cast<int>(std::lround(std::fabs(g_shaper.settings.gain) * 100.0f)));
    g_cfg_damping.store(static_cast<int>(std::lround(g_shaper.settings.damping * 100.0f)));
    g_cfg_detail.store(static_cast<int>(std::lround(g_shaper.settings.detail * 100.0f)));
    g_cfg_smoothing.store(static_cast<int>(std::lround(g_shaper.settings.smoothing * 100.0f)));
    const HMODULE dinput = LoadLibraryExA("dinput8.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const bool narrow = dinput && HookDevices<0, IDirectInput8A>(dinput, IID_IDirectInput8A);
    const bool wide = dinput && HookDevices<1, IDirectInput8W>(dinput, IID_IDirectInput8W);
    if (g_dry) {
        if (narrow && wide) {
            SetEnvironmentVariableA("SDL_JOYSTICK_WHEEL_DEVICES", "0x16d0/0x0d66");
            std::fprintf(stderr, "[wheel] dry: no force can reach a wheel\n");
        } else {
            SetEnvironmentVariableA("SDL_JOYSTICK_WHEEL_DEVICES", nullptr);
            std::fprintf(stderr, "[wheel] dry: not proven (%d %d), so the wheel stays without force\n", narrow, wide);
        }
    }
    // FEAT-RT-176: Report reads a Fanatec wheel's commands. For a G29 or a T300RS the force stays with libScePad, which knows theirs.
    g_smooth = smooth && (g_fanatec || g_moza) && narrow && wide;
    if (g_smooth) std::thread(Play).detach();
    if (narrow || wide) std::thread(Guard).detach();
    if (g_moza) {
        std::thread([] {
            for (u32 i = 0; i < 6000; ++i, Sleep(10)) {
                const HMODULE pad = GetModuleHandleA("libScePad.prx");
                if (!pad) continue;
                using Listen = void (*)(void (*)(float, bool), void (*)(float), void (*)(const ForceWave&, bool));
                const auto listen = reinterpret_cast<Listen>(GetProcAddress(pad, "0lpVxbs1Mrs")); // PadSetForceListener
                if (listen && g_smooth) listen(&PlainForce, &PlainSteering, &PlainWave);
                else g_smooth = false;
                // FEAT-RT-177: the vibration stream of GT7's MOZA driver, if this libScePad plays it.
                using ListenVibration = void (*)(void (*)(const float*, int, int, bool));
                if (const auto listenVibration = reinterpret_cast<ListenVibration>(GetProcAddress(pad, "58dlM2KP5HQ"))) // PadSetVibrationListener
                    listenVibration(&PlainVibration);
                std::fprintf(stderr, "[wheel] FEAT-RT-177: a MOZA base's force, %s\n", g_smooth ? "smoothed here" : "as it comes");
                return;
            }
        }).detach();
    }
    std::thread([exe_base] {
        // The loader fills the game's table while this looks: one part was there and the other not, and the smooth force stayed off
        // for a whole drive (FIX-GT7-790). So it looks on until it has both, and a few times more for the rest of them.
        u32 reads = 0, outputs = 0, more = 0;
        for (u32 i = 0; i < 600; ++i, Sleep(100)) {
            const HMODULE pad = GetModuleHandleA("libScePad.prx");
            if (!pad) continue;
            const auto hook = [&](const char* nid, auto& original, auto* mine) {
                original = reinterpret_cast<std::remove_reference_t<decltype(original)>>(GetProcAddress(pad, nid));
                return Swap(exe_base, reinterpret_cast<void*>(original), reinterpret_cast<void*>(mine));
            };
            reads += hook("5Wf4q349s+Q", g_read, &ReadHook) + hook("QjwkT2Ycmew", g_reads, &ReadsHook) + // scePadReadStateExt, ReadExt
                              hook("YndgXqQVV7c", g_pad_read, &PadReadHook) + hook("q1cHNfGycLI", g_pad_reads, &PadReadsHook); // ReadState, Read
            outputs += hook("DrUu8cPrje8", g_output, &OutputHook); // scePadOutputReport
            if (outputs && reads && ++more == 5) {
                std::fprintf(stderr, "[wheel] the game's wheel functions: %u to read, %u to send\n", reads, outputs);
                return;
            }
        }
        if (outputs && reads) return;
        g_smooth = false;
        std::fprintf(stderr, "[wheel] the game's wheel functions were not found: the force stays as it is\n");
    }).detach();
}

// FEAT-RT-183: libScePad's live wheel and force feedback snapshot (PadWheelTelemetry, NID from
// the name, as the other exports of libScePad: E1A7Zf0tCCc).
bool ReadPadTelemetry(PadTelemetry& out) {
    using Fetch = void (*)(PadTelemetry*);
    static Fetch fetch = nullptr;
    if (fetch == nullptr) {
        const HMODULE pad = GetModuleHandleA("libScePad.prx");
        if (pad == nullptr) return false;
        fetch = reinterpret_cast<Fetch>(GetProcAddress(pad, "E1A7Zf0tCCc"));
        if (fetch == nullptr) return false;
    }
    fetch(&out);
    return true;
}

OutputTelemetry Output() {
    OutputTelemetry out;
    out.playing = g_out_playing.load(std::memory_order_relaxed);
    out.shaper = g_out_shaper.load(std::memory_order_relaxed);
    out.wave = g_out_wave.load(std::memory_order_relaxed);
    out.vibration = g_out_vibration.load(std::memory_order_relaxed);
    out.force = g_out_force.load(std::memory_order_relaxed);
    out.magnitude = g_out_magnitude.load(std::memory_order_relaxed);
    out.gamePlaying = g_game_playing.load(std::memory_order_relaxed);
    out.gameForce = g_game_force.load(std::memory_order_relaxed);
    out.gainPercent = g_cfg_gain.load(std::memory_order_relaxed);
    out.dampingPercent = g_cfg_damping.load(std::memory_order_relaxed);
    out.detailPercent = g_cfg_detail.load(std::memory_order_relaxed);
    out.smoothingPercent = g_cfg_smoothing.load(std::memory_order_relaxed);
    return out;
}

} // namespace RytyWheel
