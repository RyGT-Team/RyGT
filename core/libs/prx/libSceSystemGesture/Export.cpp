#include <cmath>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <vector>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#ifndef NDEBUG
#include <atomic>
#include <cstdio>
#include <cstdlib>
#endif

// FEAT-RT-151: touchpad gestures. sceSystemGestureUpdatePrimitiveTouchRecognizer follows the fingers
// in the pad reports the game passes ({int padHandle, int reportNumber, const ScePadData* reports});
// each touch recognizer turns the fingers lifted since its last update into events: TAP (1, with
// double taps up to the recognizer's maxTapCount, its parameter's first byte) and FLICK (32). GT7
// makes exactly these two. Other gesture types (drag, hold, pinch, rotation) report nothing yet.
//
// The 168-byte SceSystemGestureTouchEvent (PS4 / PS5, float vectors like the primitive event):
//   +0 u32 eventID, +4 eventState, +8 gestureType, +12 u8 set (GT7 skips the event when 0),
//   +16 u64 updatedTime, +24 property:
//   tap:   u16 primitiveID, float position x/y (+28/+32), u8 tappedCount (+36);
//   flick: u16 primitiveID, float deltaVector x/y (+28/+32), float releasedPosition (+36/+40),
//          float pressedPosition (+44/+48).
// Positions are in the PS4 touchpad's units (1920 x 943), as the pad reports them. GT7 (its code
// at 0x143360b92, read with RYGT_DIAG_GESTURE=1) acts on a double tap (left / middle / right of the
// pad, from the position's x) and on a horizontal flick (deltaVector x against y).
// DIAG-RT-150: RYGT_DIAG_GESTURE=1 logs the recognizers the game makes, the reports it passes, the
// lifted fingers and the events handed back, with the caller's code bytes. Not built under NDEBUG.
static constexpr int32_t GESTURE_HANDLE = 1;

namespace {
constexpr int32_t TYPE_TAP = 1;
constexpr int32_t TYPE_FLICK = 32;
constexpr int32_t STATE_END = 3;
constexpr std::size_t EVENT_SIZE = 168;

// A tap: lifted within 500 ms, having moved at most 120 units (of 1920); a second tap within 400 ms
// and 200 units of the first counts as a double tap. A flick: lifted within 1 s after moving at
// least 200 units.
constexpr std::uint64_t TAP_MAX_US = 500000;
constexpr float TAP_MAX_MOVE = 120.0f;
constexpr std::uint64_t MULTI_TAP_GAP_US = 400000;
constexpr float MULTI_TAP_MOVE = 200.0f;
constexpr std::uint64_t FLICK_MAX_US = 1000000;
constexpr float FLICK_MIN_MOVE = 200.0f;

struct Finger {
    std::uint8_t id = 0;
    float pressedX = 0, pressedY = 0, x = 0, y = 0;
    std::uint64_t pressedTime = 0, time = 0;
};

// A finger lifted from the touchpad, numbered so each recognizer sees it once.
struct Lift {
    std::uint64_t sequence = 0;
    Finger finger;
};

struct Recognizer {
    int32_t type = 0;
    std::uint8_t maxTapCount = 1;
    std::uint64_t seen = 0; // the last Lift sequence it turned into events
    std::uint32_t nextEventId = 1;
    std::uint8_t tapCount = 0;
    std::uint64_t lastTapTime = 0;
    float lastTapX = 0, lastTapY = 0;
    std::vector<std::array<std::uint8_t, EVENT_SIZE>> events;
};

std::mutex gestureMutex;
std::vector<Finger> fingers;
std::vector<Lift> lifts; // the last few
std::uint64_t liftSequence = 0;
std::map<const void*, Recognizer> recognizers;

template <typename T>
void Put(std::uint8_t* event, std::size_t offset, T value) {
    std::memcpy(event + offset, &value, sizeof(value));
}

#ifndef NDEBUG
bool GestureLog();
#endif

void FollowReport(const PadData& report) {
    std::vector<bool> present(fingers.size(), false);
    const int count = std::min<int>(report.touch_data_touch_num, 2);
    for (int i = 0; i < count; ++i) {
        const std::uint8_t id = i == 0 ? report.touch_data_touch0_id : report.touch_data_touch1_id;
        const float x = i == 0 ? report.touch_data_touch0_x : report.touch_data_touch1_x;
        const float y = i == 0 ? report.touch_data_touch0_y : report.touch_data_touch1_y;
        std::size_t k = 0;
        while (k < fingers.size() && fingers[k].id != id) ++k;
        if (k == fingers.size()) {
            Finger f;
            f.id = id;
            f.pressedX = f.x = x;
            f.pressedY = f.y = y;
            f.pressedTime = f.time = report.timestamp;
            fingers.push_back(f);
            present.push_back(true);
        } else {
            fingers[k].x = x;
            fingers[k].y = y;
            fingers[k].time = report.timestamp;
            present[k] = true;
        }
    }
    for (std::size_t k = fingers.size(); k-- > 0;) {
        if (present[k]) continue;
        Lift lift;
        lift.sequence = ++liftSequence;
        lift.finger = fingers[k];
        lift.finger.time = std::max(lift.finger.time, report.timestamp);
        lifts.push_back(lift);
#ifndef NDEBUG
        if (GestureLog()) {
            const Finger& f = lift.finger;
            std::fprintf(stderr, "[gesture] lift id %u held %llu ms from (%.0f,%.0f) to (%.0f,%.0f)\n", f.id,
                         static_cast<unsigned long long>((f.time - f.pressedTime) / 1000), f.pressedX, f.pressedY, f.x, f.y);
        }
#endif
        fingers.erase(fingers.begin() + static_cast<std::ptrdiff_t>(k));
    }
    if (lifts.size() > 16) lifts.erase(lifts.begin(), lifts.end() - 16);
}

void Recognize(Recognizer& r) {
    r.events.clear();
    for (const Lift& lift : lifts) {
        if (lift.sequence <= r.seen) continue;
        r.seen = lift.sequence;
        const Finger& f = lift.finger;
        const std::uint64_t held = f.time > f.pressedTime ? f.time - f.pressedTime : 0;
        const float dx = f.x - f.pressedX, dy = f.y - f.pressedY;
        const float moved = std::sqrt(dx * dx + dy * dy);
        std::array<std::uint8_t, EVENT_SIZE> e{};
        if (r.type == TYPE_TAP && held <= TAP_MAX_US && moved <= TAP_MAX_MOVE) {
            const float gap = std::hypot(f.x - r.lastTapX, f.y - r.lastTapY);
            const bool again = r.tapCount > 0 && r.tapCount < r.maxTapCount &&
                               f.pressedTime >= r.lastTapTime && f.pressedTime - r.lastTapTime <= MULTI_TAP_GAP_US &&
                               gap <= MULTI_TAP_MOVE;
            r.tapCount = again ? r.tapCount + 1 : 1;
            r.lastTapTime = f.time;
            r.lastTapX = f.x;
            r.lastTapY = f.y;
            Put<std::uint16_t>(e.data(), 24, f.id);
            Put<float>(e.data(), 28, f.x);
            Put<float>(e.data(), 32, f.y);
            Put<std::uint8_t>(e.data(), 36, r.tapCount);
        } else if (r.type == TYPE_FLICK && held <= FLICK_MAX_US && moved >= FLICK_MIN_MOVE) {
            Put<std::uint16_t>(e.data(), 24, f.id);
            Put<float>(e.data(), 28, dx);
            Put<float>(e.data(), 32, dy);
            Put<float>(e.data(), 36, f.x);
            Put<float>(e.data(), 40, f.y);
            Put<float>(e.data(), 44, f.pressedX);
            Put<float>(e.data(), 48, f.pressedY);
        } else {
            continue;
        }
        Put<std::uint32_t>(e.data(), 0, r.nextEventId++);
        Put<std::int32_t>(e.data(), 4, STATE_END);
        Put<std::int32_t>(e.data(), 8, r.type);
        Put<std::uint8_t>(e.data(), 12, 1); // GT7 skips an event whose byte here is 0 (an "is updated" flag)
        Put<std::uint64_t>(e.data(), 16, f.time);
        r.events.push_back(e);
    }
}

#ifndef NDEBUG
bool GestureLog() {
    static const bool on = [] {
        const char* value = std::getenv("RYGT_DIAG_GESTURE");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}

// `size` bytes at `address` as hex, when the pointer looks like guest memory.
void GestureBytes(const char* what, const void* address, std::size_t size) {
    if (reinterpret_cast<std::uintptr_t>(address) < 0x10000) {
        std::fprintf(stderr, "[gesture]   %s %p\n", what, address);
        return;
    }
    char text[3 * 128 + 1] = {};
    const auto* bytes = static_cast<const std::uint8_t*>(address);
    for (std::size_t i = 0; i < size && i < 128; ++i) std::snprintf(text + 3 * i, 4, "%02x ", bytes[i]);
    std::fprintf(stderr, "[gesture]   %s %p: %s\n", what, address, text);
}

// The first `limit` calls of one function, then one in 600 (about every 10 s at 60 fps).
bool GestureSample(std::atomic<int>& calls, int limit) {
    const int call = calls.fetch_add(1);
    return GestureLog() && (call < limit || call % 600 == 0);
}

// The game's code right after its call (what it does with the result), the first `limit` times.
void GestureCaller(const char* what, const void* ret, std::atomic<int>& calls, int limit) {
    if (!GestureLog() || calls.fetch_add(1) >= limit) return;
    std::fprintf(stderr, "[gesture] %s called from %p\n", what, ret);
    for (int part = 0; part < 3; ++part) {
        char label[16];
        std::snprintf(label, sizeof(label), "code+%d", part * 128);
        GestureBytes(label, static_cast<const std::uint8_t*>(ret) + part * 128, 128);
    }
}
#endif
}
static constexpr int SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT = static_cast<int>(0x80D10002);
static constexpr int SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE = static_cast<int>(0x80D10003);
static constexpr int SCE_SYSTEM_GESTURE_ERROR_INDEX_OUT_OF_ARRAY = static_cast<int>(0x80D10005);
static constexpr int SCE_SYSTEM_GESTURE_ERROR_EVENT_DATA_NOT_FOUND = static_cast<int>(0x80D10006);

extern "C" {

int APS5_VABI sceSystemGestureAppendTouchRecognizer(int32_t gesture_handle, SystemGestureTouchRecognizer* recognizer) {
#ifndef NDEBUG
 static std::atomic<int> calls{0};
 if (GestureSample(calls, 16)) std::fprintf(stderr, "[gesture] AppendTouchRecognizer(handle %d, recognizer %p)\n", gesture_handle, static_cast<void*>(recognizer));
#endif
 if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
 return recognizer ? 0 : SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
}

int APS5_VABI sceSystemGestureClose(int32_t gesture_handle) {
    return gesture_handle == GESTURE_HANDLE ? 0 : SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
}

int APS5_VABI sceSystemGestureCreateTouchRecognizer(int32_t gesture_handle, SystemGestureTouchRecognizer* recognizer, int32_t type, const SystemGestureRectangle* rectangle, const void* param) {
#ifndef NDEBUG
    static std::atomic<int> calls{0};
    if (GestureSample(calls, 16)) {
        std::fprintf(stderr, "[gesture] CreateTouchRecognizer(handle %d, recognizer %p, type %d, rectangle %p, param %p)\n", gesture_handle,
            static_cast<void*>(recognizer), type, static_cast<const void*>(rectangle), param);
        if (rectangle != nullptr) GestureBytes("rectangle", rectangle, 16);
        if (param != nullptr) GestureBytes("param", param, 64);
    }
#endif
    (void)rectangle;
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    if (!recognizer) return SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
    std::memset(recognizer, 0, sizeof(*recognizer));
    std::lock_guard lock(gestureMutex);
    Recognizer r;
    r.type = type;
    r.seen = liftSequence; // only fingers lifted from now on
    if (type == TYPE_TAP && param != nullptr) r.maxTapCount = std::max<std::uint8_t>(1, *static_cast<const std::uint8_t*>(param));
    recognizers[recognizer] = r;
    return 0;
}

int APS5_VABI sceSystemGestureFinalizePrimitiveTouchRecognizer(void) {
    return 0;
}

int APS5_VABI sceSystemGestureGetPrimitiveTouchEventByIndex(int32_t gesture_handle, uint32_t index, SystemGesturePrimitiveTouchEvent* event) {
 (void)gesture_handle;
 (void)index;
 (void)event;
 NotImplemented_nid_no_patch(__func__);
 return 0;
}

int APS5_VABI sceSystemGestureGetPrimitiveTouchEventByPrimitiveID(int32_t gesture_handle, uint16_t primitiveId, SystemGesturePrimitiveTouchEvent* event) {
 (void)gesture_handle;
 (void)primitiveId;
 (void)event;
 NotImplemented_nid_no_patch(__func__);
 return 0;
}

int APS5_VABI sceSystemGestureGetPrimitiveTouchEvents(int32_t gesture_handle, SystemGesturePrimitiveTouchEvent* event_buffer, uint32_t capacity_of_buffer, uint32_t* number_of_event) {
 (void)gesture_handle;
 (void)event_buffer;
 (void)capacity_of_buffer;
 (void)number_of_event;
 NotImplemented_nid_no_patch(__func__);
 return 0;
}

int APS5_VABI sceSystemGestureGetPrimitiveTouchEventsCount(int32_t gesture_handle) {
 (void)gesture_handle;
 NotImplemented_nid_no_patch(__func__);
 return 0;
}

int APS5_VABI sceSystemGestureGetTouchEventByEventID(int32_t gesture_handle, const SystemGestureTouchRecognizer* recognizer, uint32_t eventId, SystemGestureTouchEvent* event) {
#ifndef NDEBUG
    static std::atomic<int> callers{0};
    GestureCaller("GetTouchEventByEventID", __builtin_return_address(0), callers, 2);
#endif
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    if (!recognizer || !event) return SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
    std::lock_guard lock(gestureMutex);
    const auto it = recognizers.find(recognizer);
    if (it != recognizers.end()) {
        for (const auto& e : it->second.events) {
            std::uint32_t id;
            std::memcpy(&id, e.data(), sizeof(id));
            if (id == eventId) {
                std::memcpy(event, e.data(), EVENT_SIZE);
                return 0;
            }
        }
    }
    std::memset(event, 0, EVENT_SIZE);
    return SCE_SYSTEM_GESTURE_ERROR_EVENT_DATA_NOT_FOUND;
}

int APS5_VABI sceSystemGestureGetTouchEventByIndex(int32_t gesture_handle, const SystemGestureTouchRecognizer* recognizer, uint32_t index, SystemGestureTouchEvent* event) {
#ifndef NDEBUG
    static std::atomic<int> calls{0};
    if (GestureSample(calls, 4)) std::fprintf(stderr, "[gesture] GetTouchEventByIndex(handle %d, recognizer %p, index %u, event %p)\n", gesture_handle,
        static_cast<const void*>(recognizer), index, static_cast<void*>(event));
#endif
#ifndef NDEBUG
    static std::atomic<int> callers{0};
    GestureCaller("GetTouchEventByIndex", __builtin_return_address(0), callers, 2);
#endif
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    if (!recognizer || !event) return SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
    std::lock_guard lock(gestureMutex);
    const auto it = recognizers.find(recognizer);
    if (it == recognizers.end() || index >= it->second.events.size()) return SCE_SYSTEM_GESTURE_ERROR_INDEX_OUT_OF_ARRAY;
    std::memcpy(event, it->second.events[index].data(), EVENT_SIZE);
    return 0;
}

int APS5_VABI sceSystemGestureGetTouchEvents(int32_t gesture_handle, const SystemGestureTouchRecognizer* recognizer, SystemGestureTouchEvent* event_buffer, uint32_t capacity_of_buffer, uint32_t* number_of_event) {
#ifndef NDEBUG
    static std::atomic<int> callers{0};
    GestureCaller("GetTouchEvents", __builtin_return_address(0), callers, 2);
#endif
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    if (!recognizer || !number_of_event) return SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
    std::lock_guard lock(gestureMutex);
    const auto it = recognizers.find(recognizer);
    const std::size_t have = it == recognizers.end() ? 0 : it->second.events.size();
    const std::uint32_t count = static_cast<std::uint32_t>(std::min<std::size_t>(have, event_buffer ? capacity_of_buffer : 0));
    for (std::uint32_t i = 0; i < count; ++i) std::memcpy(&event_buffer[i], it->second.events[i].data(), EVENT_SIZE);
    if (count == 0 && event_buffer && capacity_of_buffer) std::memset(event_buffer, 0, EVENT_SIZE);
    *number_of_event = count;
    return 0;
}

int APS5_VABI sceSystemGestureGetTouchEventsCount(int32_t gesture_handle, const SystemGestureTouchRecognizer* recognizer) {
#ifndef NDEBUG
    static std::atomic<int> calls{0};
    if (GestureSample(calls, 8)) std::fprintf(stderr, "[gesture] GetTouchEventsCount(handle %d, recognizer %p) #%d\n", gesture_handle,
        static_cast<const void*>(recognizer), calls.load());
#endif
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    if (!recognizer) return SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
    std::lock_guard lock(gestureMutex);
    const auto it = recognizers.find(recognizer);
    const int count = it == recognizers.end() ? 0 : static_cast<int>(it->second.events.size());
#ifndef NDEBUG
    if (count > 0) {
        static std::atomic<int> callers{0};
        GestureCaller("GetTouchEventsCount (events waiting)", __builtin_return_address(0), callers, 2);
    }
#endif
    return count;
}

int APS5_VABI sceSystemGestureGetTouchRecognizerInformation(int32_t gesture_handle, const SystemGestureTouchRecognizer* recognizer, SystemGestureTouchRecognizerInformation* information) {
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    if (!recognizer || !information) return SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
    std::memset(information, 0, sizeof(*information));
    std::lock_guard lock(gestureMutex);
    const auto it = recognizers.find(recognizer);
    if (it != recognizers.end()) information->gesture_type = it->second.type;
    information->rectangle.width = 1920.0f;
    information->rectangle.height = 943.0f;
    return 0;
}

int APS5_VABI sceSystemGestureInitializePrimitiveTouchRecognizer(const void* param) {
#ifndef NDEBUG
    static std::atomic<int> calls{0};
    if (GestureSample(calls, 4)) {
        std::fprintf(stderr, "[gesture] InitializePrimitiveTouchRecognizer(param %p)\n", param);
        if (param != nullptr) GestureBytes("param", param, 64);
    }
#endif
    (void)param;
    std::lock_guard lock(gestureMutex);
    fingers.clear();
    return 0;
}

int32_t APS5_VABI sceSystemGestureOpen(int32_t input_type, const void* param) {
#ifndef NDEBUG
    static std::atomic<int> calls{0};
    if (GestureSample(calls, 4)) {
        std::fprintf(stderr, "[gesture] Open(input type %d, param %p)\n", input_type, param);
        if (param != nullptr) GestureBytes("param", param, 64);
    }
#endif
    (void)input_type;
    (void)param;
    return GESTURE_HANDLE;
}

int APS5_VABI sceSystemGestureRemoveTouchRecognizer(int32_t gesture_handle, SystemGestureTouchRecognizer* recognizer) {
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    if (!recognizer) return SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
    std::lock_guard lock(gestureMutex);
    recognizers.erase(recognizer);
    return 0;
}

int APS5_VABI sceSystemGestureResetPrimitiveTouchRecognizer(int32_t gesture_handle) {
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    std::lock_guard lock(gestureMutex);
    fingers.clear();
    return 0;
}

int APS5_VABI sceSystemGestureResetTouchRecognizer(int32_t gesture_handle, SystemGestureTouchRecognizer* recognizer) {
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    if (!recognizer) return SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
    std::lock_guard lock(gestureMutex);
    const auto it = recognizers.find(recognizer);
    if (it != recognizers.end()) {
        it->second.events.clear();
        it->second.tapCount = 0;
        it->second.seen = liftSequence;
    }
    return 0;
}

int APS5_VABI sceSystemGestureUpdateAllTouchRecognizer(int32_t gesture_handle) {
#ifndef NDEBUG
 static std::atomic<int> calls{0};
 if (GestureSample(calls, 4)) std::fprintf(stderr, "[gesture] UpdateAllTouchRecognizer(handle %d) #%d\n", gesture_handle, calls.load());
#endif
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    std::lock_guard lock(gestureMutex);
    for (auto& [address, r] : recognizers) {
        Recognize(r);
#ifndef NDEBUG
        for (const auto& e : r.events) {
            if (!GestureLog()) break;
            std::fprintf(stderr, "[gesture] FEAT-RT-151 event for recognizer %p (type %d)\n", address, r.type);
            GestureBytes("event", e.data(), 64);
        }
#endif
    }
    return 0;
}

int APS5_VABI sceSystemGestureUpdatePrimitiveTouchRecognizer(int32_t gesture_handle, const void* param) {
#ifndef NDEBUG
    // The per-frame touch input: logged the first few times, then each time its bytes change (a
    // finger on the touchpad), up to 400 lines.
    static std::atomic<int> calls{0};
    static std::atomic<int> changes{0};
    static std::uint8_t last[128] = {};
    const bool sample = GestureSample(calls, 4);
    if (GestureLog() && reinterpret_cast<std::uintptr_t>(param) >= 0x10000) {
        if (std::memcmp(last, param, sizeof(last)) != 0) {
            std::memcpy(last, param, sizeof(last));
            if (changes.fetch_add(1) < 400 || sample) {
                std::fprintf(stderr, "[gesture] UpdatePrimitiveTouchRecognizer(handle %d) #%d, input changed:\n", gesture_handle, calls.load());
                GestureBytes("input", param, 128);
            }
        } else if (sample) {
            std::fprintf(stderr, "[gesture] UpdatePrimitiveTouchRecognizer(handle %d) #%d, input unchanged\n", gesture_handle, calls.load());
        }
    } else if (sample) {
        std::fprintf(stderr, "[gesture] UpdatePrimitiveTouchRecognizer(handle %d, param %p)\n", gesture_handle, param);
    }
#endif
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    if (param == nullptr) return 0;
    struct TouchPadData {
        int32_t padHandle;
        int32_t reportNumber;
        const PadData* reports;
    };
    const auto* data = static_cast<const TouchPadData*>(param);
    if (data->reports == nullptr || data->reportNumber <= 0) return 0;
    std::lock_guard lock(gestureMutex);
    for (int32_t i = 0; i < std::min<int32_t>(data->reportNumber, 64); ++i) FollowReport(data->reports[i]);
    return 0;
}

int APS5_VABI sceSystemGestureUpdateTouchRecognizer(int32_t gesture_handle, SystemGestureTouchRecognizer* recognizer) {
#ifndef NDEBUG
    static std::atomic<int> calls{0};
    if (GestureSample(calls, 4)) std::fprintf(stderr, "[gesture] UpdateTouchRecognizer(handle %d, recognizer %p)\n", gesture_handle, static_cast<void*>(recognizer));
#endif
    if (gesture_handle != GESTURE_HANDLE) return SCE_SYSTEM_GESTURE_ERROR_INVALID_HANDLE;
    if (!recognizer) return SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT;
    std::lock_guard lock(gestureMutex);
    const auto it = recognizers.find(recognizer);
    if (it != recognizers.end()) Recognize(it->second);
    return 0;
}

int APS5_VABI sceSystemGestureUpdateTouchRecognizerRectangle(int32_t gesture_handle, SystemGestureTouchRecognizer* recognizer, const SystemGestureRectangle* rectangle) {
 (void)gesture_handle;
 (void)recognizer;
 (void)rectangle;
 NotImplemented_nid_no_patch(__func__);
 return 0;
}

}
