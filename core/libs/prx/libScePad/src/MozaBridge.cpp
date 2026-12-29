// FEAT-RT-177: GT7 1.73's own MOZA support, on any wheel RyGT can play forces on ("Game sees: Moza", Present = 346e:...).
//
// 1.73 drives a MOZA base through libMozaSDK-PS4: 44 functions, known by their NIDs. The names below are ours unless a NID matches
// one (Moza_...). It wants the wheel's state, one constant force of -1..1 and the rotation of the car; there are no commands of a
// make to translate, as there are for a Fanatec, a G29 or a T300RS. The placeholder libMozaSDK-PS4.prx asks for each function here
// (PadMozaFunction) and keeps its own for the rest, so without this setting nothing changes: the SDK does not start and GT7 finds
// no MOZA wheel. GT7 1.71 and GT Sport never call it.
//
// Not played: the stream of 2000 samples a second GT7 makes of the car's sounds, and springs, dampers and the like, which it doesn't use.
#include "prx/libScePad/include/MozaBridge.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string_view>

#include "prx/libScePad/include/PadState.hpp"
#include "prx/libScePad/include/WheelInput.hpp"
#include "prx/libc/include/General.hpp"

namespace {

constexpr int Ok = 0, Failed = 1;
constexpr int Constant = 1, FirstWave = 3, LastWave = 7; // the effect types, numbered as in the USB standard for forces (PID):
// 1 constant, 2 ramp, 3 square, 4 sine, 5 triangle, 6 sawtooth up, 7 sawtooth down, 8 spring, 9 damper, 10 inertia, 11 friction
constexpr int LeastRange = 90, MostRange = 2700; // as GT7 limits it itself

struct Effect {
    int type = 0; // 0: free
    bool playing = false;
    float gain = 1.0f;
    float level = 0.0f;
    Pad::ForceWave wave{};
};
std::mutex mozaMutex;
std::array<Effect, 32> effects; // the id is the place + 1
float strength = 1.0f;

Effect* Find(int id) {
    return id >= 1 && id <= static_cast<int>(effects.size()) && effects[id - 1].type != 0 ? &effects[id - 1] : nullptr;
}

// Call with mozaMutex held.
void Play() {
    float sum = 0.0f;
    bool playing = false;
    for (const auto& effect : effects) {
        if (effect.type != Constant || !effect.playing) continue;
        sum += effect.level * effect.gain;
        playing = true;
    }
    Pad::PlayConstantForce(std::clamp(sum * strength, -1.0f, 1.0f), playing);
}

// Call with mozaMutex held. GT7 plays one wave at a time.
void PlayWaves() {
    for (const auto& effect : effects) {
        if (effect.type < FirstWave || effect.type > LastWave || !effect.playing) continue;
        Pad::ForceWave wave = effect.wave;
        wave.size *= effect.gain * strength;
        wave.offset *= effect.gain * strength;
        Pad::PlayWave(wave, true);
        return;
    }
    Pad::PlayWave({}, false);
}

float Clean(float value, float least, float most) { return std::isfinite(value) ? std::clamp(value, least, most) : 0.0f; }

std::uint64_t APS5_VABI Version() { return 0x0100000e; } // Moza_GetSdkVersion: the only one GT7 1.73 takes

std::uint64_t APS5_VABI Start(const void*) { // Moza_InitializeEx: 1 is good
    Pad::StartWheel();
    APS5_LOG_ERR("Pad: %s", "FEAT-RT-177: the game drives the wheel as a MOZA base");
    return 1;
}

std::uint64_t APS5_VABI Connected(int device) { // Moza_IsDeviceConnected: 1 is yes
    const bool connected = device == 1 && Pad::ReadWheel().connected;
    if (device == 1 && !connected) Pad::SetWheelOpened(false);
    return connected ? 1 : 0;
}

struct DeviceInfo { // 78 bytes: GT7 looks at the USB ID (product 0x2e: an R16, else it shows an R5)
    std::uint16_t vendor;
    std::uint16_t product;
    std::uint8_t rest[74];
};
static_assert(sizeof(DeviceInfo) == 0x4e);

int APS5_VABI Info(int device, DeviceInfo* info) { // Moza_DeviceGetInfo
    if (device != 1 || info == nullptr) return Failed;
    std::memset(info, 0, sizeof(*info));
    info->vendor = 0x346e;
    info->product = 0x0004;
    Pad::SetWheelOpened(true);
    return Ok;
}

int APS5_VABI Read(MozaState* state) {
    if (state == nullptr) return Failed;
    WheelState wheel = Pad::ReadWheel();
    wheel.handbrake = std::max(wheel.handbrake, Pad::ReadHandbrake());
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    FillMozaState(*state, wheel, Pad::SteeringForGame(wheel.steering), Pad::Wheel().rotation);
    state->time = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
    Pad::ConstantForceRead(state->angle);
    return Ok;
}

std::uint64_t APS5_VABI Pressed(const std::uint8_t* buttons, unsigned button) {
    return buttons != nullptr && button < 128 && (buttons[button / 8] >> (button % 8) & 1) != 0 ? 1 : 0;
}

int APS5_VABI GetRange(std::uint16_t* degrees) {
    if (degrees == nullptr) return Failed;
    const int range = Pad::GameRange();
    *degrees = static_cast<std::uint16_t>(std::clamp(range > 0 ? range : Pad::Wheel().rotation, LeastRange, MostRange));
    return Ok;
}

int APS5_VABI SetRange(int degrees) {
    if (degrees < LeastRange || degrees > MostRange) return Failed;
    Pad::SetGameRange(degrees);
    return Ok;
}

int APS5_VABI SetStrength(float value) {
    std::lock_guard lock(mozaMutex);
    strength = Clean(value, 0.0f, 1.0f);
    APS5_LOG_ERR("Pad: MOZA: the game sets the strength to %d%%", static_cast<int>(std::lround(strength * 100.0f)));
    Play();
    PlayWaves();
    return Ok;
}

// Called when the wheel is opened and closed, and for GT7's two switches of the motor: no force stays. The next one plays again.
int APS5_VABI StopAll() {
    std::lock_guard lock(mozaMutex);
    for (auto& effect : effects) effect.playing = false;
    Play();
    PlayWaves();
    return Ok;
}
int APS5_VABI Accept() { return Ok; }
int APS5_VABI Refuse() { return Failed; }

int APS5_VABI Create(int type, std::uint8_t* id) {
    if (id == nullptr || type < 1 || type > 11) return Failed;
    std::lock_guard lock(mozaMutex);
    for (std::size_t i = 0; i < effects.size(); ++i) {
        if (effects[i].type != 0) continue;
        effects[i] = Effect{type};
        *id = static_cast<std::uint8_t>(i + 1);
        APS5_LOG_ERR("Pad: MOZA: the game made an effect of type %d", type);
        return Ok;
    }
    return Failed;
}

int APS5_VABI Destroy(int id) {
    std::lock_guard lock(mozaMutex);
    Effect* const effect = Find(id & 0xff);
    if (effect == nullptr) return Failed;
    *effect = {};
    Play();
    PlayWaves();
    return Ok;
}

struct Common { // passed in a register
    std::uint16_t delay;
    std::uint16_t duration; // 0: endless; GT7 1.73 uses no other
    float gain;
};
static_assert(sizeof(Common) == 8);

int APS5_VABI SetCommon(int id, int type, Common common) {
    std::lock_guard lock(mozaMutex);
    Effect* const effect = Find(id & 0xff);
    if (effect == nullptr || effect->type != type) return Failed;
    effect->gain = Clean(common.gain, 0.0f, 1.0f);
    return Ok;
}

int APS5_VABI PlayConstant(int id, float level) {
    std::lock_guard lock(mozaMutex);
    Effect* const effect = Find(id & 0xff);
    if (effect == nullptr || effect->type != Constant) return Failed;
    // The value of the T300RS and Fanatec paths, of 10000 there: a positive one works against steering to the right.
    effect->level = Clean(level, -1.0f, 1.0f);
    effect->playing = true;
    Play();
    return Ok;
}

int APS5_VABI Stop(int id) {
    std::lock_guard lock(mozaMutex);
    Effect* const effect = Find(id & 0xff);
    if (effect == nullptr) return Failed;
    effect->playing = false;
    effect->type == Constant ? Play() : PlayWaves();
    return Ok;
}

#pragma pack(push, 1)
struct Wave { // passed on the stack
    float size;   // 0..1
    float offset; // -1..1
    std::uint16_t phase;  // hundredths of a degree
    std::uint32_t period; // ms
};
#pragma pack(pop)
static_assert(sizeof(Wave) == 14);

int APS5_VABI PlayWave(int id, Wave wave) {
    std::lock_guard lock(mozaMutex);
    Effect* const effect = Find(id & 0xff);
    if (effect == nullptr || effect->type < FirstWave || effect->type > LastWave) return Failed;
    effect->wave = {effect->type - FirstWave, Clean(wave.size, 0.0f, 1.0f), Clean(wave.offset, -1.0f, 1.0f),
                    static_cast<float>(wave.phase % 36000) / 36000.0f, static_cast<int>(std::clamp<std::uint32_t>(wave.period, 1, 32767))};
    effect->playing = true;
    PlayWaves();
    return Ok;
}

int APS5_VABI OtherUsed(int id) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 3) APS5_LOG_ERR("Pad: MOZA: the game plays effect %d, a ramp or a condition; only the constant force and waves are played", id & 0xff);
    return Ok;
}

struct Function {
    std::string_view nid;
    const void* address;
};
template <typename T>
const void* Address(T* function) { return reinterpret_cast<const void*>(function); }

const Function functions[] = {
    {"t+PsixMYrJ8", Address(&Version)},
    {"1m48DDt5fHo", Address(&Start)},
    {"RFE8w0JXToI", Address(&StopAll)}, // Moza_Shutdown
    {"yOrZ44R2fOA", Address(&Connected)},
    {"kNaHX8ZApOc", Address(&Info)},
    {"pckXyjlibxY", Address(&Read)},
    {"0lGk4IlCuqY", Address(&Pressed)}, // Moza_IsButtonPressed
    {"SANTFgJzOaU", Address(&GetRange)},
    {"kRwlBuMfAXg", Address(&SetRange)},
    {"7AtU0RIyC4M", Address(&SetStrength)},
    {"OsQ-8K8PcV4", Address(&StopAll)},
    {"f0mPPtDYvrg", Address(&StopAll)},
    {"RSnsd3mKffE", Address(&Accept)},
    {"itxqBoPGcS8", Address(&Create)},
    {"mXNthcfsxQo", Address(&Destroy)},
    {"+XRGP7Uu5Vk", Address(&SetCommon)},
    {"WS1yxSOr3Qc", Address(&PlayConstant)},
    {"MGE6xdAIBkU", Address(&OtherUsed)}, // a ramp; then the five waves and the four conditions
    {"kCisyrvhCEw", Address(&PlayWave)},
    {"kyKOqzPkQDA", Address(&PlayWave)},
    {"u8jgSER6nFE", Address(&PlayWave)},
    {"r07kleKF+mg", Address(&PlayWave)},
    {"XVSHybf8TFQ", Address(&PlayWave)},
    {"rFhYtMY5g4E", Address(&OtherUsed)},
    {"D1MXMJw+QbA", Address(&OtherUsed)},
    {"QXd5QsGfhbM", Address(&OtherUsed)},
    {"mvMzjgp1bto", Address(&OtherUsed)},
    {"bTe2P0yZi6g", Address(&Stop)}, // one for each type
    {"d1U8ykcY3tg", Address(&Stop)},
    {"S-UzQwKrHI8", Address(&Stop)},
    {"GYC2vqyLwvw", Address(&Stop)},
    {"1OQQb0igwTQ", Address(&Stop)},
    {"jV2YGoK80tQ", Address(&Stop)},
    {"CrRzNITH7lE", Address(&Stop)},
    {"AId08nFoC8U", Address(&Stop)},
    {"kEkXWTBOzbI", Address(&Stop)},
    {"6eHA0kZqHbg", Address(&Stop)},
    {"LV3fdYIqRw4", Address(&Stop)},
    {"D11ccm5hcng", Address(&Refuse)}, // the stream of samples: refused, so GT7 sends none
};

}

extern "C" const void* PadMozaFunction_nid_postfix(const char* nid) {
    if (nid == nullptr || !Pad::Wheel().IsMoza()) return nullptr;
    for (const auto& function : functions) {
        if (function.nid == nid) return function.address;
    }
    return nullptr;
}
