// FEAT-RT-177: GT7 1.73's own MOZA support, on any wheel RyGT can play forces on ("Game sees: Moza", Present = 346e:...).
//
// 1.73 drives a MOZA base through libMozaSDK-PS4: 44 functions, known by their NIDs. The names below are ours unless a NID matches
// one (Moza_...). It wants the wheel's state, one constant force of -1..1 and the rotation of the car; there are no commands of a
// make to translate, as there are for a Fanatec, a G29 or a T300RS. The placeholder libMozaSDK-PS4.prx asks for each function here
// (PadMozaFunction) and keeps its own for the rest, so without this setting nothing changes: the SDK does not start and GT7 finds
// no MOZA wheel. GT7 1.71 and GT Sport never call it.
//
// Played: the constant force, the waves, the springs, dampers, inertia and friction, and the stream of samples GT7 makes of the car's sounds
// (its vibration). The stream and the conditions leave through Pad::PlayVibration (renderer) and Pad::PlayConditions (WheelInput).
// The 2000 Hz stream is a channel of its own: Moza_FfStopAllEffects and Moza_FfDevicePause do not end it, Moza_FfStopHighFreqForce and
// Moza_Shutdown do. Its samples are raised by FfbVibration (default 200 percent, gain 2).
// The samples are 32-bit floats in -1..1 at the stream's rate (GT7 1.73 sends about 40 samples at 2000 Hz; raw peaks are about 0.02 at
// rest and 0.2 to 0.3 on the road). The format is checked on every chunk: a chunk that is not clearly valid floats is played as
// silence, never as noise from a wrong read.
#include "prx/libScePad/include/MozaBridge.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "prx/libScePad/include/PadState.hpp"
#include "prx/libScePad/include/WheelInput.hpp"
#include "prx/libc/include/General.hpp"

namespace {

constexpr int Ok = 0, Failed = 1;
constexpr int Constant = 1, FirstWave = 3, LastWave = 7; // the effect types, numbered as in the USB standard for forces (PID):
// 1 constant, 2 ramp, 3 square, 4 sine, 5 triangle, 6 sawtooth up, 7 sawtooth down, 8 spring, 9 damper, 10 inertia, 11 friction
constexpr int Spring = 8, Friction = 11;
constexpr int LeastRange = 90, MostRange = 2700; // as GT7 limits it itself

struct Effect {
    int type = 0; // 0: free
    bool playing = false;
    float gain = 1.0f;
    float level = 0.0f;
    Pad::ForceWave wave{};
    Pad::ForceCondition condition{}; // FEAT-RT-177: the values GT7 plays for a spring, a damper, inertia or friction
};
std::mutex mozaMutex;
std::array<Effect, 32> effects; // the id is the place + 1
float strength = 1.0f;
// FEAT-RT-177: the vibration stream GT7 makes of the car's sounds: samples at 360..10000 a second, started by
// the game, scaled by it (0.3), in chunks of at most a tenth of a second. The samples are 32-bit floats in
// -1..1 (confirmed from the game's stream: chunks of about 40 samples at 2000 Hz, raw peaks near 0.02).
// Other formats are not guessed: a chunk that fails the float check is played as silence.
// The game scales the samples by 0.3; with the default gain 2 (FfbVibration 200) a road peak of 0.2 is about 12 % of full force
// (FfbGain adds its share on top). FfbVibration scales the stream in percent (0-400), read from ryty-wheel.ini.
int streamFrequency = 0;
float streamScale = 1.0f;
int streamFirstChunks = 0;
int streamInvalidChunks = 0;
// FEAT-RT-178: the last chunk's raw peak (before FfbVibration) and the peak sent on (used by the wheel overlay).
float streamRawPeak = 0.0f;
float streamOutPeak = 0.0f;
bool paused = false; // Moza_FfDevicePause: no force until Moza_FfDeviceContinue

Effect* Find(int id) {
    return id >= 1 && id <= static_cast<int>(effects.size()) && effects[id - 1].type != 0 ? &effects[id - 1] : nullptr;
}

// Call with mozaMutex held. GT7 plays one effect of each kind at a time; all playing ones are added.
void SendConditions() {
    std::array<Pad::ForceCondition, 32> list{};
    int count = 0;
    for (const auto& effect : effects) {
        if (effect.type < Spring || effect.type > Friction || !effect.playing) continue;
        Pad::ForceCondition condition = effect.condition;
        condition.type = effect.type - Spring; // 0 spring, 1 damper, 2 inertia, 3 friction
        condition.positiveCoefficient *= effect.gain * strength;
        condition.negativeCoefficient *= effect.gain * strength;
        condition.positiveSaturation *= effect.gain * strength;
        condition.negativeSaturation *= effect.gain * strength;
        list[count++] = condition;
    }
    Pad::PlayConditions(count > 0 ? list.data() : nullptr, count);
}

// Call with mozaMutex held.
void Play() {
    if (paused) return;
    float sum = 0.0f;
    bool playing = false;
    for (const auto& effect : effects) {
        if (effect.type != Constant || !effect.playing) continue;
        sum += effect.level * effect.gain;
        playing = true;
    }
    Pad::PlayConstantForce(std::clamp(sum * strength, -1.0f, 1.0f), playing);
    SendConditions();
}

// Call with mozaMutex held. GT7 plays one wave at a time.
void PlayWaves() {
    if (paused) return;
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

// Call with mozaMutex held. The log names each kind of call once to a few times.
void LogFirst(std::atomic<int>& seen, const char* text) {
    if (seen.fetch_add(1) < 3) APS5_LOG_ERR("Pad: MOZA: %s", text);
}

// Call with mozaMutex held. Only Moza_FfStopHighFreqForce and Moza_Shutdown end the stream.
void StopStream() {
    if (streamFrequency > 0) APS5_LOG_ERR("Pad: MOZA: the vibration stream at %d Hz ends", streamFrequency);
    streamFrequency = 0;
    streamScale = 1.0f;
    streamInvalidChunks = 0;
    streamRawPeak = streamOutPeak = 0.0f;
    Pad::PlayVibration(nullptr, 0, 0, false);
}

// Moza_FfStopAllEffects: every force effect stops. The vibration stream is not an effect and keeps running.
int APS5_VABI StopAllEffects() {
    std::lock_guard lock(mozaMutex);
    static std::atomic<int> told{0};
    LogFirst(told, "the game stops all effects (the vibration stream stays)");
    for (auto& effect : effects) effect.playing = false;
    Play();
    PlayWaves();
    return Ok;
}

// Moza_FfDevicePause: no force at the wheel; Moza_FfDeviceContinue plays it again.
int APS5_VABI Pause() {
    std::lock_guard lock(mozaMutex);
    static std::atomic<int> told{0};
    LogFirst(told, "the game pauses the wheel forces");
    paused = true;
    Pad::PlayConstantForce(0.0f, false);
    Pad::PlayConditions(nullptr, 0);
    Pad::PlayWave({}, false);
    Pad::PlayVibration(nullptr, 0, 0, false);
    return Ok;
}
int APS5_VABI Continue() {
    std::lock_guard lock(mozaMutex);
    static std::atomic<int> told{0};
    LogFirst(told, "the game continues the wheel forces");
    paused = false;
    Play();
    PlayWaves();
    return Ok;
}

// Moza_Shutdown: no force, no stream.
int APS5_VABI Shutdown() {
    std::lock_guard lock(mozaMutex);
    paused = false;
    for (auto& effect : effects) effect.playing = false;
    StopStream();
    Play();
    PlayWaves();
    return Ok;
}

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
    Play();
    PlayWaves();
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
    Play();
    PlayWaves();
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
    if (told.fetch_add(1) < 3)
        APS5_LOG_ERR("Pad: MOZA: the game plays effect %d, a ramp; only the constant force, waves, conditions and vibration are played", id & 0xff);
    return Ok;
}

struct ConditionValue { // passed on the stack: the six values of a DirectInput condition
    float offset, positiveCoefficient, negativeCoefficient, positiveSaturation, negativeSaturation, deadBand;
};
static_assert(sizeof(ConditionValue) == 24);

// FEAT-RT-177: GT7 plays a spring, a damper, inertia and friction through these. The values come in the units
// of the USB standard for forces (-10000..10000) or in -1..1; the wheel takes -1..1.
int PlayConditionValue(int id, int type, const ConditionValue& value) {
    std::lock_guard lock(mozaMutex);
    Effect* const effect = Find(id & 0xff);
    if (effect == nullptr || effect->type != type) return Failed;
    const float values[6] = {value.offset, value.positiveCoefficient, value.negativeCoefficient,
                             value.positiveSaturation, value.negativeSaturation, value.deadBand};
    float most = 0.0f;
    for (const float v : values) {
        if (!std::isfinite(v)) return Failed;
        most = std::max(most, std::fabs(v));
    }
    const float scale = most > 1.5f ? 1.0f / 10000.0f : 1.0f;
    effect->condition = {type >= Spring ? type - Spring : 0, values[0] * scale, values[1] * scale, values[2] * scale,
                         values[3] * scale, values[4] * scale, values[5] * scale};
    effect->playing = true;
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 8)
        APS5_LOG_ERR("Pad: MOZA: the game plays a condition of type %d: offset %.3f, coefficients %.3f %.3f, saturations %.3f %.3f, dead band %.3f",
            type, effect->condition.offset, effect->condition.positiveCoefficient, effect->condition.negativeCoefficient,
            effect->condition.positiveSaturation, effect->condition.negativeSaturation, effect->condition.deadBand);
    Play();
    return Ok;
}
int APS5_VABI PlaySpring(int id, ConditionValue value) { return PlayConditionValue(id, Spring, value); }
int APS5_VABI PlayDamper(int id, ConditionValue value) { return PlayConditionValue(id, 9, value); }
int APS5_VABI PlayInertia(int id, ConditionValue value) { return PlayConditionValue(id, 10, value); }
int APS5_VABI PlayFriction(int id, ConditionValue value) { return PlayConditionValue(id, Friction, value); }

bool ReadableRange(const void* address, std::size_t size) {
    if (address == nullptr || size == 0) return false;
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info;
    auto cursor = static_cast<const char*>(address);
    const auto end = cursor + size;
    while (cursor < end) {
        if (VirtualQuery(cursor, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT) return false;
        if ((info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) == 0) return false;
        if ((info.Protect & PAGE_GUARD) != 0) return false;
        cursor = static_cast<const char*>(info.BaseAddress) + info.RegionSize;
    }
#else
    (void)address;
    (void)size;
#endif
    return true;
}

int APS5_VABI StartHighFreq(int frequency) { // Moza_FfStartHighFreqForce: 360..10000 a second
    if (frequency < 360 || frequency > 10000) return Failed;
    std::lock_guard lock(mozaMutex);
    streamFrequency = frequency;
    streamScale = 1.0f;
    streamFirstChunks = 0;
    streamInvalidChunks = 0;
    APS5_LOG_ERR("Pad: MOZA: the game starts its vibration stream at %d Hz (FfbVibration %d%%)", frequency, Pad::Wheel().ffbVibration);
    return Ok;
}

int APS5_VABI SetHighFreqScale(float scale) { // Moza_FfSetHighFreqForceScaleFactor
    if (!std::isfinite(scale)) return Ok;
    std::lock_guard lock(mozaMutex);
    scale = std::clamp(scale, 0.0f, 1.0f);
    if (scale != streamScale) {
        streamScale = scale;
        APS5_LOG_ERR("Pad: MOZA: the vibration stream scale is %.2f", streamScale);
    }
    return Ok;
}

int APS5_VABI PlayHighFreq(const void* data, int count) { // Moza_FfPlayHighFreqForce
    std::lock_guard lock(mozaMutex);
    if (streamFrequency <= 0 || data == nullptr || count <= 0) return Ok;
    if (paused) {
        streamRawPeak = streamOutPeak = 0.0f;
        return Ok;
    }
    count = std::min(count, 2048); // a chunk is at most a tenth of a second
    static thread_local std::vector<float> samples;
    samples.assign(static_cast<std::size_t>(count), 0.0f);
    // The game sends 32-bit floats (see the top of this file). The format is not guessed: anything
    // that is not clearly float audio is played as silence, so a wrong read can never push the wheel
    // with loud noise. A value outside -1..1, a non-finite value, or mostly subnormal values (what
    // 16-bit samples read as floats look like) fail the check.
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    bool valid = ReadableRange(data, static_cast<std::size_t>(count) * sizeof(float));
    double sum = 0.0;
    float peak = 0.0f;
    int tiny = 0;
    if (valid) {
        for (int i = 0; i < count; ++i) {
            float value;
            std::memcpy(&value, bytes + static_cast<std::size_t>(i) * sizeof(float), sizeof(value));
            if (!std::isfinite(value) || std::fabs(value) > 1.0f) {
                valid = false;
                break;
            }
            if (value != 0.0f && std::fabs(value) < 1e-25f) ++tiny;
            samples[i] = value;
            sum += value;
            peak = std::max(peak, std::fabs(value));
        }
        if (valid && tiny * 4 > count) valid = false;
    }
    float mean = 0.0f;
    float outPeak = 0.0f;
    if (valid) {
        // Samples of the car's sounds swing around zero; a DC part would push the wheel to one side.
        mean = static_cast<float>(sum / count);
        const float vibrationGain = static_cast<float>(Pad::Wheel().ffbVibration) / 100.0f;
        for (float& value : samples) {
            value = std::clamp((value - mean) * streamScale * vibrationGain, -1.0f, 1.0f);
            outPeak = std::max(outPeak, std::fabs(value));
        }
    } else {
        std::fill(samples.begin(), samples.end(), 0.0f); // silence, never a wrong format's noise
    }
    streamRawPeak = valid ? peak : 0.0f;
    streamOutPeak = valid ? outPeak : 0.0f;
    const bool logChunk = streamFirstChunks < 3;
    if (logChunk) ++streamFirstChunks;
    if (valid) {
        if (logChunk)
            APS5_LOG_ERR("Pad: MOZA: vibration chunk of %d floats at %d Hz: raw peak %.2f, mean %.3f, out peak %.2f", count,
                streamFrequency, peak, mean, outPeak);
    } else {
        if (logChunk || streamInvalidChunks == 0)
            APS5_LOG_ERR("Pad: MOZA: vibration chunk of %d samples at %d Hz is not 32-bit float audio: muted", count, streamFrequency);
        ++streamInvalidChunks;
    }
    Pad::PlayVibration(samples.data(), count, streamFrequency, true);
    return Ok;
}

int APS5_VABI StopHighFreq() { // Moza_FfStopHighFreqForce
    std::lock_guard lock(mozaMutex);
    StopStream();
    return Ok;
}

std::uint64_t APS5_VABI Telemetry() { return Ok; } // Moza_TelemetryUpdate: GT7's packet is not used

// FEAT-RT-178: the MOZA part of the in-game wheel overlay's snapshot (PadWheelTelemetry).
// Call with mozaMutex held? No: it takes it. The values are what Play(), PlayWaves() and
// SendConditions() give the wheel: after the game's strength and each effect's gain.
void FillTelemetry(WheelTelemetry& out) {
    std::lock_guard lock(mozaMutex);
    out.mozaPaused = paused ? 1 : 0;
    out.mozaStrength = strength;
    float constant = 0.0f;
    bool constantOn = false;
    for (const auto& effect : effects) {
        if (effect.type != Constant || !effect.playing) continue;
        constant += effect.level * effect.gain;
        constantOn = true;
    }
    out.constantPlaying = (!paused && constantOn) ? 1 : 0;
    out.constantForce = paused ? 0.0f : std::clamp(constant * strength, -1.0f, 1.0f);
    out.waveShape = -1;
    out.waveSize = out.waveOffset = 0.0f;
    out.wavePeriod = 0;
    out.wavePlaying = 0;
    if (!paused) {
        for (const auto& effect : effects) {
            if (effect.type < FirstWave || effect.type > LastWave || !effect.playing) continue;
            Pad::ForceWave wave = effect.wave;
            wave.size *= effect.gain * strength;
            wave.offset *= effect.gain * strength;
            out.waveShape = wave.shape;
            out.waveSize = wave.size;
            out.waveOffset = wave.offset;
            out.wavePeriod = wave.period;
            out.wavePlaying = 1;
            break;
        }
    }
    out.conditionCount = 0;
    if (!paused) {
        for (const auto& effect : effects) {
            if (effect.type < Spring || effect.type > Friction || !effect.playing) continue;
            if (out.conditionCount >= 8) break;
            Pad::ForceCondition condition = effect.condition;
            condition.type = effect.type - Spring;
            const float scale = effect.gain * strength;
            condition.positiveCoefficient *= scale;
            condition.negativeCoefficient *= scale;
            condition.positiveSaturation *= scale;
            condition.negativeSaturation *= scale;
            const int i = out.conditionCount++;
            out.conditionType[i] = condition.type;
            out.conditionOffset[i] = condition.offset;
            out.conditionPositive[i] = condition.positiveCoefficient;
            out.conditionNegative[i] = condition.negativeCoefficient;
            out.conditionPositiveSaturation[i] = condition.positiveSaturation;
            out.conditionNegativeSaturation[i] = condition.negativeSaturation;
            out.conditionDeadBand[i] = condition.deadBand;
        }
    }
    out.streamFrequency = streamFrequency;
    out.streamScale = streamScale;
    out.streamRawPeak = streamRawPeak;
    out.streamOutPeak = streamOutPeak;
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
    {"RFE8w0JXToI", Address(&Shutdown)}, // Moza_Shutdown
    {"yOrZ44R2fOA", Address(&Connected)},
    {"kNaHX8ZApOc", Address(&Info)},
    {"pckXyjlibxY", Address(&Read)},
    {"0lGk4IlCuqY", Address(&Pressed)}, // Moza_IsButtonPressed
    {"SANTFgJzOaU", Address(&GetRange)},
    {"kRwlBuMfAXg", Address(&SetRange)},
    {"7AtU0RIyC4M", Address(&SetStrength)}, // Moza_FfSetDeviceGain
    {"OsQ-8K8PcV4", Address(&StopAllEffects)}, // Moza_FfStopAllEffects
    {"f0mPPtDYvrg", Address(&Pause)}, // Moza_FfDevicePause
    {"RSnsd3mKffE", Address(&Continue)}, // Moza_FfDeviceContinue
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
    {"rFhYtMY5g4E", Address(&PlaySpring)},
    {"D1MXMJw+QbA", Address(&PlayDamper)},
    {"QXd5QsGfhbM", Address(&PlayInertia)},
    {"mvMzjgp1bto", Address(&PlayFriction)},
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
    {"D11ccm5hcng", Address(&StartHighFreq)}, // the stream of samples (vibration)
    {"r1DWWRb2V4U", Address(&SetHighFreqScale)},
    {"XaXh6xNWCmc", Address(&PlayHighFreq)},
    {"NX0040hWU1o", Address(&StopHighFreq)},
    {"+bin7nCzMNU", Address(&Telemetry)}
};

} // namespace

namespace Pad {
void FillMozaTelemetry(WheelTelemetry& out) { FillTelemetry(out); }
} // namespace Pad

extern "C" const void* PadMozaFunction_nid_postfix(const char* nid) {
    if (nid == nullptr || !Pad::Wheel().IsMoza()) return nullptr;
    for (const auto& function : functions) {
        if (function.nid == nid) return function.address;
    }
    return nullptr;
}
