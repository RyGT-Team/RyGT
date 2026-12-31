// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-300, see ryty_vr.h.

#include "ryty_gpu/ryty_vr_ab.h"
#include "ryty_gpu/ryty_vr_probe.h"
#include "ryty_gpu/ryty_vr_places.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/gt7_race_rate.h"
#include "ryty_vr_programs.h"

#ifdef RYGT_OPENXR

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <map>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <span>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <windows.h>

#include <vk_mem_alloc.h>

#define XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_GRAPHICS_API_D3D11
#include "ryty_gpu/ryty_vr_direct3d.h"
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "common/bindless_switch.h"
#include "common/elf_info.h"
#include "common/slow_stage.h"
#include "common/thread.h"
#include "ryty_gpu/native/entry_hook.h"
#include "ryty_gpu/native/card_trail.h"
#include "ryty_gpu/ryty_vr_cards.h"
#include "ryty_gpu/ryty_vr_color.h"
#include "ryty_gpu/ryty_vr_even.h"
#include "ryty_gpu/ryty_vr_fill.h"
#include "ryty_gpu/ryty_vr_cockpit.h"
#include "ryty_gpu/ryty_vr_focus.h"
#include "ryty_gpu/ryty_vr_in_place.h"
#include "ryty_gpu/ryty_vr_load.h"
#include "ryty_gpu/native/safe_page_snapshot.h"
#include "ryty_gpu/ryty_vr_hud_log.h"
#include "ryty_gpu/ryty_vr_hud_steady.h"
#include "ryty_gpu/ryty_vr_pace.h"
#include "ryty_gpu/ryty_vr_shake.h"
#include "ryty_gpu/ryty_vr_stats.h"
#include "ryty_gpu/ryty_vr_times.h"
#include "ryty_gpu/ryty_sophy.h"
#include "core/memory.h"
#include "video_core/amdgpu/draw_pipe.h"
#include "video_core/renderer_vulkan/card_writes.h"
#include "video_core/renderer_vulkan/shader_work.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/host_shaders/vr_aa_comp.h"
#include "video_core/host_shaders/vr_focus_aa_comp.h"
#include "video_core/host_shaders/vr_focus_comp.h"
#include "video_core/host_shaders/vr_panel_comp.h"

namespace Vulkan {
// ryty_game_patch.cpp
bool RytyGt7RaceOnTrack(); // a race, from its countdown to its finish, its pause menu included
u64 RytyGt7RaceFrames(); // the race module's frames so far
void RytyGt7SetPlayerCar(s32 code); // DIAG-GT7-811
}

#ifdef RYGT_VR_DEV
/// DIAG-GT7-454: the far shadow maps made last, for the word `farmap`.
static std::mutex g_far_mutex;
static std::vector<std::pair<u64, u32>> g_far_maps; // read by the scene, newest use last
void RytyVrNoteFarMap(u64 image, u32 side) {
    std::scoped_lock lock{g_far_mutex};
    if (!g_far_maps.empty() && g_far_maps.back().first == image) return;
    std::erase_if(g_far_maps, [&](const auto& one) { return one.first == image; });
    g_far_maps.emplace_back(image, side);
    if (g_far_maps.size() > 2) g_far_maps.erase(g_far_maps.begin());
}
#endif

namespace Vulkan::RytyVr {

void UseOneCpuHalf(bool one); // PERF-GT7-307
std::optional<FocusShown> AimSharpView();
u32 EyePixels();
void SetEffectsPicture(int steps); // GFX-GT7-795, below
namespace {

template <typename... Args>
void Log(const char* format, Args... args) {
    char line[512];
    if constexpr (sizeof...(args) == 0) {
        std::snprintf(line, sizeof(line), "%s", format);
    } else {
        std::snprintf(line, sizeof(line), format, args...);
    }
    std::fprintf(stderr, "[vr] %s\n", line);
    std::fflush(stderr);
}

#ifdef RYGT_VR_DEV
/// Development builds: SHADGT_VR_TEST names a file, read four times a second, that holds words:
/// "keep" never turns stereo off, "off" turns it off, "shots" writes the headset's pictures beside it.
float Jitter();
std::atomic<u64> g_run_steps{0}; ///< steps since the race's clock runs
bool Dev(const char* word) {
    static const char* const path = std::getenv("SHADGT_VR_TEST");
    if (!path) {
        return false;
    }
    static std::mutex mutex;
    static std::string words;
    static std::chrono::steady_clock::time_point read{};
    std::scoped_lock lock{mutex};
    if (const auto now = std::chrono::steady_clock::now();
        now - read > std::chrono::milliseconds(250)) {
        read = now;
        words.clear();
        if (std::FILE* file = std::fopen(path, "rb")) {
            char text[1024]{};
            words.assign(text, std::fread(text, 1, sizeof(text) - 1, file));
            std::fclose(file);
        }
    }
    return words.find(word) != std::string::npos;
}
#else
constexpr bool Dev(const char*) {
    return false;
}
#endif

using Places::At; // FEAT-GT7-820: an address of 1.71 -> of the update that runs
/// For what is no address: offsets in the game's objects and bytes of ours that differ in 1.73.
bool Is173() {
    return Places::Running() == Places::Update::V173;
}

// GT7 1.71 (CUSA24769), addresses in its eboot.
constexpr u64 kPoseGetter = 0x3456bf0;
constexpr u64 kSwitch = 0x30550c0;
// Variables read in every frame: the running update's own addresses once MovePlaces was called.
u64 kEyeFov = 0x640c1b0;      // left eye, then right: left, right, up, down tangents
u64 kFovHeight = 0x640c1d0;   // (up - down) / 2
u64 kEyePictures = 0x62df3e0; // three descriptors of 0x40 bytes, used in turn
u64 kManager = 0x6da01e8;     // -> object, +0xc8 -> the frame manager
u64 kVrOn = 0x62df608, kVrFlat = 0x62df609, kNoHeadset = 0x62df60a;
void MovePlaces() {
    for (u64* const place : {&kEyeFov, &kFovHeight, &kEyePictures, &kManager, &kVrOn, &kVrFlat, &kNoHeadset}) {
        *place = At(*place);
    }
}
// In the frame manager: the requests its loop takes, and the state that guards them.
constexpr u64 kState = 0x160, kDisplayRequest = 0x164, kNoHeadsetRequest = 0x174;

/// What the game's pose getter answers.
struct GamePose {
    float position[4];
    float rotation[4];
};
struct GamePoses {
    GamePose device, left, right, head;
    u64 reprojection[2];
    u8 position_tracked;
    u8 tracked;
};
static_assert(offsetof(GamePoses, left) == 0x20 && offsetof(GamePoses, head) == 0x60 &&
              offsetof(GamePoses, position_tracked) == 0x90);

struct Views {
    std::array<XrPosef, 2> eye{};
    std::array<XrFovf, 2> fov{};
    XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    XrVector3f gaze{0, 0, -1}; ///< where the eyes look, seen from the head
    bool gaze_valid = false;
    bool valid = false;
    XrTime time = 0; ///< what the head was located for
    XrTime newest_time = 0; ///< what the newest place of the head was for when the game took one (PERF-GT7-875)
    u64 steps = 0;   ///< the race's steps when the game took it
    u32 middle = 0;  ///< how often the middle had been set when the head was located
    u64 asked = 0;   ///< the refresh during which the head was located (PERF-GT7-955)
#ifdef RYGT_VR_DEV
    u64 picture = 0; ///< DIAG-GT7-873: its number in the log of the display's panels
    std::array<double, 7> stage{}; ///< DIAG-GT7-971: when each stage of the picture was reached, ms
#endif
};
std::atomic<u64> g_steps_taken{}; // the race's, so far
#ifdef RYGT_VR_DEV
/// DIAG-GT7-971: how long a picture of the race takes from its step to the headset, stage by stage.
double StageNow() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
std::array<std::atomic<double>, 64> g_step_at{}; // by the step's number
std::atomic<double> g_build_sum{};               // the game's own building, all pictures
std::atomic<u32> g_builds{};
std::atomic<double> g_wait_at{}, g_state_at{};   // the render thread: begins to wait for the card and the recorder; has the update's state
#endif

/// FEAT-GT7-1195: the game makes a picture for every second refresh now. The headset's thread says so.
std::atomic<bool> g_every_second{};
bool g_half_rate_possible = false; // the game's update loop is hooked (HookUpdateLoop, before the headset's thread starts)

/// GFX-GT7-368 (SHADGT_VR_EVEN=0: off): the race's steps and the refresh a picture is shown at go together.
bool EvenMotion() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_EVEN");
        return !env || env[0] != '0';
    }();
    return on;
}

u8* g_game{};                  // the game's address 0, once its code was checked
std::atomic<bool> g_running{}; // the session shows frames
std::atomic<bool> g_recentre_asked{}; // FEAT-GT7-789

std::mutex g_views_mutex;
Views g_views;                     // the newest from the headset
std::atomic<float> g_frame_jitter_x{}, g_frame_jitter_y{}; // GFX-GT7-366: the frame now recorded, of the eye picture
std::array<Views, 3> g_drawn_with; // by eye picture: what the game was told for it

/// PERF-GT7-875 (SHADGT_VR_HEAD_AT_SHOW=0: off): the head at the refreshes a picture begun now can be shown at. The newest place
/// is for a fixed time after the headset's last refresh, but which refresh the picture gets is settled by its steps: the
/// head's age changed by whole refreshes from picture to picture (7 to 8 ms give or take), and near things trembled.
bool HeadAtShow() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_HEAD_AT_SHOW"); // 7.8 to 8.2 ms give or take without, 4.4 to 4.8 with it
        return !env || env[0] != '0';
    }();
    return on;
}
struct HeadsAhead {
    struct Place {
        XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
        std::array<XrPosef, 2> eye{};
        XrTime time = 0;
    };
    bool valid = false;
    s64 first = 0; ///< the refresh of places[0], one more for each after it
    s64 delay = 0; ///< refreshes from a picture's steps to showing it, when these were made
    std::array<Place, 6> places{};
};
HeadsAhead g_heads_ahead; // under g_views_mutex

/// PERF-GT7-957 (SHADGT_VR_HEAD_EVEN=0: off): Varjo's runtime tells where the head is now, whatever time it is asked for (PERF-GT7-955), so
/// the table above holds one place six times. The race's steps and the headset's refreshes tick on clocks of their own: a picture took a place
/// of the same refresh as its step, or of the next one, by chance, and the car's inside jumped to and fro by a refresh of the head's way even
/// at 90 pictures a second. Now the place is that of a fixed number of refreshes from the step: every picture's is equally old when shown.
struct HeadsAsked {
    std::array<Views, 16> places{}; ///< by refresh, the shake left out; written by the headset's thread
    bool ignored = false;           ///< the runtime was seen not to keep to the time; till then the table above, which has the newest place
    // The rest is PoseHook's.
    s64 gap = 0; ///< from a picture's step to the refresh of its place
    s64 delay_was = 0;
    bool known = false;
    std::array<s64, 180> seen{}; ///< by picture: the refresh that asked last, less the step
    u32 count = 0;

    void Start(s64 from) {
        gap = from, count = 0, known = true;
    }
    /// The n-th least one of the last pictures.
    s64 Least(u32 n, u32 pictures) const {
        std::array<s64, 4> least;
        least.fill(std::numeric_limits<s64>::max());
        for (u32 i = 0; i < std::min(count, pictures); ++i) {
            s64 one = seen[(count - 1 - i) % seen.size()];
            for (s64& kept : least)
                if (one < kept) std::swap(one, kept);
        }
        return least[n - 1];
    }
    /// The place for that step; `newest`: the refresh that asked last; `delay`: refreshes from a step to showing it. None: the newest one is
    /// to be used. The gap is the least distance that keeps coming: a late refresh or two must not make every place older for seconds.
    const Views* For(u64 step, const Views& newest, s64 delay) {
        const s64 now = s64(newest.asked) - s64(step), later = delay - delay_was;
        delay_was = delay;
        if (!known || now < gap - 3 || now > gap + 3) Start(now); // (a pause: the race stands, the refreshes go on)
        seen[count++ % seen.size()] = now;
        if (later != 0 && later >= -3 && later <= 3 && Least(1, 3) == gap + later) {
            Start(gap + later); // the picture is shown that much later or sooner from now on: its place is as old as before, and nothing jumps
        } else if (const s64 low = Least(4, 90); low < gap) {
            gap = low;
        } else if (const s64 high = Least(2, u32(seen.size())); count >= seen.size() && high > gap) {
            gap = high;
        }
        const u64 want = u64(s64(step) + gap);
        const Views& one = places[want % places.size()];
        return one.valid && one.asked == want && one.middle == newest.middle ? &one : nullptr;
    }
};
HeadsAsked g_heads_asked; // under g_views_mutex
bool HeadEven() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_HEAD_EVEN");
        return !env || env[0] != '0';
    }();
    return on && Ab::Side('E');
}

/// Asks the game for its headset-less VR mode or for its normal one, the way its own switch
/// (0x30550c0) does; its frame loop takes the request at its next frame.
bool RequestStereo(bool on) {
    u8* const object = *reinterpret_cast<u8**>(g_game + kManager);
    u8* const manager = object ? *reinterpret_cast<u8**>(object + 0xc8) : nullptr;
    if (!manager) {
        return false;
    }
    const auto request = [&](u64 at) {
        return std::atomic_ref<s32>{*reinterpret_cast<s32*>(manager + at)};
    };
    const s32 display = request(kDisplayRequest).load();
    if ((display != -1 && display != 0) || request(0x16c).load() != -1 ||
        request(0x170).load() != -1) {
        return false; // another change of the display is asked for
    }
    std::atomic_ref<u8> state{manager[kState]};
    u8 idle = 0;
    if (!state.compare_exchange_strong(idle, u8{1})) {
        return false;
    }
    // A display request left at 0 is taken after this one and turns VR off again.
    request(kDisplayRequest).store(-1);
    request(kNoHeadsetRequest).store(on ? 1 : 0);
    state.store(2);
    Log("asked the game to turn stereo %s", on ? "on" : "off");
    return true;
}

// Frames whose end the game was told of before the GPU got there.
std::mutex g_ends_mutex;
std::condition_variable g_ends_cv;
u64 g_ends_early{};
std::atomic<u64> g_frames_begun{};
u64 g_ends_done{};
u64 g_ends_recorded{}; // PERF-GT7-397
bool g_end_may_be_early{}; // one per frame the game builds in stereo

// PERF-GT7-316 (SHADGT_VR_LATE_COMPLETION=1): the end interrupt lets the game's submit thread go on, but in
// the game it also means "the GPU is finished": the interrupt thread frees the frame's two arenas, the submit
// thread then raises the completed-frame numbers, runs listeners and drops the frame's context (two more
// arenas). Freed 2 MB chunks go to whoever asks next, so labels of the frame the GPU still drew landed in new
// command lists. Here an early end only releases the submit thread. The rest, the frame's completion, runs on
// the submit thread once the GPU is done: while it waits for the next frame, else right after that one's
// submit. The frame after that is not begun before, so no more memory is in use than without this.
struct LateCompletion {
    bool ready{}; ///< set before the game runs
    u8* game{};
    // Under g_ends_mutex.
    u64 ends_seen{};                           ///< early ends the interrupt thread has met
    bool end_early{};                          ///< the newest end was early
    std::vector<std::pair<u64, u64*>> frames;  ///< early end, the game's render frame
    u64 held{}, completed{}, builder_needs{};  ///< counts of completions
    u64 builder_recorded{};                    ///< PERF-GT7-397: the early end to be recorded before it builds
    // The submit thread's.
    bool waiting{};
    u64 end{}, context{}, numbers[2]{};
    void* loop{};
    u64(PS4_SYSV_ABI* build)(void*, void*){};
};
LateCompletion g_late;

/// PERF-GT7-397. It was off from FIX-GT7-443 on, for surfaces out of place for one picture: the game wrote a frame while
/// the card was still at the one whose memory it takes over. AwaitBuild waits for that one's copies and compute lists
/// now (PERF-GT7-763, 764), and none was seen in 250 s of races (PERF-GT7-769). SHADGT_VR_BUILD_EARLY=0: off.
bool BuildsEarly() {
#ifdef RYGT_VR_DEV
    if (Dev("buildearly")) return true;
    if (Ab::g_on && Ab::g_what == 'b') return Ab::Side('b'); // DIAG-GT7-760
#endif
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_BUILD_EARLY");
        const char* const copied = std::getenv("SHADGT_GT7_FRAME_COPY"); // without the copy the card reads the game's memory
        return !(env && env[0] == '0') && !(copied && *copied && std::atoi(copied) < 2);
    }();
    return on;
}

template <typename... Args>
u64 CallGame(u64 address, Args... args) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(Args...)>(g_late.game + At(address))(args...);
}

/// Submit thread: what the game does when a frame is finished. `wait`: for the GPU; else only if it is done.
void CompleteLate(bool wait) {
    LateCompletion& l = g_late;
    if (!l.waiting) {
        return;
    }
    u64* frame = nullptr;
    {
        std::unique_lock lock{g_ends_mutex};
        const auto done = [&] { return g_ends_done >= l.end; };
        if (!wait && !done()) {
            return;
        }
        // Not for good: a lost device signals nothing any more.
        if (!g_ends_cv.wait_for(lock, std::chrono::seconds(5), done)) {
            Log("the GPU did not finish a frame in 5 s; the game goes on");
            CardTrail::Report("a frame took 5 s"); // DIAG-GT7-737
            const u32 read = CardWrites::TellLargest( // DIAG-GT7-460: before a reset clears them
                [](void* to, const void* from, size_t bytes) { return Core::RytyMemory::GuardedCopy(to, from, bytes); },
                [](const CardWrites::IndirectDraw& draw, const std::array<u32, 5>& words) {
                    Log("  frame %llu, vs %llx, arguments %llx: %u indices, %u instances, first %u %u %u",
                        static_cast<unsigned long long>(draw.frame), static_cast<unsigned long long>(draw.vertex_program),
                        static_cast<unsigned long long>(draw.arguments), words[0], words[1], words[2], words[3], words[4]);
                });
            Log("  the largest of %u draws the GPU was not done with, with the arguments it wrote as they are in video memory", read);
        }
        for (auto it = l.frames.begin(); it != l.frames.end(); ++it) {
            if (it->first == l.end) {
                frame = it->second;
                l.frames.erase(it);
                break;
            }
        }
    }
    l.waiting = false;
    if (frame) { // 0x1796c6d to 0x1796df8
        std::atomic_ref<u64> head{frame[9]};
        u64 list = head.load();
        while (list >= 0x10000 && !head.compare_exchange_weak(list, u16(list + 1))) {
        }
        while (list >= 0x10000) {
            const u64* const node = reinterpret_cast<const u64*>(s64(list) >> 16);
            list = node[0];
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(node[1])(node[2]);
        }
        CallGame(0x1782690, frame + 4);
        CallGame(0x1782690, frame);
    }
    u8* const game = l.game;
    CallGame(0x3d57ef0, game + At(0x68471e8)); // 0x333c0f0, with the numbers of this frame
    std::memcpy(game + At(0x6847240), l.numbers, sizeof(l.numbers));
    CallGame(0x3d57fd0, game + At(0x68471f0));
    CallGame(0x3d57f10, game + At(0x68471e8));
    CallGame(0x3025db0, l.context); // 0x305436a to 0x30543a2
    CallGame(0x304d780, u64{3});
    CallGame(0x304cdb0, game + At(0x67f2870), game + At(0x304ced0));
    void* const object = *static_cast<void**>(l.loop);
    (*reinterpret_cast<u64(PS4_SYSV_ABI***)(void*)>(object))[0xa8 / 8](object);
    CallGame(0x30628d0);
    CallGame(0x3025e40);
    CallGame(0x3025f10);
    {
        std::scoped_lock lock{g_ends_mutex};
        ++l.completed;
    }
    g_ends_cv.notify_all();
}

/// Interrupt thread, at a frame's end, before the submit thread hears of it.
void PS4_SYSV_ABI LateEndHook(u64* frame) {
    std::scoped_lock lock{g_ends_mutex};
    LateCompletion& l = g_late;
    l.end_early = g_ends_early != l.ends_seen;
    l.ends_seen = g_ends_early;
    if (l.end_early) {
        l.frames.emplace_back(l.ends_seen, frame);
    }
}
/// Interrupt thread, after it: leave the frame's memory alone?
u64 PS4_SYSV_ABI LateKeepHook(u64* frame) {
    std::scoped_lock lock{g_ends_mutex};
    // The submit thread may have completed it by now; then it is not to be freed here either.
    return g_late.end_early ? 1 : 0;
}
/// Submit thread: a frame was submitted, its end is awaited. First the one before it.
u64 PS4_SYSV_ABI LateWaitHook() {
    RYVR_TIME('m');
    CompleteLate(true);
    RYVR_TIME('M');
    const u64 result = CallGame(0x179bf00);
    RYVR_TIME('n');
    return result;
}
/// Submit thread: the completed-frame numbers.
void PS4_SYSV_ABI LateNumbersHook() {
    bool early;
    {
        std::scoped_lock lock{g_ends_mutex};
        early = g_late.end_early;
        g_late.end = g_late.ends_seen;
    }
    if (!early) {
        CallGame(0x333c0f0);
        return;
    }
    std::memcpy(g_late.numbers, g_late.game + At(0x6847230), sizeof(g_late.numbers));
    g_late.waiting = true;
}
/// Submit thread: the rest of the completion. Not 0: later.
u64 PS4_SYSV_ABI LateContextHook(u64 context, void* loop) {
    if (!g_late.waiting) {
        return 0;
    }
    g_late.context = context;
    g_late.loop = loop;
    std::scoped_lock lock{g_ends_mutex};
    ++g_late.held;
    return 1;
}
/// PERF-GT7-1189 (SHADGT_VR_POP_WAKE=1): with the card still at the last frame, the submit thread sees the next built one only when its timed wait
/// runs out, some 0.6 ms late. With 1 the builder wakes it. Off: no more
/// pictures and the head in them no younger, with and without room on the card (27 Dec). 2: the next frame waits for the card: 9 to 11 % fewer.
int PopWakes() {
    static const int mode = [] {
        const char* const env = std::getenv("SHADGT_VR_POP_WAKE");
        return env && env[0] >= '0' && env[0] <= '2' ? env[0] - '0' : 0;
    }();
    return Ab::Side('~') ? mode : 0;
}
u64 g_builds_done{}; ///< g_ends_mutex
#ifdef RYGT_VR_DEV
std::atomic<s64> g_build_done_ns{}; ///< DIAG-GT7-1190
#endif
/// Submit thread: takes the next built frame. Taking it lets the builder begin another.
u64 PS4_SYSV_ABI LatePopHook(u8* queue, void* out) {
    RYVR_TIME('x', u64(g_late.waiting));
    const auto filled = [&] { // a frame is there, or the queue is closed
        return static_cast<volatile u8*>(queue)[0x19] != 0 || static_cast<volatile u8*>(queue)[0x1b] != 0;
    };
#ifdef RYGT_VR_DEV
    const bool waits = g_late.waiting && !filled();
    const s64 waits_from = std::chrono::steady_clock::now().time_since_epoch().count();
#endif
    const int mode = PopWakes();
    const bool wakes = mode == 1;
    u64 seen = 0;
    if (wakes && g_late.waiting) {
        std::scoped_lock lock{g_ends_mutex};
        seen = g_builds_done;
    }
    if (mode == 2 && g_late.waiting) { // not for good: a stall, a lost device
        std::unique_lock lock{g_ends_mutex};
        g_ends_cv.wait_for(lock, std::chrono::milliseconds(20), [] { return g_ends_done >= g_late.end; });
    }
    while (g_late.waiting && !filled()) {
        CompleteLate(false);
        if (g_late.waiting) {
            std::unique_lock lock{g_ends_mutex};
            g_ends_cv.wait_for(lock, std::chrono::microseconds(200), [&] { return g_ends_done >= g_late.end || (wakes && g_builds_done != seen); });
            seen = g_builds_done; // (the game's build puts the frame into the queue before it returns)
        }
    }
#ifdef RYGT_VR_DEV
    if (waits && g_late.waiting) { // DIAG-GT7-1190: how long after the build's end the frame is taken, when that is what ended the wait
        static std::array<std::array<double, 3>, 2> sums{};
        const s64 now = std::chrono::steady_clock::now().time_since_epoch().count(), done = g_build_done_ns.load(std::memory_order_acquire);
        auto& sum = sums[wakes];
        if (done > waits_from) sum[0] += 1, sum[1] += double(now - done) * 1e-3, sum[2] = std::max(sum[2], double(now - done) * 1e-3);
        if (static u32 count = 0; ++count % 400 == 0) {
            Log("DIAG-GT7-1190: a built frame was taken after, on average and at most: woken %.0f, %.0f us (%.0f times); by the clock %.0f, %.0f us (%.0f times)",
                sums[1][1] / std::max(1.0, sums[1][0]), sums[1][2], sums[1][0], sums[0][1] / std::max(1.0, sums[0][0]), sums[0][2], sums[0][0]);
            sums = {};
        }
    }
#endif
    if (static_cast<volatile u8*>(queue)[0x1b] != 0) {
        CompleteLate(true);
    }
    {
        std::scoped_lock lock{g_ends_mutex};
        g_late.builder_needs = g_late.held;
        g_late.builder_recorded = g_ends_early;
    }
    const u64 result = CallGame(0x304f400, queue, out);
    RYVR_TIME('X');
    return result;
}
std::atomic<bool> g_no_runs{}; ///< PERF-GT7-426
/// Submit thread, PERF-GT7-425: a built frame is at hand. The game submits it only `ticks` refreshes after `from`,
/// the refresh its build began with. A frame a little late thus waited for the next refresh with the recorder and
/// the card idle, up to 12 ms, several times a second in Tokyo. The game's update and its flips keep to the
/// refreshes by themselves, so in stereo it goes at once. SHADGT_VR_SUBMIT_AT_ONCE=0: as before.
u64 PS4_SYSV_ABI SubmitTickHook(int ticks, u64 from) {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_SUBMIT_AT_ONCE");
        return !(env && env[0] == '0');
    }();
    const bool at_once = on && EndsAtDecode() && !Dev("tickwait");
#ifdef RYGT_VR_DEV
    // The words "tickwait" and "noruns" (PERF-GT7-426): as before. Frames a second of each stretch, to compare within a run.
    const int words = Dev("tickwait") + 2 * Dev("noruns") + 4 * Dev("carmid") + 8 * (Dev("carfine") + 2 * Dev("carlow") + 4 * Dev("carmix"));
    g_no_runs.store(words & 2, std::memory_order_relaxed);
    static int was = 0;
    static u64 frames = 0, early = 0;
    static auto since = std::chrono::steady_clock::now();
    ++frames;
    early += *reinterpret_cast<volatile u64*>(g_late.game + At(0x6d8c830)) - from < u64(std::max(ticks, 0));
    if (words != was) {
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - since).count();
        static constexpr const char* names[]{"-", "tickwait", "noruns", "both", "carmid", "5", "6", "7", "carfine", "9", "10", "11", "12", "13", "14", "15", "carlow",
            "17", "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30", "31", "carmix"};
        Log("submit at once %s: %llu frames in %.2f s, %.1f a second; %llu came before their tick (of %d)",
            names[was], static_cast<unsigned long long>(frames), seconds, double(frames) / seconds,
            static_cast<unsigned long long>(early), ticks);
        was = words, frames = early = 0, since = now;
    }
#endif
    return at_once ? 0 : CallGame(0x3454b70, ticks, from);
}
/// Until the card and the recorder have what the next frame's build takes over.
void AwaitBuild() {
    std::unique_lock lock{g_ends_mutex};
    g_ends_cv.wait_for(lock, std::chrono::seconds(6),
                       [] {
                           // PERF-GT7-397: the card's last work on a frame no longer holds the one after the next
                           // up: its arenas stay until it is done, and what the recorder copied it has copied.
                           return g_late.completed >= g_late.builder_needs ||
                                  (BuildsEarly() && g_late.completed + 1 >= g_late.builder_needs &&
                                   g_ends_recorded >= g_late.builder_recorded);
                       });
}
/// Render thread: takes the update's newest state, to build a frame of it. FIX-GT7-435: the wait comes first. The
/// update may go on only when the build has begun (semaphore +0x330, signalled at 0x304f6e9). Waiting with the state
/// in hand held it up to a refresh, and once builds were shorter than its own turn it missed one refresh, thus one
/// step of the race, for each picture that took two. A state left in the queue it replaces by a newer one instead.
/// SHADGT_VR_WAIT_FIRST=0, or the word "waitafter": as before.
u64 PS4_SYSV_ABI LateStateHook(u8* queue, void* out) {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_WAIT_FIRST");
        return !(env && env[0] == '0');
    }();
#ifdef RYGT_VR_DEV
    g_wait_at.store(StageNow(), std::memory_order_relaxed);
#endif
    if (on && !Dev("waitafter")) {
        AwaitBuild();
    }
    const u64 result = CallGame(0x304f400, queue, out);
#ifdef RYGT_VR_DEV
    g_state_at.store(StageNow(), std::memory_order_relaxed);
    HudLog::StateTaken(); // DIAG-GT7-877
#endif
    return result;
}
void TellBuilt() { // PERF-GT7-1189
    {
        std::scoped_lock lock{g_ends_mutex};
        ++g_builds_done;
    }
    if (PopWakes() == 1) g_ends_cv.notify_all();
}
/// Render thread: begins to build a frame.
u64 PS4_SYSV_ABI LateBuildHook(void* loop, void* entry) {
    AwaitBuild(); // has waited already, unless LateStateHook is off
    RYVR_TIME('B');
    static const unsigned slow_us = Common::SlowSetting("SHADGT_SLOW_SUBMIT"); // DIAG-GT7-322
    if (slow_us) [[unlikely]] {
        Common::SpinFor(std::chrono::microseconds{slow_us});
    }
#ifdef RYGT_VR_DEV
    const double from = StageNow();
    const u64 built = g_late.build(loop, entry);
    g_build_done_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_release);
    TellBuilt();
    g_build_sum.store(g_build_sum.load(std::memory_order_relaxed) + StageNow() - from, std::memory_order_relaxed), g_builds.fetch_add(1, std::memory_order_relaxed);
    return built;
#else
    const u64 built = g_late.build(loop, entry);
    TellBuilt();
    return built;
#endif
}

/// The game begins to build a frame: not before the GPU is done with the frame whose memory it takes.
void WaitForEarlyEnds() {
    if (g_late.ready) { // LateBuildHook has waited
        g_frames_begun.fetch_add(1, std::memory_order_relaxed);
        std::scoped_lock lock{g_ends_mutex};
        g_end_may_be_early = true;
        return;
    }
    g_frames_begun.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock lock{g_ends_mutex};
    g_end_may_be_early = true;
    const u64 wanted = g_ends_early;
    // Never waits for good: a lost device signals nothing any more.
    g_ends_cv.wait_for(lock, std::chrono::milliseconds(500), [&] { return g_ends_done >= wanted; });
}

using PoseGetter = u64(PS4_SYSV_ABI*)(GamePoses*, s32, u64);
PoseGetter g_pose_getter{};

u64 PS4_SYSV_ABI PoseHook(GamePoses* out, s32 index, u64 time) {
    const u64 result = g_pose_getter(out, index, time);
    if (!g_game || g_game[kNoHeadset] != 1 || index < 0 || index > 2) {
        return result;
    }
    RYVR_TIME('h', index);
    WaitForEarlyEnds();
    RYVR_TIME('H', index); // a frame starts
    // Stereo left on while a race is torn down lost the GPU device (an invalid read, in the second
    // the race ended): off as soon as the race module stands still or the race is over. Not for the
    // pause menu: going off in the moment it opened lost the device too.
    static u64 race_frames = 0;
    static u32 still = 0;
    const u64 frames = RytyGt7RaceFrames();
    still = frames == race_frames ? still + 1 : 0;
    race_frames = frames;
    if (((still >= 3 && still % 3 == 0) || !RytyGt7RaceOnTrack()) && !Dev("keep")) {
        RequestStereo(false);
    }
    std::unique_lock lock{g_views_mutex};
    g_drawn_with[index] = g_views;
    // The race steps on a thread of its own and each picture shows a later step than the one before, but the
    // count read here can still lack it (GFX-GT7-368; it fits the camera's way in 2499 of 2500 pictures).
    static u64 steps = 0;
    const u64 now = g_steps_taken.load(std::memory_order_relaxed);
    const u64 before = steps;
    static u64 now_was = 0;
    static u32 stands = 0; // pictures without a step of the race: in its pause menu the count below goes up and back again
    stands = now == now_was ? stands + 1 : 0, now_was = now;
    // FEAT-GT7-1195: at half the rate the race takes two steps a picture, never one: a count one on lacks this picture's own.
    steps = steps > now + 3 ? now : stands <= 1 && EverySecond() ? std::max(now, steps + 2) : std::max(now, steps + 1);
    // What it is too far ahead sticks there (one now and then, up to four after the pause menu): after half a second it is the count's again.
    static u32 ahead = 0;
    ahead = EverySecond() && stands == 0 && steps > now ? ahead + 1 : 0;
    if (ahead >= 23) steps = now, ahead = 0;
#ifdef RYGT_VR_DEV
    // RYGT_TEST_LATE=<of 1000 pictures>: so many come 8 to 45 ms late (RYGT_TEST_LATE_MS=<most>), as on a busy computer (PERF-GT7-961). Over
    // some 25 ms the race itself loses steps, and every way of showing it jumps.
    static const u32 late_ones = std::getenv("RYGT_TEST_LATE") ? u32(std::strtoul(std::getenv("RYGT_TEST_LATE"), nullptr, 10)) : 0;
    static const u32 late_most = std::getenv("RYGT_TEST_LATE_MS") ? u32(std::clamp(std::strtoul(std::getenv("RYGT_TEST_LATE_MS"), nullptr, 10), 9ul, 200ul)) - 7 : 38;
    if (static u32 dice = 1; late_ones != 0) {
        dice = dice * 1664525 + 1013904223;
        if ((dice >> 8) % 1000 < late_ones) lock.unlock(), std::this_thread::sleep_for(std::chrono::milliseconds(8 + (dice >> 20) % late_most)), lock.lock();
    }
#endif
    if (steps > before) SetEffectsPicture(static_cast<int>(std::min<u64>(steps - before, 6))); // GFX-GT7-795
    Views& views = g_drawn_with[index];
    views.steps = steps;
    views.newest_time = views.time;
    if (g_heads_ahead.valid && Ab::Side('5')) { // a refresh outside the table gets its nearest end: no jump back to the other way
        const s64 at = s64(steps) + g_heads_ahead.delay - g_heads_ahead.first;
        const HeadsAhead::Place& place = g_heads_ahead.places[size_t(std::clamp<s64>(at, 0, s64(g_heads_ahead.places.size()) - 1))];
        views.head = place.head, views.eye = place.eye, views.time = place.time;
        if (stands >= 5) {
            g_heads_asked.known = false;
        } else if (g_heads_asked.ignored) {
            const Views* const even = g_heads_asked.For(steps, g_views, g_heads_ahead.delay);
            if (even && HeadEven()) views.head = even->head, views.eye = even->eye, views.asked = even->asked;
        }
    }
    // The refresh that asked, for the log: from asking to it are some 25 ms more.
    if (g_heads_asked.ignored) views.time = g_views.time - XrTime(double(g_views.asked - views.asked) * 1e9 / 90.0) - 20'000'000;
#ifdef RYGT_VR_DEV
    views.picture = HudLog::NotePicture();
    views.stage = {g_step_at[steps % g_step_at.size()].load(std::memory_order_relaxed), g_wait_at.load(std::memory_order_relaxed), g_state_at.load(std::memory_order_relaxed), StageNow()};
    HudLog::CheckSteps(steps); // DIAG-GT7-877
#endif
    if (!views.valid || Dev("nopose")) {
        return result; // the game's own fixed pose
    }
    const auto put = [](GamePose& to, const XrPosef& from) {
        to = {{from.position.x, from.position.y, from.position.z, 1.0f},
              {from.orientation.x, from.orientation.y, from.orientation.z, from.orientation.w}};
    };
    put(out->device, views.head);
    put(out->head, views.head);
    put(out->left, views.eye[0]);
    put(out->right, views.eye[1]);
    out->position_tracked = 1;
    out->tracked = 1;
#ifdef RYGT_VR_DEV
    if (Dev("norot")) {
        for (GamePose* pose : {&out->device, &out->left, &out->right, &out->head}) {
            pose->rotation[0] = pose->rotation[1] = pose->rotation[2] = 0.0f, pose->rotation[3] = 1.0f;
        }
    }
    if (Dev("headswing")) { // the head turns 20 degrees to each side, in 2.4 seconds there and back
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const float half = 0.175f * float(std::sin(t * 2.6));
        for (GamePose* pose : {&out->device, &out->left, &out->right, &out->head}) {
            pose->rotation[0] = pose->rotation[2] = 0.0f, pose->rotation[1] = std::sin(half), pose->rotation[3] = std::cos(half);
        }
    }
    if (Dev("nofov")) {
        return 1;
    }
#endif
    // The frame loop set its fixed field of view just before this call and reads it after.
    float tangents[2][4];
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrFovf& fov = views.fov[eye];
        tangents[eye][0] = std::tan(fov.angleLeft);
        tangents[eye][1] = std::tan(fov.angleRight);
        tangents[eye][2] = std::tan(fov.angleUp);
        tangents[eye][3] = std::tan(fov.angleDown);
    }
    std::memcpy(g_game + kEyeFov, tangents, sizeof(tangents));
    const float height = (tangents[0][2] - tangents[0][3]) * 0.5f;
    std::memcpy(g_game + kFovHeight, &height, sizeof(height));
    return 1;
}

/// Whether the game has the code this file knows at `address` of 1.71: `bytes` there, or in 1.73 what the table has.
bool Matches(const u8* game, u64 address, std::span<const u8> bytes, const char* name) {
    const std::span<const u8> expected = Places::Bytes(address, bytes);
    if (!expected.empty() && std::memcmp(game + At(address), expected.data(), expected.size()) == 0) {
        return true;
    }
    if (Places::Running() == Places::Update::V173) {
        Log("%s (%#llx in 1.71) is not known in 1.73: what needs it is off", name, static_cast<unsigned long long>(address));
    } else {
        Log("%s at %#llx is not GT7 1.71's: VR is off", name, static_cast<unsigned long long>(address));
    }
    return false;
}

/// Native::HookEntry and CountEntry at an address of 1.71. The moved instructions are the running update's own.
void* Hook(Native::NearCode& code, u8* exe_base, u64 address, std::span<const u8> prologue, void* hook, const char* name) {
    const std::span<const u8> expected = Places::Bytes(address, prologue);
    if (expected.empty()) {
        Log("%s (%#llx in 1.71) is not known in 1.73: not hooked", name, static_cast<unsigned long long>(address));
        return nullptr;
    }
    return Native::HookEntry(code, exe_base, At(address), expected, hook, name);
}
std::atomic<u64>* Count(Native::NearCode& code, u8* exe_base, u64 address, std::span<const u8> prologue, const char* name) {
    const std::span<const u8> expected = Places::Bytes(address, prologue);
    return expected.empty() ? nullptr : Native::CountEntry(code, exe_base, At(address), expected, name);
}

/// SHADGT_VR_FOVEATION, on unless 0.
bool Foveation() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_FOVEATION");
        return !(env && env[0] == '0');
    }();
    return on;
}

XrVector3f Turn(const XrQuaternionf& q, const XrVector3f& v) {
    const XrVector3f t{2.0f * (q.y * v.z - q.z * v.y), 2.0f * (q.z * v.x - q.x * v.z),
                       2.0f * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + q.y * t.z - q.z * t.y, v.y + q.w * t.y + q.z * t.x - q.x * t.z,
            v.z + q.w * t.z + q.x * t.y - q.y * t.x};
}

XrQuaternionf Times(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
/// `part` is given as seen from `whole`: where it is.
XrPosef Placed(const XrPosef& whole, const XrPosef& part) {
    const XrVector3f at = Turn(whole.orientation, part.position);
    return {Times(whole.orientation, part.orientation), {whole.position.x + at.x, whole.position.y + at.y, whole.position.z + at.z}};
}
/// The other way round: `part` as seen from `whole`.
XrPosef SeenFrom(const XrPosef& whole, const XrPosef& part) {
    const XrQuaternionf back{-whole.orientation.x, -whole.orientation.y, -whole.orientation.z, whole.orientation.w};
    return {Times(back, part.orientation), Turn(back, {part.position.x - whole.position.x, part.position.y - whole.position.y, part.position.z - whole.position.z})};
}

/// A way in the room, seen from an eye there.
std::array<float, 3> SeenFromEye(const XrPosef& eye, const XrVector3f& way) {
    const XrVector3f seen = Turn({-eye.orientation.x, -eye.orientation.y, -eye.orientation.z, eye.orientation.w}, way);
    return {seen.x, seen.y, seen.z};
}
/// PERF-GT7-1170: how far the eyes go from a picture's to those another one is made for, seen from the latter; and how they turn.
Fill::Shift ShiftTo(const Views& from, const Views& to) {
    Fill::Shift shift{.follow = true};
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrVector3f &a = from.eye[eye].position, &b = to.eye[eye].position;
        shift.eyes[eye] = SeenFromEye(to.eye[eye], {b.x - a.x, b.y - a.y, b.z - a.z});
    }
    return shift;
}
std::array<std::array<float, 4>, 2> TurnsTo(const Views& from, const Views& to) {
    std::array<std::array<float, 4>, 2> turns;
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrQuaternionf turn = SeenFrom(to.eye[eye], from.eye[eye]).orientation;
        turns[eye] = {turn.x, turn.y, turn.z, turn.w};
    }
    return turns;
}
/// PERF-GT7-949 (SHADGT_VR_FILL_HEAD=0: not): a made-up picture goes by where the head is by then, the own car's inside too. It kept the place of the
/// picture it was made from: what is near stood still for a refresh and jumped with the next while the head moved.
bool FillHead() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_FILL_HEAD");
        return !env || env[0] != '0';
    }();
    return on && Ab::Side('H');
}
/// PERF-GT7-952 (SHADGT_VR_FILL_NEAR=0: not; with FillHead only): the wheel, the hands and the wipers go on in a made-up picture. They stood still
/// for a refresh and jumped with the next.
bool FillNear() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_FILL_NEAR");
        return !env || env[0] != '0';
    }();
    return on && FillHead() && Ab::Side('N');
}
/// PERF-GT7-1171 (SHADGT_VR_FILL_JITTER=0: not): the game's motion holds the shift its picture was drawn with for the TAA, up to half a pixel, another
/// one each picture. What a made-up picture shows has none (the TAA took it back), so everything in it was off by that much. Taken out now.
bool FillJitterOut() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_FILL_JITTER");
        return !env || env[0] != '0';
    }();
    return on && Ab::Side('Z');
}
/// PERF-GT7-1174: a blended picture shows no second strip beside a pole or a kerb (FromA in vr_fill_show.comp). Test builds: letter `#`; word
/// "fillstrips" as before.
bool NoStrips() {
    return Ab::Side('#') && !Dev("fillstrips");
}

/// PERF-GT7-969 (SHADGT_VR_HEAD_LATE=1; with frame generation and FillHead only): each picture goes by where the head is when it is handed over, not only
/// the made-up ones by the way since. Below 90 pictures a second the head's place in a picture is five or six refreshes old, at 90 two: the headset's
/// software turns the picture by the head's turn since, but the car's inside swam against the road when the rig shook the head.
bool HeadLate() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_HEAD_LATE");
        return env && env[0] == '1';
    }();
    return on && FillHead() && Ab::Side('T');
}

// --- OpenXR ----------------------------------------------------------------------------------------

XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system = XR_NULL_SYSTEM_ID;
std::atomic<float> g_asked_width{2048.0f}, g_asked_height{2048.0f}; ///< pixels an eye the headset asks for
u32 g_most_side = 4096;       ///< and takes, of the smaller side
std::string g_headset_name;   ///< the runtime's
std::atomic<float> g_native_height{0.0f}; ///< a turned display's own (AlignEyes); 0: as it is drawn
float g_view_height = 0.0f;   ///< of the last start with this headset (tangents of up and down added); 0: not seen yet

std::vector<std::string> g_instance_extensions, g_device_extensions; // the renderer keeps pointers
bool g_device_ok = false;
/// The headset takes a wide and a sharp picture for each eye in one layer. Laid over the wide one as a layer
/// of its own, the sharp picture makes Varjo's compositor black out everything around it.
bool g_four_views = false;
bool g_gaze_extension = false; // the runtime can tell where the eyes look
/// XR_KHR_win32_convert_performance_counter_time: the runtime's time now, to see how long before its refresh a picture is handed over.
using TimeOfCounter = XrResult(XRAPI_PTR*)(XrInstance, const LARGE_INTEGER*, XrTime*);
TimeOfCounter g_time_of_counter = nullptr;

bool Ok(XrResult result, const char* what) {
    if (XR_SUCCEEDED(result)) {
        return true;
    }
    char text[XR_MAX_RESULT_STRING_SIZE] = "?";
    if (g_instance != XR_NULL_HANDLE) {
        xrResultToString(g_instance, result, text);
    }
    Log("%s: %s (%d)", what, text, static_cast<int>(result));
    return false;
}

template <typename Function>
Function Get(const char* name) {
    PFN_xrVoidFunction function{};
    xrGetInstanceProcAddr(g_instance, name, &function);
    return reinterpret_cast<Function>(function);
}

/// The space-separated names the runtime answers.
template <typename Function>
std::vector<std::string> ReadExtensions(const char* name) {
    const auto read = Get<Function>(name);
    u32 size = 0;
    if (!read || !Ok(read(g_instance, g_system, 0, &size, nullptr), name) || size == 0) {
        return {};
    }
    std::string text(size, '\0');
    if (!Ok(read(g_instance, g_system, size, &size, text.data()), name)) {
        return {};
    }
    text.resize(std::strlen(text.c_str()));
    std::vector<std::string> out;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find(' ', at), text.size());
        if (end > at) {
            out.push_back(text.substr(at, end - at));
        }
        at = end + 1;
    }
    return out;
}

/// FEAT-GT7-975: user/vr-headset.txt: the headset's name, the pixels it asks for and the height of its view, which only a running session
/// tells: the size of the sharp view needs it at the next start, and the launcher shows with it what its settings come to.
std::filesystem::path HeadsetFile() {
    std::array<wchar_t, 1024> exe{};
    GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size() - 1));
    return std::filesystem::path{exe.data()}.parent_path() / "user" / "vr-headset.txt";
}

/// What the headset asks for, as soon as there is a system: before the game's eye pictures and the sharp view get their sizes.
void ReadHeadset(const XrSystemProperties& about) {
    g_headset_name = about.systemName;
    std::ranges::replace_if(g_headset_name, [](char c) { return u8(c) < 32; }, ' ');
    std::array<XrViewConfigurationView, 2> sizes{XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW}, XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    u32 count = 0;
    if (!Ok(xrEnumerateViewConfigurationViews(g_instance, g_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &count, sizes.data()), "the headset's picture size")) return;
    const auto& eye = sizes[0];
    if (eye.recommendedImageRectWidth == 0 || eye.recommendedImageRectHeight == 0) return;
    g_asked_width = float(eye.recommendedImageRectWidth);
    g_asked_height = float(eye.recommendedImageRectHeight);
    if (const u32 most = std::min(eye.maxImageRectWidth, eye.maxImageRectHeight); most >= 640) g_most_side = std::min(most, 4096u);
    if (const u32 most = std::min(about.graphicsProperties.maxSwapchainImageWidth, about.graphicsProperties.maxSwapchainImageHeight); most >= 640) g_most_side = std::min(g_most_side, most);
    g_most_side &= ~15u;
    std::ifstream file{HeadsetFile()};
    std::string known;
    float width = 0, height = 0, high = 0;
    if (std::getline(file, known) && known == g_headset_name && file >> width >> height >> high && high > 0.5f && high < 10.0f) g_view_height = high;
    Log("the headset asks for %ux%u, takes up to %ux%u; its view is %s", eye.recommendedImageRectWidth, eye.recommendedImageRectHeight, eye.maxImageRectWidth,
        eye.maxImageRectHeight, g_view_height > 0 ? "known" : "not known yet");
}

/// The height of the view, from the session. Written down when it is new.
void KeepHeadset(const XrFovf& fov) {
    const float high = std::tan(fov.angleUp) - std::tan(fov.angleDown);
    if (!(high > 0.5f && high < 10.0f)) return;
    std::ifstream was{HeadsetFile()};
    std::string known;
    float width = 0, height = 0, before = 0;
    if (std::getline(was, known) && known == g_headset_name && was >> width >> height >> before && width == g_asked_width && height == g_asked_height && std::abs(before - high) < 0.005f) return;
    was.close();
    std::ofstream file{HeadsetFile(), std::ios::trunc};
    file << g_headset_name << '\n' << g_asked_width << ' ' << g_asked_height << ' ' << high << '\n';
    if (!file) Log("the headset's size could not be written down");
}

/// FEAT-GT7-1196: the headset's software takes Direct3D 11 pictures too / and the game's Vulkan device can share memory.
bool g_direct3d_offered = false, g_memory_shared = false;

bool CreateInstance() {
    static const bool created = [] {
        // FEAT-GT7-1196: OpenXR Toolkit wakes up in Direct3D sessions too, and with it the first xrBeginFrame of a session with four
        // views fails (with two, the wide view turned black). Kept out of this process with its own switch, before OpenXR's first call.
        if (Direct3D::Wanted()) SetEnvironmentVariableW(L"DISABLE_XR_APILAYER_MBUCCHIA_toolkit", L"1");
        std::vector<const char*> extensions{XR_KHR_VULKAN_ENABLE_EXTENSION_NAME};
        u32 offered = 0;
        xrEnumerateInstanceExtensionProperties(nullptr, 0, &offered, nullptr);
        std::vector<XrExtensionProperties> offers(offered, {XR_TYPE_EXTENSION_PROPERTIES});
        xrEnumerateInstanceExtensionProperties(nullptr, offered, &offered, offers.data());
        if (const char* const list = std::getenv("SHADGT_VR_LIST_EXTENSIONS"); list && list[0] == '1') {
            for (const XrExtensionProperties& offer : offers) {
                Log("the runtime offers %s %u", offer.extensionName, offer.extensionVersion);
            }
        }
        const auto has = [&](std::string_view name) {
            return std::ranges::any_of(offers, [&](const XrExtensionProperties& offer) {
                return name == offer.extensionName;
            });
        };
        if (FocusWanted() && has(XR_VARJO_QUAD_VIEWS_EXTENSION_NAME)) {
            extensions.push_back(XR_VARJO_QUAD_VIEWS_EXTENSION_NAME);
            g_four_views = true;
        }
#ifdef RYGT_VR_DEV
        // DIAG-GT7-970 (RYGT_TEST_NO_GAZE=1): never asks where the eyes look; the sharp view stays in the middle (with the word `dense` as small as else).
        const char* const no_gaze = std::getenv("RYGT_TEST_NO_GAZE");
        const bool ask_gaze = !(no_gaze && no_gaze[0] == '1');
        if (!ask_gaze) Log("DIAG-GT7-970: eye tracking is not asked for, sharp in the middle");
#else
        constexpr bool ask_gaze = true;
#endif
        if (ask_gaze && has(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME)) {
            extensions.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
            g_gaze_extension = true;
        }
        if (Direct3D::Wanted()) { // FEAT-GT7-1196
            g_direct3d_offered = has(XR_KHR_D3D11_ENABLE_EXTENSION_NAME);
            if (g_direct3d_offered) extensions.push_back(XR_KHR_D3D11_ENABLE_EXTENSION_NAME);
        }
        constexpr const char* kCounterTime = "XR_KHR_win32_convert_performance_counter_time";
        const bool counter_time = has(kCounterTime);
        if (counter_time) extensions.push_back(kCounterTime);
        XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
        std::strcpy(info.applicationInfo.applicationName, "Gran Turismo 7");
        std::strcpy(info.applicationInfo.engineName, "RyGT");
        info.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        info.enabledExtensionCount = static_cast<u32>(extensions.size());
        info.enabledExtensionNames = extensions.data();
        if (!Ok(xrCreateInstance(&info, &g_instance), "xrCreateInstance")) {
            g_instance = XR_NULL_HANDLE;
            return false;
        }
        if (counter_time) {
            PFN_xrVoidFunction function = nullptr;
            if (XR_SUCCEEDED(xrGetInstanceProcAddr(g_instance, "xrConvertWin32PerformanceCounterToTimeKHR", &function))) g_time_of_counter = reinterpret_cast<TimeOfCounter>(function);
        }
        XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
        xrGetInstanceProperties(g_instance, &properties);
        XrSystemGetInfo system{XR_TYPE_SYSTEM_GET_INFO};
        system.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        if (!Ok(xrGetSystem(g_instance, &system, &g_system), "no headset (xrGetSystem)")) {
            g_system = XR_NULL_SYSTEM_ID;
            return false;
        }
        XrSystemEyeGazeInteractionPropertiesEXT gaze{
            XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
        XrSystemProperties about{XR_TYPE_SYSTEM_PROPERTIES, g_gaze_extension ? &gaze : nullptr};
        xrGetSystemProperties(g_instance, g_system, &about);
        g_gaze_extension = g_gaze_extension && gaze.supportsEyeGazeInteraction;
        if (g_four_views) {
            u32 count = 0;
            xrEnumerateViewConfigurations(g_instance, g_system, 0, &count, nullptr);
            std::vector<XrViewConfigurationType> types(count);
            xrEnumerateViewConfigurations(g_instance, g_system, count, &count, types.data());
            g_four_views = std::ranges::find(types, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO) != types.end();
            Log(g_four_views ? "the headset takes four views" : "the headset takes two views only");
        }
        Log("headset \"%s\" through %s", about.systemName, properties.runtimeName);
        ReadHeadset(about);
        return true;
    }();
    return created;
}

// --- The pictures between the recorder and the headset's thread ------------------------------------

/// A copy of one frame's picture: two layers (the eyes) or one (the flat picture).
struct Picture {
    VkImage image{};
    VmaAllocation memory{};
    u32 width = 0, height = 0, layers = 0;
    vk::Format format{};
    bool swapped = false; ///< the bytes are blue, green, red
    Views views;
    u64 sequence = 0; ///< 0: holds nothing
    u64 tick = 0;     ///< the GPU finished it at this tick; 0: not submitted yet
    bool reading = false;
    VkImage sharp{}; ///< the sharp view's copy, if the frame has one ("shown" set)
    VmaAllocation sharp_memory{};
    VkImageView sharp_view{};
    FocusShown shown;
#ifdef RYGT_VR_DEV
    s32 code_bit = -1; ///< DIAG-GT7-451: which programs it was drawn without
#endif
    VkImageView smooth_to{};   ///< GFX-GT7-362: the picture as a storage image
    Color::Words color{};      ///< FEAT-GT7-1283: its color correction, the same in both views; none where the wide view is only copied
    VkImage smooth_from{};     ///< the eyes' copy the smoothing reads
    VmaAllocation smooth_from_memory{};
    VkImageView smooth_from_view{};
    Fill::Kept fill; ///< PERF-GT7-930: what a made-up picture after it needs
};
/// GFX-GT7-362 (SHADGT_VR_AA): the eyes' edges smoothed on their way to the headset; GT7 runs no
/// anti-aliasing of its own in VR. 0 = off, 1 = on (the wide view and the sharp one).
bool SmoothEdges() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_VR_AA");
        return env && env[0] == '1';
    }();
    return on;
}

/// GFX-GT7-365 (SHADGT_VR_SHARPEN=0.01..1): contrast-adaptive sharpening of both views, after the
/// smoothing if that is on. 0 or unset: off.
float Sharpen() {
    static const float amount = [] {
        const char* env = std::getenv("SHADGT_VR_SHARPEN");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.0f, 1.0f) : 0.0f;
    }();
    return amount;
}
/// GFX-GT7-366 (SHADGT_VR_JITTER=0.01..2): how far, in eye pixels, the eye cameras move from frame to
/// frame for the game's TAA (SHADGT_VR_GAME_TAA=3). 0 or unset: off.
float Halton(u32 i, u32 base) {
    float f = 1.0f, r = 0.0f;
    for (; i > 0; i /= base) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
    }
    return r;
}
/// GFX-GT7-366 (SHADGT_VR_JITTER=pixels, 0 off): the size of the scene's sub-pixel jitter in the eyes.
float Jitter() {
    static const float amount = [] {
        const char* env = std::getenv("SHADGT_VR_JITTER");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.0f, 2.0f) : 0.0f;
    }();
    return amount;
}
/// FEAT-GT7-1283 (SHADGT_VR_COLOR=1): the color correction, asked for at the start: the eyes' post pass runs for it.
bool ColorAsked() {
    static const bool asked = [] {
        const char* const env = std::getenv("SHADGT_VR_COLOR");
        return env && env[0] == '1';
    }();
    return asked;
}
struct ColorNow {
    std::mutex mutex;
    bool on = true;
    Color::Settings settings;

    ColorNow() {
        const auto read = [](const char* name, float& value) {
            if (const char* const env = std::getenv(name); env && *env) value = std::strtof(env, nullptr);
        };
        read("SHADGT_VR_COLOR_BRIGHTNESS", settings.brightness);
        read("SHADGT_VR_COLOR_CONTRAST", settings.contrast);
        read("SHADGT_VR_COLOR_GAMMA", settings.gamma);
        read("SHADGT_VR_COLOR_SATURATION", settings.saturation);
        read("SHADGT_VR_COLOR_TEMPERATURE", settings.temperature);
        read("SHADGT_VR_COLOR_TINT", settings.tint);
        settings = Color::Within(settings);
        Log("color correction: brightness %.0f %%, contrast %.0f %%, gamma %.2f, saturation %.0f %%, temperature %.0f, tint %.0f", settings.brightness,
            settings.contrast, settings.gamma, settings.saturation, settings.temperature, settings.tint);
        std::thread{[this] { Watch(); }}.detach();
    }

    /// The launcher's sliders while the game runs: it writes user/vr-color.txt with each change. What was written before this process
    /// began is in its variables already; what came while it loaded counts.
    void Watch() {
        Common::SetCurrentThreadName("VrColor");
        const std::filesystem::path path = HeadsetFile().parent_path() / "vr-color.txt";
        const auto text = [&path] {
            std::ifstream file{path, std::ios::binary};
            return std::string{std::istreambuf_iterator<char>{file}, {}};
        };
        std::error_code none;
        auto seen = std::filesystem::last_write_time(path, none);
        FILETIME began{}, ended{}, kernel{}, user{};
        GetProcessTimes(GetCurrentProcess(), &began, &ended, &kernel, &user);
        // The file clock counts as Windows does: steps of 100 ns since 1601.
        const std::filesystem::file_time_type start{std::filesystem::file_time_type::duration{s64(u64(began.dwHighDateTime) << 32 | began.dwLowDateTime)}};
        if (none || seen > start) seen = std::filesystem::file_time_type::min();
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            const auto written = std::filesystem::last_write_time(path, none);
            if (none || written == seen) continue;
            bool now_on = false;
            Color::Settings now;
            if (!Color::Parse(text(), now_on, now)) continue; // still being written: read again
            seen = written;
            std::scoped_lock lock{mutex};
            on = now_on;
            settings = now;
        }
    }
};
/// For a picture's last pass; `swapped`: its red and blue have changed places.
Color::Words ColorWords(bool swapped) {
    if (!ColorAsked()) return {};
    static ColorNow& now = *new ColorNow; // its thread outlives everything
    std::scoped_lock lock{now.mutex};
    return Color::Pack(now.on, now.settings, swapped);
}
/// The eyes' post pass (smoothing, sharpening and/or color correction) instead of the plain copy.
bool PostPass() {
    return SmoothEdges() || Sharpen() > 0.0f || ColorAsked();
}
/// GFX-GT7-708 (SHADGT_VR_SHARPEN_REACH, 1): how far the sharpening looks in the sharp view, in its pixels; no further
/// than a pixel of the headset (its density).
float SharpenReach() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SHARPEN_REACH");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 1.0f, 2.0f) : 1.0f;
    }();
    return Dev("reach10") ? 1.0f : Dev("reach12") ? 1.25f : Dev("reach15") ? 1.5f : wanted;
}
/// GFX-GT7-707 (SHADGT_VR_DITHER=0: off): the game's last picture has 10 bits a colour, the headset's 8. A noise of
/// one step hides the bands this makes in skies, fog and the dark cabin.
bool Dither() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_DITHER");
        return !(env && env[0] == '0');
    }();
    return on && !Dev("nodither");
}
struct PostConstants {
    float sharpen;
    u32 smooth_edges;
    float reach;
    float dither;
    u32 frame;
    Color::Words color;
};
PostConstants Post(const Color::Words& color, float dense = 1.0f) {
    static u32 frame = 0; // the recorder's thread only
    // Dev words, with the pass on: "sharp0" none, "sharp3" 0.3, "sharp6" 0.6, "sharp10" full.
    const float amount = Dev("sharp0") ? 0.0f : Dev("sharp3") ? 0.3f : Dev("sharp6") ? 0.6f : Dev("sharp10") ? 1.0f : Sharpen();
    return {amount, SmoothEdges() ? 1u : 0u, std::min(SharpenReach(), std::max(dense, 1.0f)), Dither() ? 1.0f / 255.0f : 0.0f, ++frame, color};
}

struct Retired {
    VkImage image;
    VmaAllocation memory;
    u64 tick;
    VkImageView view{};
};

std::atomic<float> g_monitor_aspect{}; // MonitorAspect
const Instance* g_vulkan{};
std::mutex g_pictures_mutex;
std::array<Picture, 8> g_pictures; // the sixth only with made-up pictures (PERF-GT7-930): one is held for them; the last two with method 2 (1170): one more waits
u64 g_shown_sequence = 0;          // PERF-GT7-1170, under the mutex: the last one the headset was given
std::atomic<u32> g_never_shown{};  // finished ones that were drawn over before, since the race's pictures are shown
std::vector<Retired> g_retired;
Picture* g_recorded{};
u64 g_sequence = 0;
vk::Semaphore g_timeline{};

/// DIAG-GT7-877: when the card finished each eye picture, to the microsecond. The headset's thread only sees which are done, once a refresh.
struct FinishWatch {
    struct Item {
        vk::Semaphore timeline;
        u64 tick = 0, steps = 0;
    };
    std::mutex mutex;
    std::condition_variable handed_over;
    std::vector<Item> items;
    std::vector<Pace::Finished> finished;
    bool begun = false;

    void Submitted(const Item& item) {
        {
            std::scoped_lock lock{mutex};
            if (items.size() < 16) items.push_back(item);
            if (!std::exchange(begun, true)) std::thread{[this] { Run(); }}.detach();
        }
        handed_over.notify_one();
    }
    void Take(std::vector<Pace::Finished>& to) {
        std::scoped_lock lock{mutex};
        to.swap(finished);
        finished.clear();
    }
    void Run() {
        for (;;) {
            Item item;
            {
                std::unique_lock lock{mutex};
                handed_over.wait(lock, [&] { return !items.empty(); });
                item = items.front();
                items.erase(items.begin());
            }
            const vk::SemaphoreWaitInfo info{.semaphoreCount = 1, .pSemaphores = &item.timeline, .pValues = &item.tick};
            const vk::Result result = g_vulkan->GetDevice().waitSemaphores(&info, 1'000'000'000);
            const double now = Pace::Now();
            if (result == vk::Result::eSuccess) {
                std::scoped_lock lock{mutex};
                if (finished.size() < 64) finished.push_back({item.steps, now});
            } else if (result != vk::Result::eTimeout) {
                return; // the device is gone
            }
        }
    }
};
FinishWatch g_finish_watch;

bool MakePicture(Picture& picture, u32 width, u32 height, u32 layers, vk::Format format) {
    if (picture.image && picture.width == width && picture.height == height &&
        picture.layers == layers && picture.format == format) {
        return true;
    }
    if (picture.image) {
        // The last commands that wrote it may still run.
        g_retired.push_back({picture.image, picture.memory, picture.tick, picture.smooth_to});
    }
    if (picture.smooth_from) {
        g_retired.push_back({picture.smooth_from, picture.smooth_from_memory, picture.tick, picture.smooth_from_view});
    }
    if (picture.sharp) {
        g_retired.push_back({picture.sharp, picture.sharp_memory, picture.tick, picture.sharp_view});
    }
    u64 newest_tick = 0; // the picture after it read `way`, too
    for (const Picture& any : g_pictures) newest_tick = std::max(newest_tick, any.tick);
    for (const Fill::Kept::View& view : picture.fill.views) {
        if (view.way.image) g_retired.push_back({view.way.image, view.way.memory, newest_tick, view.way.view});
        if (view.under.image) g_retired.push_back({view.under.image, view.under.memory, newest_tick, view.under.view});
    }
    picture = {};
    const VkImageCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = static_cast<VkFormat>(format),
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (layers == 2 && format == vk::Format::eR8G8B8A8Unorm && (PostPass() || Fill::Wanted()) ? VK_IMAGE_USAGE_STORAGE_BIT : 0u),
    };
    const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO, .priority = Vulkan::TargetMemoryPriority};
    if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &allocation, &picture.image, &picture.memory,
                       nullptr) != VK_SUCCESS) {
        picture = {};
        Log("no memory for a %ux%u picture", width, height);
        return false;
    }
    picture.width = width;
    picture.height = height;
    picture.layers = layers;
    picture.format = format;
    return true;
}

/// The copies hold sRGB-encoded bytes. A blit converts by format: from UNORM the game's encoded values
/// go over as they are; linear ones (sRGB formats read linear, floats are) are encoded.
vk::Format CopyFormat(vk::Format from) {
    switch (from) {
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eA2B10G10R10UnormPack32:
    case vk::Format::eA2R10G10B10UnormPack32:
        return vk::Format::eR8G8B8A8Unorm;
    default:
        return vk::Format::eR8G8B8A8Srgb;
    }
}

/// Whether red and blue change places between the formats.
bool Swapped(vk::Format picture, vk::Format view) {
    const auto blue_first = [](vk::Format format) {
        return format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb ||
               format == vk::Format::eA2R10G10B10UnormPack32;
    };
    return blue_first(picture) != blue_first(view);
}

vk::ImageSubresourceLayers Layers(u32 count) {
    return {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = count};
}
vk::ImageSubresourceRange Range(u32 count) {
    return {.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = count};
}

// --- The headset's thread --------------------------------------------------------------------------

/// PERF-GT7-391: the last physical core of that half can be the recorder's alone. With another thread on the
/// core's second processor each of its jobs takes 12 % longer (Tokyo: 2,010 ns against 1,775). It pays where the
/// recorder is the limit (Tokyo's open stretch, 78 -> 87 pictures a second) and costs where the game's own
/// threads are (a race start with 20 cars: 83 -> 75), so CoreTrial finds out while driving.
/// SHADGT_VR_RECORDER_CORE: 0 never, 1 always, unset: by trial.
struct RecorderCore {
    HANDLE recorder = nullptr;
    std::vector<ULONG> all, less, core; // the half, the half without the core, the core
    bool own = false;

    void Set(bool on) {
        if (!recorder || core.empty() || on == own) {
            return;
        }
        const auto& rest = on ? less : all;
        SetProcessDefaultCpuSets(GetCurrentProcess(), rest.data(), ULONG(rest.size()));
        SetThreadSelectedCpuSets(recorder, on ? core.data() : nullptr, on ? ULONG(core.size()) : 0);
        own = on;
    }
    void LetGo() {
        if (recorder) {
            SetThreadSelectedCpuSets(recorder, nullptr, 0);
            CloseHandle(recorder);
        }
        *this = {};
    }
} g_recorder_core; // the headset's thread only

/// PERF-GT7-848: the game gets the other half of the processor, the renderer's threads this one: the four that pass each
/// draw along a physical core each, the two that answer the game two cores between them each. The game's twelve job
/// threads took turns with them on eight cores before; a recorder's job takes 19 % less now (SUGO 1,681 -> 1,358 ns, 78 -> 87
/// pictures a second; placed and put back by turns in one race). What the halves share is read in one go, unlike in 307,
/// where Windows moved every thread between them. SHADGT_VR_PLACES=0: as before.
/// PERF-GT7-1186 (SHADGT_VR_LOOP_FIRST): the headset's loop lives among the game's threads, and while shaders are built there are more of them
/// than processors: it got its turn late, and the headset's software went down to 10 pictures a second. 1: it goes before them. 2: and it lives on
/// the renderer's left-over cores. 0: as it was.
int LoopFirst() {
    static const int mode = [] {
        const char* const env = std::getenv("SHADGT_VR_LOOP_FIRST");
        return env && env[0] >= '0' && env[0] <= '2' ? env[0] - '0' : 0;
    }();
    return mode;
}
struct ThreadPlaces {
    struct Place {
        std::wstring_view name;
        u32 first, count; ///< physical cores of the renderer's half, from its last one down
    };
    static constexpr std::array<Place, 6> kPlaces{{{L"shadGT:GpuRecorder", 0, 1},
                                                   {L"shadGT:GpuCommandProcessor", 1, 1},
                                                   {L"shadGT:Binder", 2, 1},
                                                   {L"shadGT:VkCommands", 3, 1},
                                                   {L"shadGT:GpuSchedPriorityPendingOpsRunner", 4, 2},
                                                   {L"shadGT:AsyncComputeFences", 6, 2}}};
    std::vector<ULONG> game, half; // the game's processors; all of the renderer's half
    std::vector<ULONG> free;       // PERF-GT7-1184: of the half, the cores no thread has for itself
    std::vector<std::pair<HANDLE, std::vector<ULONG>>> threads;
    bool on = false, builders = false;

    static bool Wanted() {
        static const bool wanted = [] {
            const char* const env = std::getenv("SHADGT_VR_PLACES");
            return !(env && env[0] == '0');
        }();
        return wanted;
    }
    void Set(bool wanted) {
        if (threads.empty() || wanted == on) return;
        const auto& rest = wanted ? game : half;
        SetHome(wanted && builders, rest);
        SetProcessDefaultCpuSets(GetCurrentProcess(), rest.data(), ULONG(rest.size()));
        for (const auto& [thread, sets] : threads) {
            SetThreadSelectedCpuSets(thread, wanted ? sets.data() : nullptr, wanted ? ULONG(sets.size()) : 0);
        }
        on = wanted;
    }
    /// PERF-GT7-1184 (SHADGT_VR_BUILDERS_AWAY): the threads that build shaders chose the last third of the cores at their start, the
    /// recorder's, the decoder's and the command thread's among them, and the driver's own compiler threads were let go onto the
    /// game's half at normal priority: a job of the recorder took 1.5 times as long while 40 pipelines a second were built (a
    /// race of 26 Dec, 2,270 ns against 1,340). 1, the default: all of them share the cores that are left over, the driver's below normal
    /// priority too: 1,450 ns, a quarter to a third more pictures while shaders are built, and as many built (27 Dec). 2: the driver's stay on the game's half, below normal priority. 0: as it was.
    static int BuildersMode() {
        static const int mode = [] {
            const char* const env = std::getenv("SHADGT_VR_BUILDERS_AWAY");
            return env && env[0] >= '0' && env[0] <= '4' ? env[0] - '0' : 0;
        }();
        return mode;
    }
    void SetHome(bool away, const std::vector<ULONG>& process) const {
        if (BuildersMode() == 0 || free.empty()) return;
        Common::CompileHome home{.process_default = process};
        if (away) {
            home.builders = free, home.driver_low = BuildersMode() < 3;
            if (BuildersMode() >= 3) { // 3: also on the game's half, 4: only there
                if (BuildersMode() == 4) home.builders.clear();
                home.builders.insert(home.builders.end(), game.begin(), game.end());
            }
            if (BuildersMode() == 1) home.driver = free;
        }
        const u32 known = Common::SetCompileHome(std::move(home));
        static u32 told = 0;
        if (away && told++ < 4) Log("PERF-GT7-1184: shaders are built on the %zu processors left over, mode %d; %u of the driver's threads known", free.size(), BuildersMode(), known);
    }
    /// Only while the driver sits in the car: before that more are built at once (FIX-GT7-1259) and nobody minds the speed. By turns
    /// within a race with RYGT_VR_AB=A.
    void Builders(bool away) {
        if (away == builders) return;
        builders = away;
        if (on) SetHome(away, game);
    }
    void LetGo() {
        for (const auto& [thread, sets] : threads) {
            SetThreadSelectedCpuSets(thread, nullptr, 0);
            CloseHandle(thread);
        }
        *this = {};
    }
} g_places; // the headset's thread only

int RecorderCoreMode() {
    static const int mode = [] {
        const char* const env = std::getenv("SHADGT_VR_RECORDER_CORE");
        return env && *env ? std::atoi(env) : -1;
    }();
    return mode;
}

/// Now and then, below 88 pictures a second: the other way for a second and a half between two such stretches
/// of the present one; kept when it was 3 % better than both together.
class CoreTrial {
    static constexpr double Stretch = 1.5, Rest = 5.0;
    double from = 0, rest = Rest; ///< a trial costs pictures: each that changes nothing doubles the time to the next
    u64 begun = 0;
    int stage = -1; // -1 at rest, 0 to 2 the stretches
    std::array<double, 3> rates{};

public:
    void Step(double now, u64 pictures, bool racing) {
        if (RecorderCoreMode() >= 0 || !racing || g_recorder_core.core.empty()) {
            stage = -1, from = now, begun = pictures, rest = Rest;
            return;
        }
        if (now - from < (stage < 0 ? rest : Stretch)) {
            return;
        }
        const double rate = double(pictures - begun) / (now - from);
        from = now, begun = pictures;
        if (stage < 0) {
            stage = rate < 88.0 ? 0 : -1;
            return;
        }
        rates[stage] = rate;
        if (stage == 0) {
            g_recorder_core.Set(!g_recorder_core.own);
            stage = 1;
        } else if (stage == 1) {
            g_recorder_core.Set(!g_recorder_core.own);
            stage = 2;
        } else {
            const bool better = rates[1] > 1.03 * 0.5 * (rates[0] + rates[2]);
            rest = better ? Rest : std::min(rest * 2.0, 120.0);
            if (better) {
                g_recorder_core.Set(!g_recorder_core.own);
            }
            static u32 told = 0;
            if (told++ < 40) {
                Log("the recorder's own core: %.1f, %.1f, %.1f pictures/s, now %s", rates[0], rates[1], rates[2],
                    g_recorder_core.own ? "on" : "off");
            }
            stage = -1;
        }
    }
};

class Headset {
public:
    Headset(u32 family_, u32 index_, u32 copy_family_, u32 copy_index_)
        : family{family_}, index{index_}, copy_family{copy_family_}, copy_index{copy_index_} {}

    void Run() {
        Common::SetCurrentThreadName("shadGT:VR");
        if (LoopFirst() != 0) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); // PERF-GT7-1186
        if (!CreateSession()) {
            return;
        }
        while (!lost) {
            Poll();
            if (g_running.load(std::memory_order_relaxed)) {
                Frame();
            } else {
                g_every_second.store(false, std::memory_order_relaxed); // FEAT-GT7-1195
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            DriveGame();
        }
        g_running = false;
        g_every_second.store(false, std::memory_order_relaxed); // the game goes on without the headset
        UseOneCpuHalf(false); // also when the headset went away in the middle of a race
        Log("the headset session ended");
    }

private:
    static inline bool turn_copy = false; ///< DIAG-GT7-1197: test builds, word `d3dturns`: every other ten seconds go through Direct3D's copy
    struct Chain {
        XrSwapchain handle = XR_NULL_HANDLE;
        std::vector<XrSwapchainImageVulkanKHR> images;
        std::vector<XrSwapchainImageD3D11KHR> direct3d_images; ///< instead of `images` in a Direct3D session
        Direct3D::Straight straight;                           ///< and the same ones open in Vulkan (PERF-GT7-1197)
        Direct3D::Shared shared;                               ///< or, where they cannot be, what Vulkan writes there
        bool ThroughCopy() const { return !direct3d_images.empty() && (straight.images.empty() || turn_copy); }
        u32 width = 0, height = 0, layers = 0;
        bool swapped = false;
        bool filled = false;
        bool acquired = false; ///< image `held_at` is the oldest one taken from the headset and not given back
        bool held = false;     ///< and it is waited for, and not written yet
        u32 held_at = 0;
    };

    /// Whether the session takes pictures of all these formats.
    bool Offers(std::initializer_list<int64_t> wanted, u32& count) const {
        xrEnumerateSwapchainFormats(session, 0, &count, nullptr);
        std::vector<int64_t> formats(count);
        xrEnumerateSwapchainFormats(session, count, &count, formats.data());
        return std::ranges::all_of(wanted, [&](int64_t format) { return std::ranges::find(formats, format) != formats.end(); });
    }
    /// FEAT-GT7-1196: false: the session is made with Vulkan, as without the switch.
    bool CreateDirect3DSession() {
        if (!Direct3D::Wanted()) return false;
        const char* wrong = !g_direct3d_offered ? "the headset's software does not take it" : !g_memory_shared ? "the driver cannot share memory" : nullptr;
        if (!wrong) {
            const auto requirements = Get<PFN_xrGetD3D11GraphicsRequirementsKHR>("xrGetD3D11GraphicsRequirementsKHR");
            XrGraphicsRequirementsD3D11KHR need{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
            wrong = requirements && Ok(requirements(g_instance, g_system, &need), "xrGetD3D11GraphicsRequirementsKHR")
                        ? direct3d.Start(g_vulkan->GetPhysicalDevice(), g_vulkan->GetDevice(), need.adapterLuid, need.minFeatureLevel)
                        : "the headset's software does not answer";
        }
        if (!wrong) {
            XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
            binding.device = direct3d.Device();
            XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO, &binding};
            info.systemId = g_system;
            if (!Ok(xrCreateSession(g_instance, &info, &session), "xrCreateSession")) {
                session = XR_NULL_HANDLE;
                wrong = "the headset's software refused it";
            } else if (u32 count = 0; !Offers({int64_t{Direct3D::Format(false)}, int64_t{Direct3D::Format(true)}}, count)) {
                xrDestroySession(session);
                session = XR_NULL_HANDLE;
                wrong = "the headset's software lacks a picture format";
            }
        }
        in_direct3d = !wrong;
        Log("FEAT-GT7-1196: pictures go to the headset through %s%s", in_direct3d ? "Direct3D 11, for overlays" : "Vulkan, Direct3D 11 does not work: ", wrong ? wrong : "");
        return in_direct3d;
    }

    bool CreateSession() {
        const bool made = CreateDirect3DSession();
        const auto requirements =
            Get<PFN_xrGetVulkanGraphicsRequirementsKHR>("xrGetVulkanGraphicsRequirementsKHR");
        XrGraphicsRequirementsVulkanKHR need{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
        if (!made && (!requirements ||
            !Ok(requirements(g_instance, g_system, &need), "xrGetVulkanGraphicsRequirementsKHR"))) {
            return false;
        }
        XrGraphicsBindingVulkanKHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
        binding.instance = g_vulkan->GetInstance();
        binding.physicalDevice = g_vulkan->GetPhysicalDevice();
        binding.device = g_vulkan->GetDevice();
        binding.queueFamilyIndex = family;
        binding.queueIndex = index;
        XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO, &binding};
        info.systemId = g_system;
        if (!made && !Ok(xrCreateSession(g_instance, &info, &session), "xrCreateSession")) {
            return false;
        }
        XrReferenceSpaceCreateInfo space_info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        space_info.poseInReferenceSpace.orientation.w = 1.0f;
        space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        if (!Ok(xrCreateReferenceSpace(session, &space_info, &room), "xrCreateReferenceSpace") ||
            !Ok(xrCreateReferenceSpace(session, &space_info, &space), "xrCreateReferenceSpace")) {
            return false;
        }
        space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        if (!Ok(xrCreateReferenceSpace(session, &space_info, &head), "xrCreateReferenceSpace")) {
            return false;
        }
        if (g_gaze_extension) {
            MakeGaze();
        }
        away = gaze != XR_NULL_HANDLE; // FIX-GT7-896: the first time the eyes are seen counts too
        u32 count = 0;
        xrEnumerateSwapchainFormats(session, 0, &count, nullptr);
        std::vector<int64_t> formats(count);
        xrEnumerateSwapchainFormats(session, count, &count, formats.data());
        for (const int64_t format : {ChainFormat(false), ChainFormat(true)}) {
            if (std::ranges::find(formats, format) == formats.end()) {
                Log("the runtime lacks picture format %d", static_cast<int>(format));
                return false;
            }
        }
        const vk::Device device = g_vulkan->GetDevice();
        queue = device.getQueue(family, index);
        const auto [pool_result, made_pool] = device.createCommandPool(
            {.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = family});
        const auto [fence_result, made_fence] = device.createFence({});
        if (pool_result != vk::Result::eSuccess || fence_result != vk::Result::eSuccess) {
            return false;
        }
        pool = made_pool;
        fence = made_fence;
        const auto [buffer_result, buffers] =
            device.allocateCommandBuffers({.commandPool = pool,
                                           .level = vk::CommandBufferLevel::ePrimary,
                                           .commandBufferCount = 1});
        if (buffer_result != vk::Result::eSuccess) {
            return false;
        }
        commands = buffers.front();
        copy_queue = device.getQueue(copy_family, copy_index);
        const auto [copy_result, made_copies] = device.createCommandPool(
            {.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = copy_family});
        if (copy_result != vk::Result::eSuccess) {
            return false;
        }
        copy_pool = made_copies;
        const auto [copies_result, copies] =
            device.allocateCommandBuffers({.commandPool = copy_pool,
                                           .level = vk::CommandBufferLevel::ePrimary,
                                           .commandBufferCount = 1});
        if (copies_result != vk::Result::eSuccess) {
            return false;
        }
        copy_commands = copies.front();
        Log("session ready");
        if (Fill::Wanted()) ::Vulkan::RytyVr::Fill::Prepare(g_vulkan->GetDevice());
        return true;
    }

    /// The eyes' direction as an OpenXR pose action. Without it the middle of the view stays sharp.
    void MakeGaze() {
        XrActionSetCreateInfo set_info{XR_TYPE_ACTION_SET_CREATE_INFO};
        std::strcpy(set_info.actionSetName, "eyes");
        std::strcpy(set_info.localizedActionSetName, "Eyes");
        if (!Ok(xrCreateActionSet(g_instance, &set_info, &actions), "xrCreateActionSet")) {
            return;
        }
        XrActionCreateInfo action_info{XR_TYPE_ACTION_CREATE_INFO};
        std::strcpy(action_info.actionName, "gaze");
        std::strcpy(action_info.localizedActionName, "Where the eyes look");
        action_info.actionType = XR_ACTION_TYPE_POSE_INPUT;
        XrAction action = XR_NULL_HANDLE;
        XrPath profile{}, pose{};
        if (!Ok(xrCreateAction(actions, &action_info, &action), "xrCreateAction") ||
            !Ok(xrStringToPath(g_instance, "/interaction_profiles/ext/eye_gaze_interaction", &profile),
                "the gaze profile") ||
            !Ok(xrStringToPath(g_instance, "/user/eyes_ext/input/gaze_ext/pose", &pose), "the gaze pose")) {
            return;
        }
        const XrActionSuggestedBinding binding{action, pose};
        XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        suggested.interactionProfile = profile;
        suggested.countSuggestedBindings = 1;
        suggested.suggestedBindings = &binding;
        XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        attach.countActionSets = 1;
        attach.actionSets = &actions;
        XrActionSpaceCreateInfo space_info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        space_info.action = action;
        space_info.poseInActionSpace.orientation.w = 1.0f;
        if (!Ok(xrSuggestInteractionProfileBindings(g_instance, &suggested), "the gaze binding") ||
            !Ok(xrAttachSessionActionSets(session, &attach), "xrAttachSessionActionSets") ||
            !Ok(xrCreateActionSpace(session, &space_info, &gaze), "xrCreateActionSpace")) {
            gaze = XR_NULL_HANDLE;
        }
    }

    void LocateGaze(Views& views, XrTime time) {
        if (gaze == XR_NULL_HANDLE) {
            return;
        }
        const XrActiveActionSet active{actions, XR_NULL_PATH};
        XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        XrSpaceLocation at{XR_TYPE_SPACE_LOCATION};
        constexpr XrSpaceLocationFlags need =
            XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
        views.gaze_valid = xrSyncActions(session, &sync) == XR_SUCCESS &&
                           XR_SUCCEEDED(xrLocateSpace(gaze, head, time, &at)) &&
                           (at.locationFlags & need) == need;
        if (views.gaze_valid) {
            views.gaze = Turn(at.pose.orientation, {0, 0, -1});
        }
        if (views.gaze_valid != told_gaze) {
            told_gaze = views.gaze_valid;
            Log(told_gaze ? "eye tracking: sharp where the eyes look"
                          : "eye tracking lost: sharp in the middle");
        }
    }

    void Poll() {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(g_instance, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                lost = true;
            } else if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                XrEventDataSessionStateChanged change;
                std::memcpy(&change, &event, sizeof(change));
                Log("session state %d", static_cast<int>(change.state));
                // FIX-GT7-896: without eye tracking a headset that was taken off shows only here. VISIBLE and back to FOCUSED comes
                // in the middle of a drive too and says nothing.
                if (gaze == XR_NULL_HANDLE && centred && change.state <= XR_SESSION_STATE_SYNCHRONIZED) {
                    away = true;
                }
                focused = change.state == XR_SESSION_STATE_FOCUSED;
                if (change.state == XR_SESSION_STATE_FOCUSED && !centred) {
                    centred = recentre = true;
                }
                if (change.state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                    begin.primaryViewConfigurationType =
                        g_four_views ? XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO
                                     : XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    g_running = Ok(xrBeginSession(session, &begin), "xrBeginSession");
                } else if (change.state == XR_SESSION_STATE_STOPPING) {
                    g_running = false;
                    Ok(xrEndSession(session), "xrEndSession");
                } else if (change.state == XR_SESSION_STATE_EXITING ||
                           change.state == XR_SESSION_STATE_LOSS_PENDING) {
                    lost = true;
                }
            }
            event = {XR_TYPE_EVENT_DATA_BUFFER};
        }
    }

    /// Makes where the head is and looks now (its turn only, not its tilt) the game's middle. The
    /// runtime's own origin can be anywhere in the room.
    void Recentre(XrTime time) {
        XrSpaceLocation at{XR_TYPE_SPACE_LOCATION};
        constexpr XrSpaceLocationFlags need =
            XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
        if (!XR_SUCCEEDED(xrLocateSpace(head, room, time, &at)) || (at.locationFlags & need) != need) {
            return; // tried again at the next frame
        }
        const XrQuaternionf& q = at.pose.orientation;
        const float yaw = std::atan2(2.0f * (q.w * q.y + q.x * q.z),
                                     1.0f - 2.0f * (q.x * q.x + q.y * q.y));
        XrReferenceSpaceCreateInfo info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        info.poseInReferenceSpace.orientation = {0, std::sin(yaw * 0.5f), 0, std::cos(yaw * 0.5f)};
#ifdef RYGT_VR_DEV
        // DIAG-GT7-856 (RYGT_VR_LEVEL=1): its tilt too. A headset that lies on the desk looked at the windscreen's edge: whether the sharp view
        // showed road or roof differed from start to start (rain: 10 or 250 million pixels), and a driver looks at the road.
        if (const char* const env = std::getenv("RYGT_VR_LEVEL"); env && env[0] == '1') info.poseInReferenceSpace.orientation = q;
#endif
        info.poseInReferenceSpace.position = at.pose.position;
        XrSpace made = XR_NULL_HANDLE;
        if (!Ok(xrCreateReferenceSpace(session, &info, &made), "xrCreateReferenceSpace")) {
            return;
        }
        xrDestroySpace(space);
        space = made;
        recentre = false;
        told_views = false;
        still_since = 0, far_away = false; // the head's places so far were seen from the old middle (NoteWorn)
        ++middles, told_places = {}, calm = {}, off_known = false, head_meter.slow = {}, drawn_meter.slow = {};
        Log("recentred: %.2f %.2f %.2f in the room, turned %.0f degrees", at.pose.position.x,
            at.pose.position.y, at.pose.position.z, yaw * 57.29578f);
    }

    /// FIX-GT7-896 (SHADGT_VR_CENTRE_ON_WEAR=0: off): the middle was set once, when the session got the focus. The headset may lie
    /// away from the seat then and be turned away: its wearer saw black, beside the menu's panel or out of the
    /// car. So once it is put on the middle is set anew, one time: the eyes are seen again after the head was more than 30 cm
    /// from the middle without them, and then it is still for half a second (4 s at most, for the picture must not stay black).
    /// The head's place counts only once the eyes were gone for a second: eye tracking also drops out for a moment while its wearer
    /// leans over, and that place must not become the middle.
    void NoteWorn(XrTime now) {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_CENTRE_ON_WEAR");
            return !env || env[0] != '0';
        }();
        if (!on) return;
        Views views;
        {
            std::scoped_lock lock{g_views_mutex};
            views = g_views;
        }
        if (!views.valid || views.time == worn_views) return; // the head was not found this time
        worn_views = views.time;
        constexpr XrTime kMs = 1'000'000;
        constexpr float kDegrees = 57.29578f;
        const XrVector3f& p = views.head.position;
        const float off = std::hypot(p.x, p.y, p.z);
        const bool eyes = gaze != XR_NULL_HANDLE;
        if (!(eyes ? views.gaze_valid : focused)) {
            const bool gone = now - worn_at > 1000 * kMs; // not for a blink; worn_at is 0 until the headset is first put on
            if (off > 0.30f && (gone || !eyes)) {
                away = away || eyes; // without eye tracking Poll tells
                far_away = far_away || away;
            }
            if (gone) settling = false;
            return;
        }
        worn_at = now;
        if (!away) return;
        // The state came back only once the headset was on: the head may have moved before the first place was told.
        if (!eyes && off > 0.30f) far_away = true;
        if (RytyGt7RaceOnTrack() && !far_away) { // a race's middle was set when stereo came on
            away = settling = false;
            return;
        }
        if (!settling) settling = true, settles_from = now, still_since = 0;
        const XrPosef moved = SeenFrom(still_at, views.head);
        const float turned = 2.0f * std::acos(std::min(std::abs(moved.orientation.w), 1.0f)) * kDegrees;
        if (still_since == 0 || std::hypot(moved.position.x, moved.position.y, moved.position.z) > 0.02f || turned > 4.0f) {
            still_at = views.head, still_since = now;
        }
        if (now - still_since < 500 * kMs && now - settles_from < 4000 * kMs) return;
        away = far_away = settling = false;
        const XrQuaternionf& q = views.head.orientation;
        const float yaw = std::atan2(2.0f * (q.w * q.y + q.x * q.z), 1.0f - 2.0f * (q.x * q.x + q.y * q.y)) * kDegrees;
        if (off <= 0.05f && std::abs(yaw) <= 8.0f) return; // it is the middle already
        Log("headset put on: %.2f m from the middle, turned %.0f degrees; recentred", off, yaw);
        recentre = true;
    }

    /// A key, while the game has the keyboard.
    static bool KeyPressed(int key, bool& was_down) {
        DWORD process = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &process);
        const bool down = process == GetCurrentProcessId() && (GetAsyncKeyState(key) & 0x8000) != 0;
        const bool pressed = down && !was_down;
        was_down = down;
        return pressed;
    }

    std::array<u64, 10> each{}; ///< pictures taken in each second since the last report
    u32 each_count = 0;
    u64 each_from = 0;

    /// DIAG-GT7-700: the shaders made while the game runs: compiled/from the store/draws left out, by the second.
    struct ShaderCounts {
        u32 built{}, loaded{}, skipped{};
        bool operator==(const ShaderCounts&) const = default;
    };
    ShaderCounts shaders_seen{}, shaders_from{};
    std::string shader_line;
    std::chrono::steady_clock::time_point shaders_began{}, shaders_last{};

    void NoteShaders(std::chrono::steady_clock::time_point now) {
        namespace Work = ::Vulkan::ShaderWork;
        const auto of = [](const std::atomic<u32>& count) { return count.load(std::memory_order_relaxed); };
        const ShaderCounts at{of(Work::built), of(Work::loaded), of(Work::skipped)};
        const auto since = [&](auto from) { return std::chrono::duration<double>(now - from).count(); };
        const u32 building = of(Work::building);
        if (at != shaders_seen || building != 0) {
            if (shaders_began.time_since_epoch().count() == 0) {
                shaders_began = now;
                shaders_from = shaders_seen;
            }
            shaders_last = now;
            shader_line += ' ' + std::to_string(at.built - shaders_seen.built) + '/' +
                           std::to_string(at.loaded - shaders_seen.loaded) + '/' +
                           std::to_string(at.skipped - shaders_seen.skipped);
            shaders_seen = at;
        } else {
            shader_line += " -";
            if (shaders_began.time_since_epoch().count() != 0 && since(shaders_last) >= 2.5) {
                Log("the shaders are ready since %.1f s: %u compiled, %u from the store, %u draws left out, in %.1f s",
                    since(shaders_last), at.built - shaders_from.built, at.loaded - shaders_from.loaded,
                    at.skipped - shaders_from.skipped, std::chrono::duration<double>(shaders_last - shaders_began).count());
                shaders_began = {};
            }
        }
    }

    /// A line every ten seconds: the frame rates, to judge a run by its log.
    void Report() {
        ++frames;
        Load::g_racing.store(show_eyes, std::memory_order_relaxed);
        if (show_eyes) Load::Begin([](const char* line) { Log("%s", line); });
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - reported).count();
        // The seconds one by one too: a slow race start does not show in ten.
        if (each_count < each.size() && seconds >= double(each_count + 1)) {
            each[each_count++] = taken - each_from;
            each_from = taken;
            NoteShaders(now);
        }
        if (seconds < 10.0) {
            return;
        }
        if (reported.time_since_epoch().count() != 0) {
            std::string line;
            for (u32 i = 0; i < each_count; ++i) {
                line += ' ' + std::to_string(each[i]);
            }
            Log("pictures in each second:%s", line.c_str());
#ifdef RYGT_VR_DEV
            if (Cockpit::g_steer) {
                Log("FEAT-GT7-1290: hidden so far: driver %llu, steering wheel %llu times", Cockpit::g_drivers_hidden.load(), Cockpit::g_wheels_hidden.load());
                Log("FEAT-GT7-1290: calls so far: race cars %llu, race drivers %llu, drivers to draw %llu, interiors posed %llu", Cockpit::g_race_cars.load(),
                    Cockpit::g_race_drivers.load(), Cockpit::g_draws.load(), Cockpit::g_poses.load());
                if (static bool told = false; !told && Cockpit::g_joint_seen.load(std::memory_order_acquire)) {
                    told = true;
                    std::string joint;
                    for (const float f : Cockpit::g_joint) joint += fmt::format(" {:.4g}", f);
                    Log("FEAT-GT7-1290: the wheel's joint:%s", joint.c_str());
                }
            }
#endif
            if (shader_line.find('/') != std::string::npos) {
                Log("shaders in each second, compiled/from the store/draws left out:%s", shader_line.c_str());
            }
            char stars[96]{};
            if (const StarCounts counts = TakeStarCounts(); counts.asked != 0 && taken != 0) {
                std::snprintf(stars, sizeof(stars), ", sharp view without %.1f of %.1f star draws a picture",
                              double(counts.left_out) / double(taken), double(counts.asked) / double(taken));
            }
            if (fills != 0) {
                const double n = std::max(fills - between, 1u);
                Log("PERF-GT7-930: %.1f made-up pictures/s, %u of them two steps on, %u in place of a late one; %.2f ms each, at most %.2f; of the card %.2f ms, at most %.2f%s", double(fills) / seconds, fill_two, fill_late,
                    fill_sum / n, fill_most, fill_card.sum / n, fill_card.most, Fill::WithNext() ? " (the times: the guessed ones only)" : "");
            }
            if (Fill::Method() == 3 && show_eyes) {
                Log("FEAT-GT7-1195: every second refresh %s; pictures 1, 2, 3, 4 and more steps after the last one: %u %u %u %u", g_every_second.load(std::memory_order_relaxed) ? "on" : "off", step_gaps[0], step_gaps[1], step_gaps[2], step_gaps[3]);
            }
            step_gaps = {};
            if (Fill::WithNext() && show_eyes) {
                Log("PERF-GT7-1170: %u made between two pictures (%u without the earlier one), %u guessed ahead, %u repeated; a blended one %.2f ms, at most %.2f; of the card %.2f ms, at most %.2f; delay %lld and %u refreshes; %u of the last 90 pictures came too late to blend with",
                    between, between_alone, fills - between, repeated, blend_sum / std::max(between, 1u), blend_most, blend_card.sum / std::max(between, 1u), blend_card.most, static_cast<long long>(base), extra,
                    u32(std::ranges::count(missed, true)));
            }
            if (Fill::Wanted() && show_eyes) { // (guesses the next picture has not come for yet count in the next ten seconds)
                Log("PERF-GT7-1170: guessed ahead: %u next late, no gap; %u gap, next missing; %u with the next one there; %u pictures drawn over before they were shown", guessed_late, guessed_gap, guessed_there,
                    g_never_shown.exchange(0, std::memory_order_relaxed));
            }
            Log("%s: %.1f pictures/s from the game (%.1f made), %.1f frames/s in the headset%s",
                show_eyes ? "stereo" : "flat", double(taken) / seconds, double(made) / seconds,
                double(frames) / seconds, stars);
            if (show_eyes) {
                Log("pictures shown for 1, 2, 3 and more refreshes: %u %u %u %u; %llu times one was left waiting",
                    holds[0], holds[1], holds[2], holds[3], static_cast<unsigned long long>(waiting));
                const double n = std::max(late_count, 1u), mean = late_sum / n;
                Log("race steps less refreshes, -2 to 2: %u %u %u %u %u; the head's place asked for %.1f ms before its refresh, give or take %.1f; delay changed %u times",
                    moves[0], moves[1], moves[2], moves[3], moves[4], mean,
                    std::sqrt(std::max(late_squares / n - mean * mean, 0.0)), delay_changes);
                ReportPlaces(seconds);
            }
        }
        each_count = 0;
        shader_line.clear();
        each_from = 0;
        reported = now;
        frames = taken = 0;
        made = waiting = 0;
#ifdef RYGT_VR_DEV
        if (stage_count != 0) {
            const auto s = [&](size_t i) { return stage_sum[i] / stage_count; };
            Log("DIAG-GT7-971: a picture's way, ms: step -> render thread free %.1f -> state taken %.1f -> build begins %.1f -> decoded %.1f -> recorded %.1f -> card done %.1f -> shown %.1f; in all %.1f; delay %lld refreshes, %u pictures; the build itself %.1f",
                s(0), s(1), s(2), s(3), s(4), s(5), s(6), s(7), static_cast<long long>(delay), stage_count, g_build_sum.exchange(0) / std::max(g_builds.exchange(0), 1u));
        }
        stage_sum = {}, stage_count = 0;
#endif
        if (moved_on != 0) {
            Log("PERF-GT7-969: %.1f real pictures/s moved on to the head's newest place; %.2f ms each, at most %.2f; of the card %.2f ms, at most %.2f", double(moved_on) / seconds, moved_sum / moved_on, moved_most,
                moved_card.sum / moved_on, moved_card.most);
        }
        moved_on = 0, moved_sum = moved_most = moved_card.sum = moved_card.most = 0;
        between = between_alone = repeated = 0;
        fills = fill_two = fill_late = 0, fill_sum = fill_most = fill_card.sum = fill_card.most = 0;
        blend_sum = blend_most = blend_card.sum = blend_card.most = 0;
        guessed_late = guessed_gap = guessed_there = 0;
        holds = {};
        moves = {};
        uneven = delay_resets = 0;
        kinds = {}, tries = {}, head_meter.Clear(), drawn_meter.Clear();
        image_sum = fence_sum = card_sum = direct3d_wait = direct3d_run = 0;
        if (show_eyes) {
            if (Dev("d3dturns")) Log("DIAG-GT7-1197: the next lines: %s", turn_copy ? "OLD" : "NEW"), turn_copy = !turn_copy;
            Log("headset thread: %llu refreshes passed, %llu used; taking a picture %.1f ms, at most %.1f, over 6 ms %u times",
                static_cast<unsigned long long>(refresh - refresh_told), static_cast<unsigned long long>(take_count),
                take_sum / std::max(take_count, 1u), take_most, take_long);
            Log("headset's software: frame start %.1f ms, at most %.1f; frame end %.1f ms, at most %.1f; refresh told %.2f to %.2f ms; %u frames not shown (headset not in use)",
                wait_sum / std::max(take_count, 1u), wait_most, end_sum / std::max(take_count, 1u), end_most,
                period_least * 1e-6, period_most * 1e-6, not_shown);
        }
        if (Pace::On() && show_eyes) pace.Report();
        if (waits + waits_left_out != 0) { // PERF-GT7-876
            Log("waited for a late picture %u times, %u were in time, %.1f ms each; %u times not, the last copies were slow", waits, waits_won,
                waits_ms / std::max(waits, 1u), waits_left_out);
            waits = waits_won = waits_left_out = 0, waits_ms = 0;
        }
        if (fetches != 0) {
            Log("PERF-GT7-1179: waited for the headset's images first %u times, %.1f ms each; a picture was there after it %u times", fetches, fetch_sum / fetches, fetches_won);
            fetches = fetches_won = 0, fetch_sum = 0;
        }
        if (ahead_count != 0) { // PERF-GT7-875
            Log("head located for %u refreshes ahead: %.2f ms a refresh, at most %.2f; the first is %.1f ms after the refresh now, each %.1f ms before its own",
                static_cast<u32>(g_heads_ahead.places.size()), ahead_ms / ahead_count, ahead_most, ahead_lead / ahead_count, HeadAge());
            ahead_ms = ahead_most = ahead_lead = 0, ahead_count = 0;
        }
#ifdef RYGT_VR_DEV
        if (apart_count != 0) {
            Log("the head's place for one refresh, asked twice a refresh apart: %.3f mm, %.4f degrees apart; for two refreshes, asked at once: %.3f mm, %.4f degrees",
                apart_same[0] / apart_count, apart_same[1] / apart_count, apart_next[0] / apart_count, apart_next[1] / apart_count);
            apart_same = apart_next = {}, apart_count = 0;
        }
        ReportSides();
#endif
        wait_sum = wait_most = end_sum = end_most = period_least = period_most = 0;
        not_shown = 0;
        refresh_told = refresh;
        take_sum = take_most = 0;
        take_long = take_count = 0;
        delay_changes = 0;
        late_sum = late_squares = 0;
        late_count = 0;
    }

#ifdef RYGT_VR_DEV
    /// A head that moves without one, by words: "yaw=", "pitch=" in degrees, "x=", "y=", "z=" in cm,
    /// held; "swing" goes to and fro between that and its opposite. "shake=": mm up and down, 8 times a second.
    static void PretendMotion(Views& views) {
        static std::array<float, 6> by{};
        static std::chrono::steady_clock::time_point read{};
        const auto now = std::chrono::steady_clock::now();
        if (now - read > std::chrono::milliseconds(200)) {
            read = now;
            by = {};
            if (const char* path = std::getenv("SHADGT_VR_TEST")) {
                if (std::FILE* file = std::fopen(path, "r")) {
                    char word[64];
                    while (std::fscanf(file, "%63s", word) == 1) {
                        constexpr std::array names{"yaw=", "pitch=", "x=", "y=", "z=", "shake="};
                        for (size_t n = 0; n < names.size(); ++n) {
                            if (std::strncmp(word, names[n], std::strlen(names[n])) == 0) {
                                by[n] = float(std::atof(word + std::strlen(names[n])));
                            }
                        }
                    }
                    std::fclose(file);
                }
            }
        }
        if (by == std::array<float, 6>{}) {
            return;
        }
        // DIAG-GT7-955: Varjo's runtime tells where the head is now, whatever time it is asked for: so does this. "heeds": one that keeps to the time.
        const double t = Dev("heeds") ? double(views.time) * 1e-9 : std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const float wave = Dev("swing") ? float(std::sin(t * 1.5)) : 1.0f;
        const float yaw = by[0] * wave / 57.29578f * 0.5f, pitch = by[1] * wave / 57.29578f * 0.5f;
        const XrVector3f move{by[2] * wave * 0.01f, by[3] * wave * 0.01f + by[5] * 0.001f * float(std::sin(t * 50.265)), by[4] * wave * 0.01f};
        const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        const XrQuaternionf turn{cy * sp, sy * cp, -sy * sp, cy * cp};
        const auto apply = [&](XrPosef& pose) {
            const XrVector3f at = Turn(turn, pose.position);
            pose.position = {at.x + move.x, at.y + move.y, at.z + move.z};
            pose.orientation = Times(turn, pose.orientation);
        };
        apply(views.head);
        apply(views.eye[0]);
        apply(views.eye[1]);
    }
#endif

    /// Both eyes' sharp views are drawn around the same place in their pictures: straight ahead has to be at the same place in both, so each sees
    /// as far in as out, and as far up and down as the other. FEAT-GT7-975: displays that are turned outwards (Index, Pimax) are drawn as if they
    /// were not, with views wide enough to cover the turned ones; the runtime is told the pose and angles they were drawn with.
    static void AlignEyes(Views& views, const XrQuaternionf& head) {
        bool turned = false;
        for (u32 eye = 0; eye < 2; ++eye) {
            const XrQuaternionf& q = views.eye[eye].orientation;
            const float same = std::abs(q.x * head.x + q.y * head.y + q.z * head.z + q.w * head.w);
            if (same > 0.99999f) continue; // half a degree
            XrFovf& fov = views.fov[eye];
            if (!turned) g_native_height = std::tan(fov.angleUp) - std::tan(fov.angleDown);
            turned = true;
            float left = 10.0f, right = -10.0f, up = -10.0f, down = 10.0f;
            for (const float x : {std::tan(fov.angleLeft), std::tan(fov.angleRight)}) {
                for (const float y : {std::tan(fov.angleUp), std::tan(fov.angleDown)}) {
                    const XrVector3f at = Turn({-head.x, -head.y, -head.z, head.w}, Turn(q, {x, y, -1.0f}));
                    const float away = std::max(-at.z, 0.1f);
                    left = std::min(left, at.x / away), right = std::max(right, at.x / away);
                    up = std::max(up, at.y / away), down = std::min(down, at.y / away);
                }
            }
            fov = {std::atan(left), std::atan(right), std::atan(up), std::atan(down)};
            views.eye[eye].orientation = head;
        }
        if (!turned) g_native_height = 0.0f;
        const XrFovf &a = views.fov[0], &b = views.fov[1];
        const float out = std::max({-a.angleLeft, a.angleRight, -b.angleLeft, b.angleRight});
        const XrFovf both{-out, out, std::max(a.angleUp, b.angleUp), std::min(a.angleDown, b.angleDown)};
        views.fov = {both, both};
    }

    void Locate(XrTime time, XrTime now) {
        Views views;
        XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
        const u32 views_wanted = g_four_views ? 4 : 2; // the wide ones come first
        info.viewConfigurationType = g_four_views ? XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO
                                                  : XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        info.displayTime = time;
        info.space = space;
        XrViewState state{XR_TYPE_VIEW_STATE};
        std::array<XrView, 4> located;
        located.fill({XR_TYPE_VIEW});
        u32 count = 0;
        XrSpaceLocation head_at{XR_TYPE_SPACE_LOCATION};
        constexpr XrViewStateFlags need =
            XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        constexpr XrSpaceLocationFlags need_head =
            XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
        views.valid =
            XR_SUCCEEDED(xrLocateViews(session, &info, &state, views_wanted, &count, located.data())) &&
            count == views_wanted && (state.viewStateFlags & need) == need &&
            XR_SUCCEEDED(xrLocateSpace(head, space, time, &head_at)) &&
            (head_at.locationFlags & need_head) == need_head;
        if (!views.valid) {
            return; // keep the last one
        }
        for (u32 eye = 0; eye < 2; ++eye) {
            views.eye[eye] = located[eye].pose;
            views.fov[eye] = located[eye].fov;
        }
        if (FocusReady()) AlignEyes(views, head_at.pose.orientation);
        views.head = head_at.pose;
        views.time = time;
        const std::array<XrPosef, 2> eyes_in_head{SeenFrom(views.head, views.eye[0]), SeenFrom(views.head, views.eye[1])};
#ifdef RYGT_VR_DEV
        PretendMotion(views);
#endif
        LocateGaze(views, now);
        if (!told_views) {
            told_views = true;
            KeepHeadset(located[0].fov);
            for (u32 eye = 0; eye < 2; ++eye) {
                const XrQuaternionf& q = views.eye[eye].orientation;
                const XrVector3f& p = views.eye[eye].position;
                const XrFovf& fov = views.fov[eye];
                Log("eye %u: at %.3f %.3f %.3f, turned %.3f %.3f %.3f %.3f, tangents %.3f %.3f %.3f %.3f",
                    eye, p.x, p.y, p.z, q.x, q.y, q.z, q.w, std::tan(fov.angleLeft),
                    std::tan(fov.angleRight), std::tan(fov.angleUp), std::tan(fov.angleDown));
            }
        }
        views.middle = middles;
        views.asked = refresh;
        const XrPosef was_head = std::exchange(raw_head, views.head);
        located_at = std::chrono::steady_clock::now(), located_in = refresh;
        if (show_eyes) TryRuntime(views, was_head);
        static const double calm_hertz = [] {
            const char* const env = std::getenv("SHADGT_VR_HEAD_CALM_HZ");
            return env && *env ? std::clamp(std::strtod(env, nullptr), 0.05, 3.0) : 1.0;
        }();
        calm.Follow(PlaceOf(views.head), Seconds(time), calm_hertz);
        head_eyes = eyes_in_head;
        Views kept = views;
        KeepCalm(kept, time);
        const HeadsAhead ahead = LocateAhead(views, eyes_in_head);
        std::scoped_lock lock{g_views_mutex};
        KeepAsked(kept);
        g_heads_asked.ignored = time_ignored;
        g_views = views;
        g_heads_ahead = ahead;
    }

    /// The place of this refresh into the ring; refreshes that were skipped get one between their neighbours'.
    void KeepAsked(const Views& now) {
        auto& ring = g_heads_asked.places;
        const Views before = ring[asked_last % ring.size()];
        const u64 gone = now.asked - asked_last;
        if (before.valid && before.asked == asked_last && before.middle == now.middle && gone >= 2 && gone <= 4) {
            for (u64 i = 1; i < gone; ++i) {
                const float part = float(i) / float(gone);
                const auto between = [&](XrPosef& to, const XrPosef& a) {
                    XrVector3f& p = to.position;
                    p = {a.position.x + (p.x - a.position.x) * part, a.position.y + (p.y - a.position.y) * part, a.position.z + (p.z - a.position.z) * part};
                };
                Views one = now; // (the turn is the later one: the headset's software sees to that)
                between(one.head, before.head), between(one.eye[0], before.eye[0]), between(one.eye[1], before.eye[1]);
                one.asked = asked_last + i, one.time = before.time + XrTime(double(now.time - before.time) * part);
                ring[one.asked % ring.size()] = one;
            }
        }
        ring[now.asked % ring.size()] = now;
        asked_last = now.asked;
    }

    /// PERF-GT7-875: how long before its refresh a picture's place of the head is, ms. SHADGT_VR_HEAD_AHEAD_MS, else 15; -1: the mean
    /// that the newest place would have had: then only the spread changes.
    double HeadAge() const {
        static const double set = [] {
            const char* const env = std::getenv("SHADGT_VR_HEAD_AHEAD_MS");
            return env && *env ? std::clamp(std::strtod(env, nullptr), -1.0, 60.0) : 15.0;
        }();
        return set >= 0 ? set : usual_age;
    }

    double Seconds(XrTime time) const { // since the first: a double keeps no nanoseconds of the runtime's own
        return double(time - display_begun) * 1e-9;
    }
    static Shake::Place PlaceOf(const XrPosef& pose) {
        return {pose.position.x, pose.position.y, pose.position.z};
    }
    static double Apart(const XrPosef& a, const XrPosef& b) { ///< mm
        return Shake::Length(Shake::Less(PlaceOf(a), PlaceOf(b))) * 1000;
    }
    /// DIAG-GT7-955: whether the runtime keeps to the time it is asked for, and whether it tells a new place all the time or one for each
    /// refresh: two other times at once here, the same time again at the refresh's end. In release builds too: it takes a moving head.
    void TryRuntime(const Views& views, const XrPosef& was) {
        tried.valid = false;
        Views past = views, on = views;
        if (!HeadAt(views.time - 100'000'000, past) || !HeadAt(views.time + XrDuration(refresh_length), on)) return;
        const double by = Apart(on.head, views.head);
        tries.past += Apart(past.head, views.head), tries.next += by, ++tries.count;
        if (Apart(was, views.head) > 0.1) { // a still head tells nothing
            if (by > 0.02) heeds = std::min(heeds + 1, 60u); else if (heeds != 0) --heeds;
            unheeded = by > 0.02 ? 0 : std::min(unheeded + 1, 60u);
            if (heeds > 30) time_heeded = true, time_ignored = false;
            else if (unheeded >= 8) time_heeded = false, time_ignored = true;
        }
        tried = views, tried_at = std::chrono::steady_clock::now();
    }
    void TryRuntimeAgain() {
        Views now = tried;
        if (!tried.valid || !HeadAt(tried.time, now)) return;
        ++tries.agains;
        tries.later += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tried_at).count();
        tries.again += Apart(now.head, tried.head);
        const XrQuaternionf turn = SeenFrom(tried.head, now.head).orientation;
        tries.again_turn += 2 * std::asin(std::min(1.0, std::sqrt(double(turn.x) * turn.x + double(turn.y) * turn.y + double(turn.z) * turn.z))) * 57.29578;
        tried.valid = false;
    }

    /// The head and its eyes at that time, as the runtime sees it now.
    bool HeadAt(XrTime time, Views& one) const {
        XrSpaceLocation at{XR_TYPE_SPACE_LOCATION};
        constexpr XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
        if (!XR_SUCCEEDED(xrLocateSpace(head, space, time, &at)) || (at.locationFlags & need) != need) return false;
        one.head = at.pose, one.time = time;
        for (u32 eye = 0; eye < 2; ++eye) one.eye[eye] = Placed(at.pose, head_eyes[eye]);
#ifdef RYGT_VR_DEV
        PretendMotion(one);
#endif
        return true;
    }
    /// PERF-GT7-949 (SHADGT_VR_HEAD_CALM=<mm>, 0: off): a rig shakes the driver's head, and the car's inside shook with it in the picture.
    void KeepCalm(Views& one, XrTime when) const {
        static const double least = [] {
            const char* const env = std::getenv("SHADGT_VR_HEAD_CALM");
            return env && *env ? std::clamp(std::strtod(env, nullptr), 0.0, 20.0) * 1e-3 : 0.0;
        }();
        if (least <= 0.0 || !Ab::Side('F')) return;
        const Shake::Place off = calm.Off(PlaceOf(one.head), Seconds(when), least);
        for (XrPosef* const pose : {&one.head, &one.eye[0], &one.eye[1]}) {
            pose->position.x += float(off[0]), pose->position.y += float(off[1]), pose->position.z += float(off[2]);
        }
    }

    /// DIAG-GT7-949: what became of each refresh, and how far the place its picture was handed over with is from where the head really was,
    /// asked again once that time has passed. How much that changes from one refresh to the next is what trembles before the eyes.
    enum Kind : u32 { kReal, kLate, kMadeUp, kAgain, kKinds };
    struct ToldPlace {
        XrTime time = 0;
        Shake::Place place{};
        Kind kind = kReal;
    };
    struct KindCount {
        u32 places = 0, steps = 0, slacks = 0;
        double off = 0, off_most = 0, step = 0, step_most = 0, slack = 0, slack_least = 1e9;
        std::array<u32, 6> early{}; ///< handed over so many ms before: under 2, 4, 6, 8, 12, more
    };
    void NotePlace(const Views& seen, Kind kind, XrTime shown_for) {
        const size_t slot = told_at++ % told_places.size();
        told_places[slot] = {};
        if (seen.middle != middles) { // drawn before the middle was set anew
            off_known = false;
            return;
        }
        told_places[slot] = {shown_for, PlaceOf(seen.head), kind};
        drawn_meter.Take(told_places[slot].place, Seconds(shown_for));
#ifdef RYGT_VR_DEV
        SideCount* const side = SideNow();
        if (side) side->drawn.Take(told_places[slot].place, Seconds(shown_for));
#endif
        // Three refreshes back: past, and well within what a runtime has to remember.
        const ToldPlace& past = told_places[(told_at + told_places.size() - 4) % told_places.size()];
        Views truth;
        if (past.time == 0 || shown_for - past.time > 90'000'000 || !HeadAt(past.time, truth)) {
            off_known = false;
            return;
        }
        head_meter.Take(PlaceOf(truth.head), Seconds(past.time));
        const Shake::Place off = Shake::Less(past.place, PlaceOf(truth.head));
        KindCount& count = kinds[past.kind];
        const double apart = Shake::Length(off) * 1000, step = Shake::Length(Shake::Less(off, was_off)) * 1000;
        const bool known = std::exchange(off_known, true);
        was_off = off;
        count.off += apart, count.off_most = std::max(count.off_most, apart), ++count.places;
        if (!known) return;
        count.step += step, count.step_most = std::max(count.step_most, step), ++count.steps;
#ifdef RYGT_VR_DEV
        if (side) side->place_step += step, ++side->place_steps;
#endif
    }
    /// DIAG-GT7-956 (SHADGT_VR_HEAD_RECORD=<file>): where the head is and what the pictures were handed over with, once a refresh, to try
    /// filters on a real drive. 88 bytes each, 8 KB a second; a thread of its own writes them every ten seconds, for an hour at most.
    struct HeadLine {
        double asked = 0, shown = 0; ///< seconds: when it was asked for (the PC's steady clock), the refresh it was handed over for
        XrPosef head{}, told{};      ///< seven floats each: the turn (x, y, z, w), then the place in metres
        u32 kind = 0, refresh = 0, asked_in = 0, middle = 0;
    };
    static_assert(sizeof(HeadLine) == 88);
    void RecordHead(const Views& seen, Kind kind, XrTime shown_for) {
        static const char* const path = [] {
            const char* const env = std::getenv("SHADGT_VR_HEAD_RECORD");
            return env && *env ? env : nullptr;
        }();
        if (!path || head_written > 324'000 || located_in != refresh) return;
        HeadLine& line = head_lines.emplace_back();
        line.asked = std::chrono::duration<double>(located_at.time_since_epoch()).count(), line.shown = Seconds(shown_for);
        line.head = raw_head, line.told = seen.head;
        line.kind = kind, line.refresh = u32(refresh), line.asked_in = u32(seen.asked), line.middle = middles;
        if (head_lines.size() >= 900) WriteHeads(path);
    }
    void WriteHeads(const char* path) {
        head_written += u32(head_lines.size());
        std::thread([path, all = head_written, lines = std::exchange(head_lines, {})] {
            static std::mutex one;
            static bool told = false;
            std::scoped_lock lock{one};
            std::FILE* const file = std::fopen(path, "ab");
            const bool done = file && std::fwrite(lines.data(), sizeof(HeadLine), lines.size(), file) == lines.size();
            if (file) std::fclose(file);
            if (!std::exchange(told, true) || !done) Log("DIAG-GT7-956: %s the head's places to %s (%u so far)", done ? "writes" : "could NOT write", path, all);
        }).detach();
        head_lines.reserve(900);
    }
    void NoteSlack(Kind kind, XrTime shown_for) {
        LARGE_INTEGER counter;
        XrTime now = 0;
        if (!g_time_of_counter || !QueryPerformanceCounter(&counter) || !XR_SUCCEEDED(g_time_of_counter(g_instance, &counter, &now))) return;
        const double slack = double(shown_for - now) * 1e-6;
        KindCount& count = kinds[kind];
        count.slack += slack, count.slack_least = std::min(count.slack_least, slack), ++count.slacks;
#ifdef RYGT_VR_DEV
        if (SideCount* const side = SideNow()) side->slack += slack, side->slack_least = std::min(side->slack_least, slack), ++side->slacks;
#endif
        ++count.early[slack < 2 ? 0 : slack < 4 ? 1 : slack < 6 ? 2 : slack < 8 ? 3 : slack < 12 ? 4 : 5];
    }
    void ReportPlaces(double seconds) const {
        constexpr std::array names{"new", "late", "made-up", "shown again"};
        for (u32 i = 0; i < kKinds; ++i) {
            const KindCount& c = kinds[i];
            if (c.slacks + c.places == 0) continue;
            const double p = std::max(c.places, 1u), s = std::max(c.slacks, 1u);
            Log("%s pictures, %u: the head's place off by %.2f mm, at most %.1f, by %.3f mm more or less than a refresh before, at most %.2f; handed over %.1f ms before their time, at least %.1f (under 2, 4, 6, 8, 12, more: %u %u %u %u %u %u)",
                names[i], std::max(c.places, c.slacks), c.off / p, c.off_most, c.step / std::max(c.steps, 1u), c.step_most, c.slack / s, c.slacks != 0 ? c.slack_least : 0.0, c.early[0], c.early[1], c.early[2], c.early[3], c.early[4], c.early[5]);
        }
        Log("the head moves %.1f cm/s; quicker than 3 Hz %.2f mm, at most %.1f, %.1f Hz up and down; the same of the places in the pictures: %.1f cm/s, %.2f mm, at most %.1f",
            head_meter.Speed() * 100, head_meter.Quick() * 1000, head_meter.quick_most * 1000, head_meter.Hertz(), drawn_meter.Speed() * 100, drawn_meter.Quick() * 1000, drawn_meter.quick_most * 1000);
        if (const double n = tries.count; n != 0) {
            Log("DIAG-GT7-955: the head's place asked again %.1f ms later, for the same time: %.3f mm, %.4f degrees apart; asked at once for a refresh on: %.3f mm, for 100 ms ago: %.3f mm; the time is %s",
                tries.later / std::max(tries.agains, 1u), tries.again / std::max(tries.agains, 1u), tries.again_turn / std::max(tries.agains, 1u), tries.next / n, tries.past / n, time_heeded ? "kept to" : time_ignored ? "not kept to" : "kept to or not, not known yet");
        }
        Log("%.2f uneven steps a second; the delay started over %u times; a refresh waits %.2f ms for the headset's images, %.2f ms for the card, %.2f ms for the fps display", double(uneven) / seconds, delay_resets,
            image_sum / std::max(take_count, 1u), fence_sum / std::max(take_count, 1u), card_sum / std::max(take_count, 1u));
        if (in_direct3d) Log("FEAT-GT7-1196: a refresh waits %.2f ms for Direct3D's earlier copies, %.2f ms for its own (with the word d3dtime only)", direct3d_wait / std::max(take_count, 1u), direct3d_run / std::max(take_count, 1u));
    }

    /// Here and not in PoseHook: that is a thread of the game's, and these calls go through whatever sits on top of OpenXR.
    HeadsAhead LocateAhead(const Views& views, const std::array<XrPosef, 2>& eyes_in_head) {
        HeadsAhead ahead;
        if (!HeadAtShow() || !show_eyes || !InOrder() || !EvenMotion() || RacePictureLimit() != 0 || lag_count == 0) {
            return ahead;
        }
        const auto from = std::chrono::steady_clock::now();
        ahead.delay = delay;
        ahead.first = std::max(s64(g_steps_taken.load(std::memory_order_relaxed)) + delay, s64(refresh) + 1);
        for (size_t i = 0; i < ahead.places.size(); ++i) {
            const double later = double(ahead.first + s64(i) - s64(refresh)) * refresh_length - HeadAge() * 1e6;
            HeadsAhead::Place& place = ahead.places[i];
            place.time = last_time + XrDuration(std::min(later, 100e6));
            Views one = views;
            if (!HeadAt(place.time, one)) {
                if (i == 0) return {};
                place = ahead.places[i - 1];
                continue;
            }
            KeepCalm(one, time_heeded ? one.time : views.time);
            place.head = one.head, place.eye = one.eye;
        }
        ahead.valid = true;
        const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        ahead_ms += took, ahead_most = std::max(ahead_most, took), ++ahead_count;
        ahead_lead += double(ahead.places[0].time - last_time) * 1e-6;
#ifdef RYGT_VR_DEV
        CompareAhead(ahead);
#endif
        return ahead;
    }
#ifdef RYGT_VR_DEV
    /// Does the runtime heed the time it is asked for? The same refresh located twice, a refresh apart, should differ less than two
    /// refreshes located at once, as long as the head moves.
    void CompareAhead(const HeadsAhead& ahead) {
        const auto apart = [](const XrPosef& a, const XrPosef& b, std::array<double, 2>& sum) {
            const double x = a.position.x - b.position.x, y = a.position.y - b.position.y, z = a.position.z - b.position.z;
            const XrQuaternionf turn = SeenFrom(a, b).orientation;
            sum[0] += std::sqrt(x * x + y * y + z * z) * 1000;
            sum[1] += 2 * std::asin(std::min(1.0, std::sqrt(double(turn.x) * turn.x + double(turn.y) * turn.y + double(turn.z) * turn.z))) * 57.29578;
        };
        const s64 last = ahead.first - ahead_before.first;
        if (ahead_before.valid && last >= 0 && last < s64(ahead.places.size())) {
            apart(ahead.places[0].head, ahead_before.places[size_t(last)].head, apart_same);
            apart(ahead.places[0].head, ahead.places[1].head, apart_next);
            ++apart_count;
        }
        ahead_before = ahead;
    }

    // DIAG-GT7-877: RYGT_VR_AB with 5 (SHADGT_VR_HEAD_AT_SHOW), 6 (.._WAIT_LATE_MS), 9 (.._DELAY_KEEP), 0 (.._LOCK_CLOCK) or 1 (all): how even the
    // pictures are on each side. The switch itself has to be on too. Give stretches of 10 s or more: RYGT_VR_AB_STRETCH=10.
    struct SideCount {
        u64 passed = 0, used = 0, pictures = 0, filled = 0, uneven = 0, repeats = 0, wrong = 0, delays = 0, slow = 0, waits = 0, waits_won = 0, ages = 0;
        double age = 0, age_squares = 0;
        double place_step = 0, slack = 0, slack_least = 1e9; // DIAG-GT7-949
        u64 place_steps = 0, slacks = 0;
        Shake::Meter drawn;
    };
    static constexpr std::array<char, 20> kSideLetters{'5', '6', '9', '0', '1', 't', 'H', 'O', 'F', 'L', 'E', 'C', 'B', 'D', 'T', 'G', 'Z', '#', ']', '~'};
    /// The side that is up, or null: no comparison, or it has only just changed.
    SideCount* SideNow() {
        if (!Ab::g_on || !show_eyes || !Ab::g_begun.load(std::memory_order_relaxed)) return nullptr;
        const char what = Ab::g_what.load(std::memory_order_relaxed);
        const bool now = Ab::g_side.load(std::memory_order_relaxed);
        const auto letter = std::ranges::find(kSideLetters, what);
        if (letter == kSideLetters.end()) return nullptr;
        if (what != side_what || now != side_new) side_what = what, side_new = now, side_since = refresh;
        const double settle = std::min(2.0, Ab::Stretch() / 4) * 90;
        return double(refresh - side_since) < settle ? nullptr : &side_counts[size_t(letter - kSideLetters.begin())][now];
    }
    void ReportSides() const {
        for (size_t i = 0; i < kSideLetters.size(); ++i) {
            for (u32 side = 0; side < 2; ++side) {
                const SideCount& c = side_counts[i][side];
                if (c.passed == 0) continue;
                const double seconds = double(c.passed) * refresh_length * 1e-9, n = double(std::max<u64>(c.ages, 1)), mean = c.age / n;
                Log("by turns %c, %s, %.0f s: %.1f pictures/s, %.1f made up; a second: %.2f uneven, %.2f wrong, %.2f repeats, %.2f delay changes, %.2f takes over 6 ms; head %.1f ms old, give or take %.2f; "
                    "refreshes %llu passed, %llu used; waited %llu times, %llu in time",
                    kSideLetters[i], side ? "new" : "old", seconds, double(c.pictures) / seconds, double(c.filled) / seconds, double(c.uneven) / seconds, double(c.wrong) / seconds, double(c.repeats) / seconds, double(c.delays) / seconds,
                    double(c.slow) / seconds, mean, std::sqrt(std::max(c.age_squares / n - mean * mean, 0.0)), static_cast<unsigned long long>(c.passed),
                    static_cast<unsigned long long>(c.used), static_cast<unsigned long long>(c.waits), static_cast<unsigned long long>(c.waits_won));
                Log("by turns %c, %s: the place's error changes by %.3f mm a refresh; the pictures' places quicker than 3 Hz %.3f mm; handed over %.2f ms before their time, at least %.1f", kSideLetters[i], side ? "new" : "old",
                    c.place_step / double(std::max<u64>(c.place_steps, 1)), c.drawn.Quick() * 1000, c.slack / double(std::max<u64>(c.slacks, 1)), c.slacks != 0 ? c.slack_least : 0.0);
            }
        }
    }
#endif

    int64_t ChainFormat(bool swapped) const {
        return in_direct3d ? int64_t{Direct3D::Format(swapped)} : int64_t{swapped ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB};
    }
    bool MakeChain(Chain& chain, const Picture& picture) {
        if (chain.handle != XR_NULL_HANDLE && chain.width == picture.width &&
            chain.height == picture.height && chain.layers == picture.layers &&
            chain.swapped == picture.swapped) {
            return true;
        }
        if (chain.handle != XR_NULL_HANDLE) {
            if (in_direct3d) {
                if (!direct3d.WaitAll(chain.shared)) {
                    Log("Direct3D's copy to the headset failed");
                    lost = true;
                    return false;
                }
                direct3d.Free(chain.shared);
                direct3d.Close(chain.straight);
            }
            xrDestroySwapchain(chain.handle); // its last copy was waited for
        }
        chain = {};
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                          XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        info.format = ChainFormat(picture.swapped);
        info.sampleCount = 1;
        info.width = picture.width;
        info.height = picture.height;
        info.faceCount = 1;
        info.arraySize = picture.layers;
        info.mipCount = 1;
        if (!Ok(xrCreateSwapchain(session, &info, &chain.handle), "xrCreateSwapchain")) {
            chain.handle = XR_NULL_HANDLE;
            return false;
        }
        u32 count = 0;
        xrEnumerateSwapchainImages(chain.handle, 0, &count, nullptr);
        if (in_direct3d) {
            chain.direct3d_images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        } else {
            chain.images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        }
        if (!Ok(xrEnumerateSwapchainImages(
                    chain.handle, count, &count,
                    in_direct3d ? reinterpret_cast<XrSwapchainImageBaseHeader*>(chain.direct3d_images.data())
                                : reinterpret_cast<XrSwapchainImageBaseHeader*>(chain.images.data())),
                "xrEnumerateSwapchainImages")) {
            return false;
        }
        const char* closed = "";
        if (in_direct3d) {
            std::vector<ID3D11Texture2D*> textures;
            for (const XrSwapchainImageD3D11KHR& image : chain.direct3d_images) textures.push_back(image.texture);
            closed = direct3d.Open(chain.straight, textures, picture.width, picture.height, picture.layers, picture.swapped);
            Log("PERF-GT7-1197: Vulkan writes the headset's images %s%s", closed ? "through a copy of Direct3D's: " : "itself", closed ? closed : "");
        }
        if (in_direct3d && (closed || Dev("d3dturns")) && !direct3d.Make(chain.shared, picture.width, picture.height, picture.layers, picture.swapped)) {
            Log("no memory for a picture shared with Direct3D: the headset stops");
            lost = true; // it would be tried again with every picture
            return false;
        }
        chain.width = picture.width;
        chain.height = picture.height;
        chain.layers = picture.layers;
        chain.swapped = picture.swapped;
        Log("%s pictures in the headset: %ux%u", chain.layers == 2 ? "eye" : "flat", chain.width,
            chain.height);
        return true;
    }

    // --- The card in the upper left: the game's pictures a second (FEAT-GT7-392), the Sophy sign (FEAT-GT7-468), a test's title (FEAT-GT7-881) ---
    // SHADGT_VR_FPS=1 shows the number from the start; Insert turns it on and off. It counts new pictures of the game
    // that reached the headset, not the headset's own refreshes; with frame generation the made-up ones too, and both together
    // (FEAT-GT7-954). A picture that came too late, so that a made-up one took its place, is not a real one. The card is painted only when something on it changes.
    // The tag the game shows over a car in VR has no driver's name, so "(Sophy)" (FEAT-GT7-467) is not seen in a
    // VR race. While Sophy drives the computer cars, the word SOPHY stands beside the number, for the first
    // seconds after it took them (at the start and after each restart). SHADGT_GT7_SOPHY_VR_SIGN: the seconds,
    // 0 = never, always = as long as Sophy drives.
    /// It hangs a metre before the head, in the upper left quarter of the view; a pixel's size there (about 35 to a degree).
    static constexpr float kCardLeft = -0.46f, kCardTop = 0.36f, kCardPixel = 0.0005f;
    static int CounterSet() {
        const char* const env = std::getenv("SHADGT_VR_FPS");
        return env && (env[0] == '1' || env[0] == '2') ? env[0] - '0' : 0;
    }
    bool counter_on = CounterSet() != 0;
    /// FEAT-GT7-1198: room for the details (one size for the whole run). Insert goes from them to the number alone, to nothing, and back.
    const bool detailed = CounterSet() == 2;
    bool details_on = detailed;
    Cards::Detail detail;
    std::future<Cards::Card> painting; ///< takes a millisecond: not on this thread
    struct Sums {
        double time = 0;
        u64 card = 0, recorder = 0, missed = 0, skipped = 0;
        u64 pictures = 0;
    };
    std::array<Sums, 3> sums{}; ///< half a second apart
    u64 made_ever = 0; ///< pictures the game made, shown or not: the times are for one of these
    u64 missed_ever = 0, skipped_ever = 0; ///< refreshes of a race in motion without a new picture of the game's; those not used at all
    std::string detail_line;
    u32 detail_halves = 0, draws_were = 0;

    /// Every half second, with `sums` as new as `now`.
    void UpdateDetail(double now) {
        const auto get = [](const auto& from) { return from.load(std::memory_order_relaxed); };
        sums = {sums[1], sums[2], {now, get(Stats::g_card_ns), get(Stats::g_recorder_ns), missed_ever, skipped_ever, made_ever}};
        const auto a_picture = [&](size_t from, u64 Sums::*what) {
            const u64 pictures = sums[2].pictures - sums[from].pictures;
            return pictures != 0 && sums[from].time != 0 ? float(double(sums[2].*what - sums[from].*what) * 1e-6 / double(pictures)) : 0.0f;
        };
        detail.card_ms = a_picture(0, &Sums::card), detail.cpu_ms = a_picture(0, &Sums::recorder);
        detail.card_load = get(Stats::g_card_load), detail.card_mhz = get(Stats::g_card_mhz);
        detail.cpu_load = get(Stats::g_cpu_load), detail.cpu_mhz = get(Stats::g_cpu_mhz);
        const double seconds = sums[0].time != 0 ? std::max(now - sums[0].time, 0.5) : 1.0;
        detail.missed = u32(std::lround(double(sums[2].missed - sums[0].missed) / seconds)), detail.skipped = u32(std::lround(double(sums[2].skipped - sums[0].skipped) / seconds));
        std::shift_left(detail.past.begin(), detail.past.end(), 1);
        detail.past.back() = {a_picture(1, &Sums::card), u32(sums[2].missed - sums[1].missed)};
        const u32 draws = u32(AmdGpu::g_draws_repeated.load(std::memory_order_relaxed) + AmdGpu::g_draws_full.load(std::memory_order_relaxed)), pictures = u32(sums[2].pictures - sums[1].pictures);
        const u32 drawn = pictures != 0 ? (draws - draws_were) / pictures : 0;
        draws_were = draws;
        if (!show_eyes) return;
        char text[96];
        std::snprintf(text, sizeof(text), " %.1f/%.1f/%u/%u/%u/%u/%.0f,%.0f/%.0f", detail.past.back().card_ms, a_picture(1, &Sums::recorder), pictures, detail.past.back().missed, u32(sums[2].skipped - sums[1].skipped),
                      drawn, get(Stats::g_x), get(Stats::g_z), get(Stats::g_speed) * 3.6);
        detail_line += text;
        if (++detail_halves == 6) {
            Log("FEAT-GT7-1198: lap %u, load card %u cpu %u %%, clocks %u %u MHz; each half second card ms/recorder ms/pictures made/missed/skipped/draws/place/km/h:%s", get(Stats::g_lap), detail.card_load, detail.cpu_load,
                detail.card_mhz, detail.cpu_mhz, detail_line.c_str());
            detail_line.clear(), detail_halves = 0;
        }
    }
    double sign_seconds = [] {
        const char* const env = std::getenv("SHADGT_GT7_SOPHY_VR_SIGN");
        if (!env || !env[0]) {
            return 20.0;
        }
        return std::strcmp(env, "always") == 0 ? -1.0 : std::max(0.0, std::atof(env));
    }();
    bool insert_down = false, card_failed = false;
    u64 counted = 0;                               ///< pictures taken, ever
    u64 real_shown = 0, made_shown = 0;            ///< refreshes with a new picture of the game's, and with a made-up one, ever (FEAT-GT7-954)
    struct Counted {
        double time = 0;
        u64 real = 0, made = 0;
    };
    std::array<Counted, 3> counts{}; ///< half a second apart
    u32 counter_value = ~0u, counter_made = 0;
    double sign_since = 0.0;
    CoreTrial core_trial; ///< PERF-GT7-391
    struct CardShows {
        u32 value = ~0u; ///< ~0: no number
        u32 made = ~0u;  ///< ~0: no frame generation
        bool sophy = false;
        bool operator==(const CardShows&) const = default;
    };
    CardShows card_shows;
    bool card_visible = false;
    std::optional<Cards::Card> card_base; ///< without the number
    vk::Buffer card_buffer;
    u32* card_pixels = nullptr;

    /// A buffer of `pixels` pixels that this process writes and a headset picture is filled from.
    bool MakeSmallBuffer(u32 pixels, vk::Buffer& made, u32*& made_pixels) {
        const vk::Device device = g_vulkan->GetDevice();
        const auto [made_result, buffer] = device.createBuffer(
            {.size = pixels * 4, .usage = vk::BufferUsageFlagBits::eTransferSrc});
        if (made_result != vk::Result::eSuccess) {
            return false;
        }
        const auto needs = device.getBufferMemoryRequirements(buffer);
        const auto types = g_vulkan->GetPhysicalDevice().getMemoryProperties();
        constexpr auto want = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
        for (u32 type = 0; type < types.memoryTypeCount; ++type) {
            if (!(needs.memoryTypeBits >> type & 1) || (types.memoryTypes[type].propertyFlags & want) != want) {
                continue;
            }
            const auto [memory_result, memory] =
                device.allocateMemory({.allocationSize = needs.size, .memoryTypeIndex = type});
            if (memory_result != vk::Result::eSuccess) {
                continue;
            }
            void* at = nullptr;
            if (device.bindBufferMemory(buffer, memory, 0) != vk::Result::eSuccess ||
                device.mapMemory(memory, 0, VK_WHOLE_SIZE, {}, &at) != vk::Result::eSuccess) {
                return false;
            }
            made = buffer;
            made_pixels = static_cast<u32*>(at);
            return true;
        }
        return false;
    }

    /// FEAT-GT7-1198: the card with the details' room, painted on a thread of its own.
    void PaintDetailed(const CardShows& shows, bool split, bool fresh) {
        if (painting.valid()) {
            if (painting.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return;
            try {
                ShowCard(painting.get(), painted_shows);
            } catch (...) {
                card_failed = true;
            }
            if (card_failed) return;
        }
        if (!card_visible || (card_chain.filled && shows == card_shows && painted_details == details_on && !fresh)) return;
        painted_shows = shows, painted_details = details_on;
        try {
        painting = std::async(std::launch::async, [shows, split, details = details_on, detail = detail] {
            u32 width = std::max(Cards::kSplitWidth, (split ? Cards::kSplitWidth : Cards::kRateWidth) + 10 + Cards::kSophyWidth), height = Cards::kDetailTop + Cards::kDetailHeight;
#ifdef RYGT_VR_DEV
            const bool title = !Cards::Test().title.empty();
            if (title) width = std::max(width, Cards::kTitleWidth), height += 10 + Cards::kTitleHeight;
#endif
            Cards::Card card{width, height};
            Cards::Base(card, shows.value != ~0u, shows.sophy, split);
            if (shows.value != ~0u) split ? Cards::SplitRate(card, shows.value, shows.made) : Cards::Rate(card, shows.value);
            if (details) Cards::Details(card, detail);
#ifdef RYGT_VR_DEV
            if (title) Cards::Title(card, Cards::Test(), height - Cards::kTitleHeight);
#endif
            return card;
        });
        } catch (...) { // (no thread to be had)
            card_failed = true;
        }
    }
    CardShows painted_shows;
    bool painted_details = false;

    /// Twice a second: the pictures of the last second. Then the card, if anything on it changed.
    void UpdateCard() {
        if (KeyPressed(VK_INSERT, insert_down)) {
            if (detailed && counter_on && details_on) {
                details_on = false;
            } else {
                counter_on = !counter_on, details_on = detailed && counter_on;
            }
        }
        Stats::g_wanted.store(detailed, std::memory_order_relaxed); // (the log's line goes on while the card is hidden)
        bool fresh = false;
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now - counts[2].time >= 0.5) {
            counts = {counts[1], counts[2], {now, real_shown, made_shown}};
            if (detailed) UpdateDetail(now), fresh = details_on;
            if (counts[0].time != 0) {
                const double seconds = now - counts[0].time;
                counter_value = u32(std::lround(double(counts[2].real - counts[0].real) / seconds));
                counter_made = u32(std::lround(double(counts[2].real + counts[2].made - counts[0].real - counts[0].made) / seconds)) - counter_value; // so that the sum is right
            }
        }
        const bool driving = sign_seconds != 0.0 && RytySophy::DrivenCars() > 0;
        if (!driving) {
            sign_since = 0.0;
        } else if (sign_since == 0.0) {
            sign_since = now;
        }
        const bool split = Fill::Wanted(); // (one size for the whole run)
        const CardShows shows{counter_on ? counter_value : ~0u, counter_on && split && counter_value != ~0u ? counter_made : ~0u, driving && (sign_seconds < 0.0 || now - sign_since < sign_seconds)};
#ifdef RYGT_VR_DEV
        const bool title = !Cards::Test().title.empty();
#else
        constexpr bool title = false;
#endif
        card_visible = shows.value != ~0u || shows.sophy || title;
        if (card_failed) return;
        if (detailed) {
            PaintDetailed(shows, split, fresh);
            return;
        }
        if (!card_visible || (shows == card_shows && card_chain.filled)) {
            return;
        }
        if (!card_base || (shows.value != ~0u) != (card_shows.value != ~0u) || shows.sophy != card_shows.sophy) {
#ifdef RYGT_VR_DEV
            if (title) {
                card_base.emplace(Cards::kTitleWidth, Cards::kTitleTop + Cards::kTitleHeight);
                Cards::Title(*card_base, Cards::Test());
            } else
#endif
                card_base.emplace((split ? Cards::kSplitWidth : Cards::kRateWidth) + 10 + Cards::kSophyWidth, Cards::kRateHeight);
            Cards::Base(*card_base, shows.value != ~0u, shows.sophy, split);
        }
        Cards::Card card = *card_base;
        if (shows.value != ~0u) {
            if (split) {
                Cards::SplitRate(card, shows.value, shows.made);
            } else {
                Cards::Rate(card, shows.value);
            }
        }
        ShowCard(card, shows);
    }

    void ShowCard(const Cards::Card& card, const CardShows& shows) {
        if (!card_pixels && !MakeSmallBuffer(card.Width() * card.Height(), card_buffer, card_pixels)) {
            card_failed = true;
            Log("no memory for the card");
            return;
        }
        std::memcpy(card_pixels, card.Pixels().data(), card.Pixels().size() * sizeof(u32));
        Picture picture;
        picture.width = card.Width();
        picture.height = card.Height();
        picture.layers = 1;
        picture.swapped = false;
        if (Fill(card_chain, picture, card_buffer)) {
            card_shows = shows;
        } else {
            card_failed = true;
        }
    }

    /// The chain's next image, ready to be written. It may be held over several frames: xrEndFrame shows the one released last.
    static bool HoldImage(Chain& chain) {
        if (chain.held) {
            return true;
        }
        if (!chain.acquired && !Ok(xrAcquireSwapchainImage(chain.handle, nullptr, &chain.held_at), "xrAcquireSwapchainImage")) {
            return false;
        }
        chain.acquired = true; // a wait that fails is tried again for this image, not for another one
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = XR_INFINITE_DURATION;
        chain.held = Ok(xrWaitSwapchainImage(chain.handle, &wait), "xrWaitSwapchainImage");
        return chain.held;
    }

    /// The same between two frames, where nothing may block: false, and not held, if the headset's software would have to be waited for.
    static bool HoldEarly(Chain& chain) {
        if (chain.held) return true;
        if (!chain.acquired && !Ok(xrAcquireSwapchainImage(chain.handle, nullptr, &chain.held_at), "xrAcquireSwapchainImage")) return false;
        chain.acquired = true;
        const XrSwapchainImageWaitInfo look{.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, .timeout = 0};
        return chain.held = xrWaitSwapchainImage(chain.handle, &look) == XR_SUCCESS; // (XR_TIMEOUT_EXPIRED is no error)
    }

    /// It is held, and the headset's software is done reading it.
    static bool Free(const Chain& chain) { return chain.held && (chain.straight.images.empty() || chain.ThroughCopy() || chain.straight.free); }

    /// Copies a finished picture into the chain's next image.
    bool Fill(Chain& chain, const Picture& picture, vk::Buffer from_buffer = {}) {
        const Filling one{&chain, &picture, from_buffer};
        return Fill({&one, 1}) == 1;
    }
    struct Filling {
        Chain* chain;
        const Picture* picture;
        vk::Buffer from_buffer{};
    };
    /// Several at once, with one submission and one wait for the card (PERF-GT7-876). How many of them, from the first on, were done.
    size_t Fill(std::span<const Filling> all) {
        return Fill(all, [](vk::CommandBuffer) { return true; });
    }
    /// `first`: what the same commands do before the copies; false: nothing is copied, and the last picture stays.
    template <typename F>
    size_t Fill(std::span<const Filling> all, F&& first) {
        (void)copy_commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        if (!first(copy_commands)) {
            (void)copy_commands.end();
            return 0;
        }
        const auto images_from = std::chrono::steady_clock::now();
        std::array<vk::Image, 2> targets{};
        size_t count = 0;
        for (; count < std::min(all.size(), targets.size()); ++count) {
            Chain& chain = *all[count].chain;
            if (!MakeChain(chain, *all[count].picture)) {
                break;
            }
            if (!HoldImage(chain)) {
                break;
            }
            if (!chain.ThroughCopy()) targets[count] = in_direct3d ? chain.straight.images[chain.held_at].image : vk::Image{chain.images[chain.held_at].image};
        }
        image_sum += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - images_from).count();
        if (count == 0) {
            (void)copy_commands.end();
            return 0;
        }
        if (in_direct3d) {
            const auto wait_from = std::chrono::steady_clock::now();
            for (size_t i = 0; i < count; ++i) {
                Chain& chain = *all[i].chain;
                if (chain.ThroughCopy() ? direct3d.Wait(chain.shared.Now()) : direct3d.WaitReady(chain.straight)) continue;
                (void)copy_commands.end();
                Log("Direct3D's copy to the headset failed");
                lost = true;
                return 0;
            }
            direct3d_wait += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait_from).count();
        }
        for (size_t i = 0; i < count; ++i) {
          const Picture& picture = *all[i].picture;
          // FEAT-GT7-1196: Direct3D gets each layer as a picture of its own.
          const bool through_copy = all[i].chain->ThroughCopy();
          for (u32 part = 0; part < (through_copy ? picture.layers : 1); ++part) {
            const u32 layers = through_copy ? 1 : picture.layers;
            const vk::Image target = through_copy ? all[i].chain->shared.Now().parts[part].image : targets[i];
            const auto barrier = [&](vk::ImageLayout from, vk::ImageLayout to, vk::AccessFlags2 before,
                                     vk::AccessFlags2 after) {
                const vk::ImageMemoryBarrier2 image{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = before,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .dstAccessMask = after,
                    .oldLayout = from,
                    .newLayout = to,
                    .srcQueueFamilyIndex = to == vk::ImageLayout::eGeneral ? copy_family : VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = to == vk::ImageLayout::eGeneral ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED, // (to Direct3D)
                    .image = target,
                    .subresourceRange = Range(layers),
                };
                copy_commands.pipelineBarrier2(
                    vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &image});
            };
            barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, {},
                    vk::AccessFlagBits2::eTransferWrite);
            vk::ImageSubresourceLayers source = Layers(layers);
            source.baseArrayLayer = part;
            const vk::ImageCopy region{.srcSubresource = source,
                                       .dstSubresource = Layers(layers),
                                       .extent = {picture.width, picture.height, 1}};
            if (all[i].from_buffer) {
                const vk::BufferImageCopy whole{.imageSubresource = Layers(1), .imageExtent = {picture.width, picture.height, 1}};
                copy_commands.copyBufferToImage(all[i].from_buffer, target, vk::ImageLayout::eTransferDstOptimal, whole);
            } else {
                CmdBuf{copy_commands}.copyImage(vk::Image{picture.image}, vk::ImageLayout::eGeneral, target,
                                                vk::ImageLayout::eTransferDstOptimal, region);
            }
            barrier(vk::ImageLayout::eTransferDstOptimal, in_direct3d ? vk::ImageLayout::eGeneral : vk::ImageLayout::eColorAttachmentOptimal,
                    vk::AccessFlagBits2::eTransferWrite,
                    in_direct3d ? vk::AccessFlags2{} : vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite);
          }
        }
        (void)copy_commands.end();
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &copy_commands};
        const vk::Device device = g_vulkan->GetDevice();
        const auto fence_from = std::chrono::steady_clock::now();
        const bool copied = copy_queue.submit(submit, fence) == vk::Result::eSuccess &&
                            device.waitForFences(fence, true, ~0ull) == vk::Result::eSuccess;
        if (!copied) {
            Log("a copy to the headset failed");
            lost = true; // the device is gone
            return 0;
        }
        (void)device.resetFences(fence);
        if (in_direct3d) {
            std::array<Direct3D::Copy, 2> copies{};
            size_t through = 0;
            for (size_t i = 0; i < count; ++i) {
                if (all[i].chain->ThroughCopy()) copies[through++] = {&all[i].chain->shared, all[i].chain->direct3d_images[all[i].chain->held_at].texture};
            }
            if (through != 0 && !direct3d.Run({copies.data(), through})) {
                Log("Direct3D's copy to the headset failed");
                lost = true;
                return 0;
            }
#ifdef RYGT_VR_DEV
            if (Dev("d3dtime")) { // how long Direct3D's copy takes, the card's queue and all: waited for at once
                const auto run_from = std::chrono::steady_clock::now();
                for (size_t i = 0; i < through; ++i) (void)direct3d.WaitAll(*copies[i].from);
                direct3d_run += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - run_from).count();
            }
#endif
        }
        fence_sum += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - fence_from).count();
        for (size_t i = 0; i < count; ++i) {
            all[i].chain->held = all[i].chain->acquired = false;
            Direct3D::Given(all[i].chain->straight);
            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            if (!Ok(xrReleaseSwapchainImage(all[i].chain->handle, &release), "xrReleaseSwapchainImage")) {
                return i;
            }
            all[i].chain->filled = true;
        }
#ifdef RYGT_VR_DEV
        if (in_direct3d && Dev("d3dtime")) { // and how long until the card has done what the headset's software asked for when it got them back
            const auto run_from = std::chrono::steady_clock::now();
            for (size_t i = 0; i < count; ++i) {
                if (!all[i].chain->ThroughCopy()) (void)direct3d.WaitReady(all[i].chain->straight), Direct3D::Given(all[i].chain->straight);
            }
            direct3d_run += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - run_from).count();
        }
#endif
        return count;
    }

    // --- The menus' panel (FEAT-GT7-318) ---
    // A quad layer looks coarse: the headset's compositor draws it into a view of few pixels. So the panel
    // is drawn here into the same four views as a race's eyes, at the headset's density where they look.

    static constexpr float kPanelHalf = 1.2f, kPanelAway = 2.0f; // metres

    /// A picture of our own, with a view for the panel's shader.
    struct Drawn {
        Picture picture;
        vk::ImageView view;
    };

    bool MakeDrawn(Drawn& drawn, u32 width, u32 height, u32 layers, u32 levels, vk::ImageUsageFlags usage) {
        const vk::Device device = g_vulkan->GetDevice();
        Picture& picture = drawn.picture;
        if (picture.image && picture.width == width && picture.height == height) {
            return true;
        }
        if (picture.image) { // what used it was waited for
            device.destroyImageView(drawn.view);
            vmaDestroyImage(g_vulkan->GetAllocator(), picture.image, picture.memory);
            drawn = {};
        }
        const VkImageCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {width, height, 1},
            .mipLevels = levels,
            .arrayLayers = layers,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = static_cast<VkImageUsageFlags>(usage),
        };
        const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO, .priority = Vulkan::TargetMemoryPriority};
        if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &allocation, &picture.image, &picture.memory, nullptr) !=
            VK_SUCCESS) {
            drawn = {};
            return false;
        }
        const auto [result, view] = device.createImageView(
            {.image = vk::Image{picture.image},
             .viewType = layers == 2 ? vk::ImageViewType::e2DArray : vk::ImageViewType::e2D,
             .format = vk::Format::eR8G8B8A8Unorm,
             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, levels, 0, layers}});
        if (result != vk::Result::eSuccess) {
            vmaDestroyImage(g_vulkan->GetAllocator(), picture.image, picture.memory);
            drawn = {};
            return false;
        }
        drawn.view = view;
        picture.width = width;
        picture.height = height;
        picture.layers = layers;
        return true;
    }

    bool MakePanelPipeline() {
        if (panel_tried) {
            return bool(panel_pipeline);
        }
        panel_tried = true;
        const vk::Device device = g_vulkan->GetDevice();
        const vk::SamplerCreateInfo sampler{.magFilter = vk::Filter::eLinear,
                                            .minFilter = vk::Filter::eLinear,
                                            .mipmapMode = vk::SamplerMipmapMode::eLinear,
                                            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
                                            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
                                            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
                                            .maxLod = VK_LOD_CLAMP_NONE};
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{
            {{0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
             {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute}}};
        const vk::DescriptorSetLayoutCreateInfo set_info{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = 2,
            .pBindings = bindings.data()};
        const vk::PushConstantRange push{vk::ShaderStageFlagBits::eCompute, 0, sizeof(PanelPush)};
        const vk::ShaderModule module = CompileSPV(VR_PANEL_COMP, device);
        vk::DescriptorSetLayout set_layout;
        if (module && device.createSampler(&sampler, nullptr, &panel_sampler) == vk::Result::eSuccess &&
            device.createDescriptorSetLayout(&set_info, nullptr, &set_layout) == vk::Result::eSuccess) {
            const vk::PipelineLayoutCreateInfo layout_info{.setLayoutCount = 1,
                                                           .pSetLayouts = &set_layout,
                                                           .pushConstantRangeCount = 1,
                                                           .pPushConstantRanges = &push};
            if (device.createPipelineLayout(&layout_info, nullptr, &panel_layout) == vk::Result::eSuccess) {
                const vk::ComputePipelineCreateInfo info{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
                    .layout = panel_layout};
                if (device.createComputePipelines({}, 1, &info, nullptr, &panel_pipeline) != vk::Result::eSuccess) {
                    panel_pipeline = nullptr;
                }
            }
        }
        device.destroyShaderModule(module);
        Log(panel_pipeline ? "the menus are drawn into the headset's views" : "the menus' panel could not be built");
        return bool(panel_pipeline);
    }

    static void Barrier(vk::CommandBuffer list, VkImage image, u32 level, u32 levels, u32 layers, vk::ImageLayout from,
                        vk::ImageLayout to) {
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .oldLayout = from,
            .newLayout = to,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk::Image{image},
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, level, levels, 0, layers}};
        list.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    }

    /// Runs what `commands` holds now and waits for it.
    bool RunCommands() {
        (void)commands.end();
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &commands};
        const vk::Device device = g_vulkan->GetDevice();
        if (queue.submit(submit, fence) != vk::Result::eSuccess ||
            device.waitForFences(fence, true, ~0ull) != vk::Result::eSuccess) {
            Log("the menus' panel could not be drawn");
            lost = true; // the device is gone
            return false;
        }
        (void)device.resetFences(fence);
        return true;
    }

    /// Takes a flat picture over as the panel's, with smaller versions of itself.
    bool LoadPanel(const Picture& flat) {
        constexpr u32 kLevels = 5;
        if (!MakePanelPipeline() ||
            !MakeDrawn(panel, flat.width, flat.height, 1, kLevels,
                       vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                           vk::ImageUsageFlagBits::eSampled)) {
            return false;
        }
        const VkImage image = panel.picture.image;
        (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        Barrier(commands, image, 0, kLevels, 1, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral);
        const vk::ImageCopy region{
            .srcSubresource = Layers(1), .dstSubresource = Layers(1), .extent = {flat.width, flat.height, 1}};
        CmdBuf{commands}.copyImage(vk::Image{flat.image}, vk::ImageLayout::eGeneral, vk::Image{image},
                                   vk::ImageLayout::eGeneral, region);
        for (u32 level = 1; level < kLevels; ++level) {
            Barrier(commands, image, level - 1, 1, 1, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral);
            const auto corner = [&](u32 of) {
                return vk::Offset3D{s32(std::max(flat.width >> of, 1u)), s32(std::max(flat.height >> of, 1u)), 1};
            };
            const vk::ImageBlit half{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, level - 1, 0, 1},
                .srcOffsets = std::array<vk::Offset3D, 2>{vk::Offset3D{0, 0, 0}, corner(level - 1)},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, level, 0, 1},
                .dstOffsets = std::array<vk::Offset3D, 2>{vk::Offset3D{0, 0, 0}, corner(level)}};
            CmdBuf{commands}.blitImage(vk::Image{image}, vk::ImageLayout::eGeneral, vk::Image{image},
                                       vk::ImageLayout::eGeneral, half, vk::Filter::eLinear);
        }
        panel.picture.swapped = flat.swapped;
        return RunCommands();
    }

    struct PanelPush {
        float turned[2][4], at[2][4], tangents[2][4], panel[4];
        Color::Words color;
    };
    static_assert(sizeof(PanelPush) == 128); // what every card takes

    void DispatchPanel(const Drawn& into, const Views& views, const FocusShown& part, bool fade) {
        PanelPush push{};
        for (u32 eye = 0; eye < 2; ++eye) {
            const XrPosef& pose = views.eye[eye];
            const XrFovf& fov = views.fov[eye];
            const float left = std::tan(fov.angleLeft), right = std::tan(fov.angleRight);
            const float up = std::tan(fov.angleUp), down = std::tan(fov.angleDown);
            const float x = 0.5f / part.zoom_x, y = 0.5f / part.zoom_y;
            const std::array<float, 4> turned{pose.orientation.x, pose.orientation.y, pose.orientation.z,
                                              pose.orientation.w};
            const std::array<float, 4> at{pose.position.x, pose.position.y, pose.position.z, 0.0f};
            const std::array<float, 4> tangents{
                left + (right - left) * (part.x - x), left + (right - left) * (part.x + x),
                up + (down - up) * (part.y - y), up + (down - up) * (part.y + y)};
            std::ranges::copy(turned, push.turned[eye]);
            std::ranges::copy(at, push.at[eye]);
            std::ranges::copy(tangents, push.tangents[eye]);
        }
        push.panel[0] = kPanelHalf;
        push.panel[1] = kPanelHalf * float(panel.picture.height) / float(panel.picture.width);
        push.panel[2] = kPanelAway;
        push.panel[3] = fade ? 1.0f : 0.0f;
        push.color = ColorWords(panel.picture.swapped);
        Barrier(commands, into.picture.image, 0, 1, 2, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral);
        const vk::DescriptorImageInfo from{
            .sampler = panel_sampler, .imageView = panel.view, .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo to{.imageView = into.view, .imageLayout = vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 2> writes{
            {{.dstBinding = 0,
              .descriptorCount = 1,
              .descriptorType = vk::DescriptorType::eCombinedImageSampler,
              .pImageInfo = &from},
             {.dstBinding = 1,
              .descriptorCount = 1,
              .descriptorType = vk::DescriptorType::eStorageImage,
              .pImageInfo = &to}}};
        commands.bindPipeline(vk::PipelineBindPoint::eCompute, panel_pipeline);
        commands.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, panel_layout, 0, writes);
        commands.pushConstants(panel_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
        commands.dispatch((into.picture.width + 7) / 8, (into.picture.height + 7) / 8, 2);
        Barrier(commands, into.picture.image, 0, 1, 2, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral);
    }

    /// The panel as the eyes see it now, into the chains; what `views` says is where.
    bool DrawPanel(const Views& views, FocusShown& sharp) {
        const std::optional<FocusShown> aim = AimSharpView();
        const u32 side = std::min(aim ? 2048u : 4096u, g_most_side);
        constexpr auto kUsage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc;
        if (!views.valid || !MakeDrawn(panel_wide, side, side, 2, 1, kUsage) ||
            (aim && !MakeDrawn(panel_sharp, side, side, 2, 1, kUsage))) {
            return false;
        }
        (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        DispatchPanel(panel_wide, views, {}, false);
        sharp = {};
        if (aim) {
            // Whatever the race's sharp picture is, as many pixels to a degree here as the headset asks for.
            sharp = *aim;
            const float scale = float(FocusSide()) / float(side) / std::min(aim->dense, 1.0f);
            sharp.zoom_x *= scale;
            sharp.zoom_y *= scale;
            sharp.side = side;
            DispatchPanel(panel_sharp, views, sharp, true);
        }
        if (!RunCommands()) {
            return false;
        }
        panel_wide.picture.swapped = panel_sharp.picture.swapped = panel.picture.swapped;
        if (!Fill(panel_chain, panel_wide.picture)) {
            return false;
        }
        if (aim && !Fill(panel_sharp_chain, panel_sharp.picture)) {
            sharp = {};
        }
#ifdef RYGT_VR_DEV
        if (Shoot(panel_wide.picture) && aim) {
            Shoot(panel_sharp.picture, true);
        }
#endif
        return true;
    }

#ifdef RYGT_VR_DEV
    /// DIAG-GT7-443, word "flash": looks at 64 rows of each new picture, in 128 fields, and tells of one that differs from both its
    /// neighbours over a good part of the view while these are alike: a mesh that flew apart for one picture. The three go to
    /// vrtest/flash.bin (number, share, then 3 x 2 x 64 x 128 bytes of brightness).
    void LookForFlash(const Picture& picture) {
        static constexpr u32 kRows = 64, kFields = 128;
        static VkBuffer buffer{};
        static VmaAllocation memory{};
        static VmaAllocationInfo mapped{};
        static std::array<std::vector<u8>, 3> last;
        static u32 pictures = 0, found = 0;
        if (!Dev("flash") || picture.layers != 2 || picture.width < kFields || picture.width > 2048) {
            for (auto& one : last) one.clear();
            return;
        }
        if (!buffer) {
            const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                          .size = u64{2048} * 4 * kRows * 2,
                                          .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            const VmaAllocationCreateInfo host{
                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                .usage = VMA_MEMORY_USAGE_AUTO};
            if (vmaCreateBuffer(g_vulkan->GetAllocator(), &info, &host, &buffer, &memory, &mapped) != VK_SUCCESS) return;
        }
        const u32 width = picture.width, height = picture.height;
        std::vector<vk::BufferImageCopy> rows;
        for (u32 eye = 0; eye < 2; ++eye) {
            for (u32 row = 0; row < kRows; ++row) {
                rows.push_back({.bufferOffset = u64{eye * kRows + row} * width * 4,
                                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, eye, 1},
                                .imageOffset = {0, s32((row * 2 + 1) * height / (kRows * 2)), 0},
                                .imageExtent = {width, 1, 1}});
            }
        }
        (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        commands.copyImageToBuffer(vk::Image{picture.image}, vk::ImageLayout::eGeneral, vk::Buffer{buffer}, rows);
        (void)commands.end();
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &commands};
        const vk::Device device = g_vulkan->GetDevice();
        if (queue.submit(submit, fence) != vk::Result::eSuccess ||
            device.waitForFences(fence, true, ~0ull) != vk::Result::eSuccess) return;
        (void)device.resetFences(fence);
        vmaInvalidateAllocation(g_vulkan->GetAllocator(), memory, 0, VK_WHOLE_SIZE);
        std::vector<u8> now(size_t{2} * kRows * kFields);
        const u8* const from = static_cast<const u8*>(mapped.pMappedData);
        for (size_t at = 0; at < now.size(); ++at) {
            const u32 row = u32(at / kFields), field = u32(at % kFields);
            u32 sum = 0, n = 0;
            for (u32 x = field * width / kFields; x < (field + 1) * width / kFields; ++x, ++n) {
                const u8* const pixel = from + (u64{row} * width + x) * 4;
                sum += pixel[0] + 2 * pixel[1] + pixel[2];
            }
            now[at] = u8(sum / (4 * n));
        }
        std::rotate(last.begin(), last.begin() + 1, last.end());
        last[2] = std::move(now);
        ++pictures;
        Events::g_on.store(true, std::memory_order_relaxed);
        if (pictures % 1500 == 0) Events::Print(stderr, "no flash, to compare", 150);
        Probe::Step();
        if (pictures % 1500 == 0) Probe::Print(stderr, "no flash, to compare", 5), Probe::PrintReads(stderr, 60);
        if (Dev("flashall")) { // DIAG-GT7-444: every picture, for flashtrace.py
            static std::FILE* const all = std::fopen("flashall.bin", "wb");
            if (all) {
                const u32 head[2]{pictures, u32(picture.sequence)};
                std::fwrite(head, sizeof(head), 1, all);
                std::fwrite(last[2].data(), last[2].size(), 1, all);
                std::fflush(all);
            }
        }
        if (last[0].empty() || last[1].empty()) return;
        u32 odd = 0;
        for (size_t at = 0; at < last[2].size(); ++at) {
            const int a = last[0][at], b = last[1][at], c = last[2][at];
            odd += std::abs(b - a) > 24 && std::abs(b - c) > 24 && std::abs(a - c) < 12;
        }
        if (odd * 50 > last[2].size()) { // 2 %
            Log("flash %u in picture %u: %.1f %% of the view for one picture%s", ++found, pictures, 100.0 * odd / double(last[2].size()),
                !Ab::g_on ? "" : Ab::g_side.load(std::memory_order_relaxed) ? " (NEW side)" : " (old side)"); // DIAG-GT7-775
            Events::Print(stderr, "before a flash", 150);
            Probe::Print(stderr, "before a flash", 5);
            Probe::PrintReads(stderr, 60);
            static std::FILE* const out = std::fopen("flash.bin", "wb");
            if (out) {
                const u32 head[2]{pictures, odd};
                std::fwrite(head, sizeof(head), 1, out);
                for (const auto& one : last) std::fwrite(one.data(), one.size(), 1, out);
                std::fflush(out);
            }
        }
    }
    /// Word `farmap`: each far shadow map once, 16 bits a texel, to <SHADGT_VR_TEST>.far<n>-<side>.
    void SaveFarMaps() {
        static bool saved = false;
        if (saved || !Dev("farmap")) {
            return;
        }
        saved = true;
        std::vector<std::pair<u64, u32>> maps;
        {
            std::scoped_lock lock{g_far_mutex};
            maps = g_far_maps;
        }
        for (u32 n = 0; n < maps.size(); ++n) {
            const auto [image, side] = maps[n];
            const u64 size = u64{side} * side * 2;
            const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                                          .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            const VmaAllocationCreateInfo host{
                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                .usage = VMA_MEMORY_USAGE_AUTO};
            VkBuffer buffer{};
            VmaAllocation memory{};
            VmaAllocationInfo mapped{};
            if (vmaCreateBuffer(g_vulkan->GetAllocator(), &info, &host, &buffer, &memory, &mapped) != VK_SUCCESS) return;
            (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
            commands.copyImageToBuffer(
                vk::Image{reinterpret_cast<VkImage>(image)}, vk::ImageLayout::eGeneral, vk::Buffer{buffer},
                vk::BufferImageCopy{.imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eDepth, .layerCount = 1},
                                    .imageExtent = {side, side, 1}});
            (void)commands.end();
            const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &commands};
            const vk::Device device = g_vulkan->GetDevice();
            if (queue.submit(submit, fence) == vk::Result::eSuccess &&
                device.waitForFences(fence, true, ~0ull) == vk::Result::eSuccess) {
                (void)device.resetFences(fence);
                vmaInvalidateAllocation(g_vulkan->GetAllocator(), memory, 0, VK_WHOLE_SIZE);
                const std::string path = std::string{std::getenv("SHADGT_VR_TEST")} + ".far" + std::to_string(n) + "-" + std::to_string(side);
                if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(mapped.pMappedData, size, 1, file);
                    std::fclose(file);
                }
            }
            vmaDestroyBuffer(g_vulkan->GetAllocator(), buffer, memory);
        }
    }
    /// Writes a picture as it goes to the headset: width, height, layers, then its bytes.
    bool Shoot(const Picture& picture, bool with_last = false) {
        static u32 number = 0;
        static std::chrono::steady_clock::time_point last{};
        const auto now = std::chrono::steady_clock::now();
#ifdef RYGT_VR_DEV
        // SHADGT_VR_SHOOT_AT=3,12.5: also at these seconds of the race's clock, so that two runs show the same place.
        static std::vector<double> at = [] {
            std::vector<double> all;
            if (const char* v = std::getenv("SHADGT_VR_SHOOT_AT")) {
                for (char* end{}; *v; v = *end ? end + 1 : end) all.push_back(std::strtod(v, &end));
            }
            return all;
        }();
        const double race_second = static_cast<double>(g_run_steps.load()) / std::max(RaceRefreshRate(), 60u);
        const bool due = !with_last && !at.empty() && race_second >= at.front();
        if (due) {
            Log("a picture at %.2f s of the race%s", race_second, !Ab::g_on ? "" : Ab::g_side.load(std::memory_order_relaxed) ? " (new side)" : " (old side)");
            at.erase(at.begin());
        }
#else
        constexpr bool due = false;
#endif
        if (!with_last && !due && (!Dev("shots") || now - last < std::chrono::milliseconds(Dev("burst") ? 0 : 1500))) {
            return false;
        }
        last = now;
        const u64 size = u64{picture.width} * picture.height * picture.layers * 4;
        const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                      .size = size,
                                      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        const VmaAllocationCreateInfo host{
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO};
        VkBuffer buffer{};
        VmaAllocation memory{};
        VmaAllocationInfo mapped{};
        if (vmaCreateBuffer(g_vulkan->GetAllocator(), &info, &host, &buffer, &memory, &mapped) !=
            VK_SUCCESS) {
            return false;
        }
        (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        commands.copyImageToBuffer(
            vk::Image{picture.image}, vk::ImageLayout::eGeneral, vk::Buffer{buffer},
            vk::BufferImageCopy{.imageSubresource = Layers(picture.layers),
                                .imageExtent = {picture.width, picture.height, 1}});
        (void)commands.end();
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &commands};
        const vk::Device device = g_vulkan->GetDevice();
        if (queue.submit(submit, fence) == vk::Result::eSuccess &&
            device.waitForFences(fence, true, ~0ull) == vk::Result::eSuccess) {
            (void)device.resetFences(fence);
            vmaInvalidateAllocation(g_vulkan->GetAllocator(), memory, 0, VK_WHOLE_SIZE);
            const std::string path =
                std::string{std::getenv("SHADGT_VR_TEST")} + "." + std::to_string(number++) + ".raw";
            if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
                const u32 head[4]{picture.width, picture.height, picture.layers, u32(picture.swapped) | u32(picture.code_bit + 1) << 8};
                std::fwrite(head, sizeof(head), 1, file);
                std::fwrite(mapped.pMappedData, size, 1, file);
                std::fclose(file);
            }
        }
        vmaDestroyBuffer(g_vulkan->GetAllocator(), buffer, memory);
        return true;
    }
#endif

    /// FEAT-GT7-306 (SHADGT_VR_SMOOTH=1, with SHADGT_VR_HALF_RATE=1; word `smooth`): in stereo the runtime
    /// gets a frame only when there is a new picture, not the old one again at each refresh. It then sees a
    /// program at half the rate, for which Varjo's motion smoothing makes the pictures in between.
    static bool Smooth() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_SMOOTH");
            return env && (env[0] == '1' || env[0] == '2');
        }();
        return on || Dev("smooth");
    }
    /// SHADGT_VR_SMOOTH=2 (PERF-GT7-316): waits for the picture between xrBeginFrame and xrEndFrame, as a program
    /// does that needs two refreshes for a frame, and not before xrWaitFrame, where it looks idle.
    static bool SmoothInside() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_SMOOTH");
            return env && env[0] == '2';
        }();
        return on;
    }

    bool NewPicture() const {
        std::scoped_lock lock{g_pictures_mutex};
        if (!g_timeline) {
            return false;
        }
        const auto [result, done] = g_vulkan->GetDevice().getSemaphoreCounterValue(g_timeline);
        return result == vk::Result::eSuccess && std::ranges::any_of(g_pictures, [&](const Picture& picture) {
            return picture.sequence > shown && picture.tick != 0 && picture.tick <= done;
        });
    }

    /// Not for long: the runtime has to hear from us in stalls too.
    void AwaitPicture() const {
        if (!show_eyes || !Smooth() || RacePictureLimit() == 0) {
            return;
        }
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(30);
        while (!NewPicture() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }

    /// PERF-GT7-357 (SHADGT_VR_IN_ORDER=0: off): in stereo at the full rate the pictures are shown in
    /// their order, with at most one left waiting. Always the newest lost 9 of the game's 87 a second: two
    /// finished within one refresh, one was dropped, and the next refresh had none.
    static bool InOrder() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_IN_ORDER");
            return !env || env[0] != '0';
        }();
        return on;
    }

    /// GFX-GT7-368 (EvenMotion): the race moves on in whole refreshes, one or two a picture. Shown
    /// as soon as they were ready, up to a third of the pictures came a refresh too early or too late for how
    /// far the cars had moved. Now each is shown at its own refresh: its steps and a fixed delay.

    /// A picture became ready `lag` refreshes after its steps.
    void NoteLag(s64 lag, const Picture& picture) {
        NoteGuesses(picture.views.steps);
        FollowLag(lag);
        // PERF-GT7-1170: a picture between two real ones needs the later one before that is due. The usual delay mostly leaves room for it. Where it
        // often does not, a refresh more is waited (BlendDelay), never two: at 4 of the last 90, until 10 s went by with one at most.
        const s64 gap = s64(picture.views.steps) - s64(std::exchange(steps_judged, picture.views.steps));
        if (race_moves && gap >= 1) ++step_gaps[std::min<s64>(gap, 4) - 1];
        if (g_every_second.load(std::memory_order_relaxed)) { // FEAT-GT7-1195: each step between needs the later picture a refresh before that is due
            if (extra == 0) extra = 1, ++delay_changes;
            if (race_moves && gap <= 4 && gap >= 1) missed[miss_count++ % missed.size()] = gap >= 2 && lag + gap - 2 > base && CanGoOn(picture);
            delay = base + extra;
            return;
        }
        if (!Fill::Blends() || !AtRaceRate() || lag_count == 1) {
            NoExtra();
            return;
        }
        if (race_moves && gap >= 1 && gap <= 4) missed[miss_count++ % missed.size()] = gap >= 2 && lag + 1 > base && CanGoOn(picture); // not there for the step before its own, and it could have been blended
        const auto often = std::ranges::count(missed, true);
        if (often > 1) miss_last = refresh;
        if (extra == 0 && often >= 4 && BlendDelay()) {
            extra = 1, ++delay_changes;
        } else if (extra != 0 && refresh - miss_last > 900) {
            extra = 0, ++delay_changes;
        }
        delay = base + extra;
    }
    /// The picture after the held one is finished, and it is of step `next`: what was guessed before that was a gap, the rest is what it came late for.
    void NoteGuesses(u64 next) {
        for (u32 on = 1; on < guesses.size() && next > guessed_from; ++on) (guessed_from + on < next ? guessed_gap : guessed_late) += guesses[on];
        guesses = {};
    }
    /// The race makes a step for each of the headset's refreshes: only then is anything blended.
    bool AtRaceRate() const { return std::abs(refresh_length * 1e-9 * RaceRefreshRate() - 1.0) < 0.005; }
    void NoExtra() {
        extra = 0, missed = {}, miss_count = 0;
        delay = base;
    }
    /// SHADGT_VR_BLEND_DELAY=1 (0 unless set, with SHADGT_VR_FILL=2): the refresh more. Without it such a step is guessed from the last picture.
    static bool BlendDelay() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_BLEND_DELAY");
            return env && env[0] == '1';
        }();
        return on;
    }
    /// The usual delay, without that refresh. It is the least that all but two of the
    /// last 90 keep.
    void FollowLag(s64 lag) {
        const u64 first = std::exchange(noted[lag_count % noted.size()], refresh); // PERF-GT7-969: 90 pictures ago
        lags[lag_count++ % lags.size()] = lag;
        const size_t n = std::min<size_t>(lag_count, lags.size());
        // The count started over, or the race stood still for a while: start over too.
        s64 recent = lag, quickest = lag;
        for (size_t i = 1; i <= std::min<size_t>(n, 8); ++i) {
            recent = std::max(recent, lags[(lag_count - i) % lags.size()]);
            quickest = std::min(quickest, lags[(lag_count - i) % lags.size()]);
        }
        // PERF-GT7-961: in a race that goes on, a hitch is no new start. One picture 4 refreshes late put the delay up at once, and 8 quick ones put
        // it down again: two jumps, on a busy computer up to 5 times in 10 s. What is late is made up, and the delay follows what most pictures need.
        // After a hitch the held picture cannot be moved on for a moment: that is no reason to go back to the old way.
        if (holding && holding->fill.ready) fill_ready_at = refresh;
        const bool calm = Fill::On() && fill_ready_at != 0 && refresh - fill_ready_at < lags.size() && DelayCalm() && DelayLate() != 0 && n == lags.size() && Ab::Side('L') && refresh - stood_at > lags.size() && std::abs(lag - base) < 30;
        const bool fills = calm || (Fill::On() && holding && holding->fill.ready && n == lags.size() && Ab::Side('L'));
        if (lag_count == 1 || (!calm && (lag > base + 3 || (n >= 8 && recent + 2 <= base)))) {
            delay_resets += lag_count > 1 && race_moves;
            lags[0] = lag;
            lag_count = 1;
            noted[0] = refresh;
            settled = false;
            lower_for = 0;
            base = recent;
            return;
        }
        std::array<s64, 90> sorted = lags;
        std::sort(sorted.begin(), sorted.begin() + n, std::greater<>());
        // PERF-GT7-950: it rises for more than `allowed` late ones and falls only when a quarter as many would be late with the lower one.
        // Between the two it stays: what comes late then is made up, and a change is a jump of a step. As before where nothing can be
        // made up, and until 90 have been counted: a new start would keep a delay that is too short for longer.
        // PERF-GT7-969: more than six only while the game makes fewer than the headset shows. At a full 90 each late one costs a real picture: the
        // next is due before it was shown. There one refresh more shows them all.
        if (n == lags.size()) full_rate = refresh - first <= (full_rate ? 96u : 92u);
        const size_t allowed = !fills ? 0 : full_rate ? std::min<size_t>(DelayLate(), 6) : DelayLate();
        const s64 rises_to = sorted[std::min<size_t>(n - 1, allowed != 0 ? allowed : 2)];
        // It rises to two refreshes above the usual lag at most (of the last 8, where all are quicker or slower than that): a made-up picture goes
        // two steps on. And it falls at once when the last 8 waited for 4 or more: they would be drawn over before they are due.
        const s64 most = calm ? std::max(quickest, std::min(sorted[n / 2], recent)) + 2 : std::numeric_limits<s64>::max();
        if (allowed > 6 && !std::exchange(settled, true) && rises_to < base) { // the first 90 were counted by the old rule, and it would stay so
            base = rises_to, lower_for = 0, ++delay_changes;
            return;
        }
        const size_t falls_at = allowed > 6 ? allowed * 2 / 3 : allowed / 4;
        const s64 wanted = rises_to > base || allowed == 0 ? std::max(std::min(most, rises_to), calm ? base : rises_to) : std::min(base, sorted[std::min<size_t>(n - 1, falls_at)]);
        if (calm && base > recent + 3) {
            base = recent + 2;
            lower_for = 0;
            ++delay_changes;
        } else if (wanted > base) {
            base = wanted;
            lower_for = 0;
            ++delay_changes;
        } else if (n == lags.size() && wanted < base) {
            // PERF-GT7-876: it rises at once and falls only after this many pictures that would all have kept the lower one.
            if (++lower_for > (Ab::Side('9') ? DelayKeep(calm) : 0)) {
                base = wanted;
                lower_for = 0;
                ++delay_changes;
            }
        } else {
            lower_for = 0;
        }
    }
    /// PERF-GT7-950 (SHADGT_VR_DELAY_LATE=<pictures of 90>, 6 unless set, with frame generation only; 0: two, and it falls as easily as it rises).
    static size_t DelayLate() {
        static const size_t late = [] {
            const char* const env = std::getenv("SHADGT_VR_DELAY_LATE");
            const size_t set = env && *env ? size_t(std::clamp(std::strtol(env, nullptr, 10), 0l, 60l)) : size_t(6);
            if (!Fill::WithNext() || set <= 6) return set;
            Log("PERF-GT7-1170: SHADGT_VR_DELAY_LATE=%zu counts as 6 with SHADGT_VR_FILL=2 and 3: a shorter delay leaves no later picture to blend with", set);
            return size_t(6);
        }();
        return late;
    }
    /// SHADGT_VR_DELAY_KEEP=<pictures>, 0: falls as soon as 90 in a row keep the lower one. Near the limit it went up and down about
    /// every other second, and each change is a jump of a step. Not set: 270 with DelayCalm, else 0.
    static u32 DelayKeep(bool calm) {
        static const s64 keep = [] {
            const char* const env = std::getenv("SHADGT_VR_DELAY_KEEP");
            return env && *env ? s64(std::min(std::strtoul(env, nullptr, 10), 9000ul)) : s64(-1);
        }();
        return keep >= 0 ? u32(keep) : calm ? 270u : 0u;
    }
    /// PERF-GT7-961 (SHADGT_VR_DELAY_CALM=0: not; with frame generation only).
    static bool DelayCalm() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_DELAY_CALM");
            return !env || env[0] != '0';
        }();
        return on && Ab::Side('C');
    }

    /// PERF-GT7-876 (SHADGT_VR_WAIT_LATE_MS=<0..3>): finished pictures were looked for once, right after xrWaitFrame. One due now that
    /// was a millisecond late waited for the next refresh. The headset's software leaves room: a copy takes 3 of 11 ms.
    static double WaitLateMs() {
        static const double most = [] {
            const char* const env = std::getenv("SHADGT_VR_WAIT_LATE_MS");
            return env && *env ? std::clamp(std::strtod(env, nullptr), 0.0, 3.0) : 0.0;
        }();
        return most;
    }
    void AwaitDue() {
        if (WaitLateMs() <= 0.0 || extra != 0 || !show_eyes || !InOrder() || !EvenMotion() || RacePictureLimit() != 0 || lag_count == 0 || !Ab::Side('6')) {
            return;
        }
        vk::Semaphore timeline;
        u64 tick = 0;
        {
            std::scoped_lock lock{g_pictures_mutex};
            if (!g_timeline) {
                return;
            }
            const auto [result, done] = g_vulkan->GetDevice().getSemaphoreCounterValue(g_timeline);
            if (result != vk::Result::eSuccess) {
                return;
            }
            for (const Picture& picture : g_pictures) {
                if (picture.sequence <= shown || picture.tick == 0 || picture.layers != 2 || picture.views.steps == 0 ||
                    s64(picture.views.steps) + delay > s64(refresh)) {
                    continue; // shown, not handed to the card yet, or not due
                }
                if (picture.tick <= done) {
                    return; // there is one to show
                }
                tick = tick == 0 ? picture.tick : std::min(tick, picture.tick);
            }
            timeline = g_timeline;
        }
        if (tick == 0) {
            return;
        }
        if (*std::ranges::max_element(copies_took) > 4.5) { // a wait and a slow copy could miss the refresh
            ++waits_left_out;
            return;
        }
        const auto from = std::chrono::steady_clock::now();
        const vk::SemaphoreWaitInfo info{.semaphoreCount = 1, .pSemaphores = &timeline, .pValues = &tick};
        const bool in_time = g_vulkan->GetDevice().waitSemaphores(&info, u64(WaitLateMs() * 1e6)) == vk::Result::eSuccess;
        ++waits, waits_won += in_time;
        waits_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        // TakePicture looks again and notes its lag as this refresh: the delay does not rise for it.
    }

    /// PERF-GT7-1179 (SHADGT_VR_IMAGES_FIRST=0: not): a refresh that needs the headset's images waits for them first and looks for a
    /// finished picture after that. The headset's software gives them some 3 ms after xrWaitFrame, and the look came before: what finished in
    /// between was a refresh late, and the delay was kept that much longer. So also where a picture is there already: its lag is noted by the same
    /// look, or the delay never learns that it could be shorter. By turns with RYGT_VR_AB=] the sides hand each other their delay: compare whole races.
    static bool ImagesFirst() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_IMAGES_FIRST");
            return !(env && env[0] == '0');
        }();
        return on && Ab::Side(']');
    }
    /// Only where a picture that is due is finished or with the card, or one is made up. Not used after all, they are kept for the next picture.
    /// True: waited, and no picture that is due was there before.
    bool FetchImages() {
        fetch_took = 0;
        if (!ImagesFirst() || !show_eyes || !InOrder() || !EvenMotion() || RacePictureLimit() != 0 || lag_count == 0 || !eye_chain.filled || !sharp_chain.filled ||
            (Free(eye_chain) && Free(sharp_chain)) || Dev("nofill")) {
            return false;
        }
        bool wanted_soon = false, there = false;
        {
            std::scoped_lock lock{g_pictures_mutex};
            if (!g_timeline) return false;
            const auto [result, done] = g_vulkan->GetDevice().getSemaphoreCounterValue(g_timeline);
            if (result != vk::Result::eSuccess) return false;
            for (const Picture& picture : g_pictures) {
                if (picture.sequence <= shown || picture.tick == 0) continue; // shown, or not handed to the card yet
                const bool even = picture.layers == 2 && picture.views.steps != 0, due = even && s64(picture.views.steps) + delay <= s64(refresh);
                if (picture.tick <= done && !even) return false; // a menu or a flat picture: they have their own images
                wanted_soon |= due, there |= due && picture.tick <= done;
            }
        }
        if (!wanted_soon && holding && holding->views.steps == eye_views.steps) { // or one is made up, which needs them too
            const u32 steps = StepsOn(*holding);
            wanted_soon = steps != 0 && steps != filled_steps && !(filled_between && steps < filled_steps);
        }
        if (!wanted_soon) return false;
        const auto from = std::chrono::steady_clock::now();
        if (HoldImage(eye_chain) && HoldImage(sharp_chain)) { // (failed: Fill tries again)
            for (Chain* const chain : {&eye_chain, &sharp_chain}) {
                if (!chain->straight.images.empty() && !chain->ThroughCopy() && !direct3d.WaitReady(chain->straight)) lost = true;
            }
        }
        fetch_took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        image_sum += fetch_took;
        ++fetches, fetch_sum += fetch_took;
        return !there;
    }

    /// Shows a picture the GPU finished and that was not shown yet: the next one (PERF-GT7-357) or the newest.
    void TakePicture() {
        if (Dev("nofill")) {
            return;
        }
        ++held;
        if (show_eyes && held < 2 && RacePictureLimit() != 0 && !Smooth()) {
            return; // each picture for two refreshes
        }
        Picture* newest = nullptr;
        {
            std::scoped_lock lock{g_pictures_mutex};
            if (!g_timeline) {
                return;
            }
            const auto [result, done] = g_vulkan->GetDevice().getSemaphoreCounterValue(g_timeline);
            if (result != vk::Result::eSuccess) {
                return;
            }
            const u64 finished = done;
            std::erase_if(g_retired, [&](const Retired& old) {
                if (old.tick > finished) {
                    return false;
                }
                if (old.view) {
                    g_vulkan->GetDevice().destroyImageView(vk::ImageView{old.view});
                }
                vmaDestroyImage(g_vulkan->GetAllocator(), old.image, old.memory);
                return true;
            });
            std::array<Picture*, std::tuple_size_v<decltype(g_pictures)>> ready{};
            size_t count = 0;
            for (Picture& picture : g_pictures) {
                if (picture.sequence > shown && picture.tick != 0 && picture.tick <= finished) {
                    ready[count++] = &picture;
                }
            }
            if (count == 0) {
                return;
            }
            std::ranges::sort(ready.begin(), ready.begin() + count, {}, &Picture::sequence);
            if (const u64 last = ready[count - 1]->sequence; last > made_to) {
                made_ever += last - made_to, made += last - made_to;
                made_to = last;
            }
            const bool in_order = show_eyes && InOrder() && RacePictureLimit() == 0 && ready[0]->layers == 2;
            newest = ready[in_order && count > 1 ? count - 2 : count - 1];
            if (in_order && EvenMotion() && ready[0]->views.steps != 0) {
                for (size_t i = 0; i < count; ++i) {
                    if (ready[i]->sequence > judged) {
                        judged = ready[i]->sequence;
                        NoteLag(s64(refresh) - s64(ready[i]->views.steps), *ready[i]);
#ifdef RYGT_VR_DEV
                        ready[i]->views.stage[6] = StageNow();
                        // RYGT_TEST_LAGS=<file>: refresh, steps, delay of each picture, to try other rules on.
                        static std::FILE* const lags_log = std::getenv("RYGT_TEST_LAGS") ? std::fopen(std::getenv("RYGT_TEST_LAGS"), "w") : nullptr;
                        if (lags_log && race_moves && Fill::WithNext()) std::fprintf(lags_log, "%llu %llu %lld %lld %u\n", static_cast<unsigned long long>(refresh), static_cast<unsigned long long>(ready[i]->views.steps), static_cast<long long>(delay), static_cast<long long>(base), extra);
                        else if (lags_log && race_moves) std::fprintf(lags_log, "%llu %llu %lld\n", static_cast<unsigned long long>(refresh), static_cast<unsigned long long>(ready[i]->views.steps), static_cast<long long>(delay));
#endif
                    }
                }
                newest = nullptr;
                for (size_t i = 0; i < count; ++i) {
                    if (s64(ready[i]->views.steps) + delay <= s64(refresh)) {
                        newest = ready[i];
                    }
                }
                waiting += newest != ready[count - 1];
                if (!newest) {
                    return; // its refresh is still to come
                }
            } else {
                waiting += in_order && count > 1;
            }
            // GFX-GT7-437: a race's first eye pictures have no sharp view yet. Shown, the headset went from the menu's
            // panel to a soft picture and then jumped to the sharp one.
            if (show_eyes) without_sharp = 0;
            else if (newest->layers == 2 && FocusSide() != 0 && newest->shown.side == 0 && !Dev("softstart") && ++without_sharp < 180) return;
            newest->reading = true; // the recorder leaves it alone
        }
        const bool eyes = newest->layers == 2;
        if (eyes) Load::g_eye.store(newest->width, std::memory_order_relaxed), Load::g_sharp.store(newest->shown.side, std::memory_order_relaxed);
        const bool drawn = !eyes && LoadPanel(*newest);
        panel_shown = drawn;
        const auto copying = std::chrono::steady_clock::now();
        Picture sharp_picture;
        sharp_picture.image = newest->sharp;
        sharp_picture.width = sharp_picture.height = newest->shown.side;
        sharp_picture.layers = 2;
        sharp_picture.swapped = newest->swapped;
        const std::array<Filling, 2> both{{{eyes ? &eye_chain : &flat_chain, newest}, {&sharp_chain, &sharp_picture}}};
        const size_t wanted_copies = drawn ? 0 : eyes && newest->shown.side != 0 ? 2 : 1;
        size_t copies = 0;
        // PERF-GT7-930: it was due earlier, and goes on by the steps it is late: only the made-up one is copied.
        const u32 guessed = wanted_copies == 2 && show_eyes ? StepsOn(*newest) : 0;
        const Middle middle = wanted_copies == 2 && show_eyes ? Choose(*newest) : Middle{}; // PERF-GT7-1170: or it was, and the next one is here too
        const u32 late = middle.next ? middle.steps : guessed;
        const bool follows = late == 0 && wanted_copies == 2 && show_eyes && HeadLate() && CanGoOn(*newest, true); // PERF-GT7-969
        if (late != 0 || follows) {
            copies = 2;
        } else if (wanted_copies == 2 && ((WaitLateMs() > 0.0 && Ab::Side('6')) || OneCopy())) { // PERF-GT7-876: the time it waits comes out of this, too
            copies = Fill(both);
        } else {
            while (copies < wanted_copies && Fill({&both[copies], 1}) == 1) ++copies;
        }
        if (drawn || copies != 0) {
            copies_took[copies_at++ % copies_took.size()] = fetch_took + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - copying).count();
            sharp_shown = {};
            if (copies == 2) {
                sharp_shown = newest->shown;
            }
            if (eyes && !show_eyes) {
                g_never_shown.store(0, std::memory_order_relaxed); // the first ones wait for the sharp view (GFX-GT7-437) and are drawn over on purpose
                blend_took = 0, guesses = {}; // the last race's
            }
            show_eyes = eyes;
            const XrFovf& seen = newest->views.fov[0];
            const float high = std::tan(seen.angleUp) - std::tan(seen.angleDown);
            g_monitor_aspect = eyes && high > 0.0f ? 2.0f * (std::tan(seen.angleRight) - std::tan(seen.angleLeft)) / high : 0.0f;
            ++taken, ++counted;
            ++holds[std::clamp(held, 1u, 4u) - 1];
            if (eyes && eye_views.steps != 0) {
                const s64 moved = s64(newest->views.steps - eye_views.steps) - s64(refresh - shown_at);
                ++moves[std::clamp<s64>(moved, -2, 2) + 2];
            }
            held = 0;
            shown_at = refresh;
#ifdef RYGT_VR_DEV
            if (eyes && race_moves && newest->views.stage[0] > 0 && newest->views.stage[5] > 0 && newest->views.stage[6] > 0) {
                const auto& s = newest->views.stage;
                const double all = StageNow() - s[0];
                if (all > 0 && all < 300) {
                    for (size_t i = 0; i < 6; ++i) stage_sum[i] += s[i + 1] - s[i];
                    stage_sum[6] += StageNow() - s[6], stage_sum[7] += all, ++stage_count;
                }
            }
            if (eyes) HudLog::PictureShown(newest->views.picture, refresh, newest->views.steps != 0 ? s64(refresh) - s64(newest->views.steps) - delay : 0);
#endif
            if (eyes) {
                eye_views = newest->views;
                if (eye_views.newest_time != 0) { // PERF-GT7-875: a slow mean, so that the constant part moves unseen
                    age_count = std::min(age_count + 1, 512u);
                    usual_age += (std::clamp(double(last_time - eye_views.newest_time) * 1e-6, 0.0, 60.0) - usual_age) / age_count;
                }
            }
        }
#ifdef RYGT_VR_DEV
        LookForFlash(*newest);
        SaveFarMaps();
        if (Shoot(*newest) && newest->shown.side != 0) {
            Picture sharp;
            sharp.image = newest->sharp;
            sharp.width = sharp.height = newest->shown.side;
            sharp.layers = 2;
            sharp.swapped = newest->swapped;
            sharp.code_bit = newest->code_bit;
            Shoot(sharp, true);
            const FocusShown& s = newest->shown;
            Log("sharp picture: around %.6f %.6f, enlarged %.4f %.4f", s.x, s.y, s.zoom_x, s.zoom_y);
        }
#endif
        shown = newest->sequence;
        const bool keep = eyes && Fill::On();
        {
            std::scoped_lock lock{g_pictures_mutex};
            if (holding) holding->reading = false;
            holding = keep ? newest : nullptr; // PERF-GT7-930: the recorder leaves it alone until the next one is shown
            newest->reading = keep || late != 0 || follows;
            g_shown_sequence = shown;
        }
        filled_steps = 0;
        if (late != 0 || follows) { // PERF-GT7-949: without the lock, which the recorder waited for all the while
            if (!ShowBetween(middle, true) && (!holding || (guessed == 0 && !follows) || !MakeUpPicture(guessed, guessed != 0))) {
                (void)Fill(both);
            }
            copies_took[(copies_at + copies_took.size() - 1) % copies_took.size()] = fetch_took + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - copying).count(); // it was made only now
            if (!holding) {
                std::scoped_lock lock{g_pictures_mutex};
                newest->reading = false;
            }
        }
        if (filled_steps == 0) shown_step = eyes ? newest->views.steps : 0, filled_between = false;
        if (!eyes && Fill::WithNext()) NoExtra();
    }

    /// PERF-GT7-1170: a step between the held picture and the next one, which is finished but not due.
    struct Middle {
        Picture* next = nullptr; ///< the recorder leaves it alone until ShowBetween is done; none: nothing to blend
        u32 steps = 0;           ///< from the earlier one
    };
    /// What this refresh is to show, if it lies between `last` and the picture after it. A step that was guessed already stays: made anew it
    /// would jump without the race going on.
    Middle Choose(const Picture& last) {
        if (!Fill::Blends() || !race_moves || !AtRaceRate() || last.layers != 2 || last.views.steps == 0 || last.shown.side == 0) return {};
        const s64 from = s64(last.views.steps), due = s64(refresh) - delay, ahead = s64(shown_step) - from;
        const s64 want = std::max(due, ahead <= 4 ? s64(shown_step) : due); // never back
        if (want <= from || want - from >= 4) return {};
        if (&last == holding && u32(want - from) == filled_steps && !(HeadLate() && filled_between)) return {};
        std::scoped_lock lock{g_pictures_mutex};
        const auto [result, done] = g_vulkan->GetDevice().getSemaphoreCounterValue(g_timeline);
        if (result != vk::Result::eSuccess) return {};
        Picture* next = nullptr;
        for (Picture& picture : g_pictures) {
            if (picture.sequence > last.sequence && picture.tick != 0 && picture.tick <= done && (!next || picture.sequence < next->sequence)) next = &picture;
        }
        if (!next || next->layers != 2 || !CanGoOn(*next) || next->views.middle != last.views.middle) return {};
        const s64 to = s64(next->views.steps);
        if (to <= want || to - from > 4 || want + 1 < s64(next->fill.from)) return {}; // (a step further back than its own motion goes: in a straight line)
        next->reading = true;
        return {next, u32(want - from)};
    }
    /// Where the eyes are for it, `part` of the way from the later picture to the earlier one; too far apart, they stay at the later one's.
    static void PlaceBetween(const Views& last, const Views& next, float part, Views& to) {
        const auto mix = [&](const XrVector3f& a, const XrVector3f& b) { return XrVector3f{b.x + (a.x - b.x) * part, b.y + (a.y - b.y) * part, b.z + (a.z - b.z) * part}; };
        for (u32 eye = 0; eye < 2; ++eye) {
            const XrVector3f &a = last.eye[eye].position, &b = next.eye[eye].position;
            if (!(std::hypot(a.x - b.x, a.y - b.y, a.z - b.z) < kFarApart)) return;
        }
        for (u32 eye = 0; eye < 2; ++eye) to.eye[eye].position = mix(last.eye[eye].position, next.eye[eye].position);
        to.head.position = mix(last.head.position, next.head.position);
        to.time = next.time + XrDuration(double(last.time - next.time) * part);
    }
    static constexpr float kFarApart = 0.2f; ///< metres between the eyes of two pictures: a jump of the head
    /// Shows what Choose found. False: nothing was made. Either way the later picture is let go of.
    bool ShowBetween(const Middle& middle, bool late) {
        if (!middle.next) return false;
        const bool shown_now = holding && MakeBetween(*holding, *middle.next, middle.steps, late);
        std::scoped_lock lock{g_pictures_mutex};
        middle.next->reading = false;
        return shown_now;
    }
    bool MakeBetween(const Picture& last, const Picture& next, u32 steps, bool late) {
        const auto from = std::chrono::steady_clock::now();
        const float gap = static_cast<float>(next.views.steps - last.views.steps), back = gap - static_cast<float>(steps);
        Views to = next.views; // it looks where the later one does
        Fill::Between later{.kept = &next.fill, .picture = {next.smooth_to, next.sharp_view}, .steps = -back, .no_strips = NoStrips()};
        bool with_last = last.fill.ready && last.smooth_to && last.sharp_view && blend_took < 7.0 && !Dev("fillalone");
        if (HeadLate()) later.shift = ShiftSince(next.views, 0, to);
        if (FillHead() && !later.shift.follow) {
            to = next.views;
            PlaceBetween(last.views, next.views, back / gap, to);
            later.shift = ShiftTo(next.views, to);
        }
        const Fill::Between earlier{.kept = &last.fill, .picture = {last.smooth_to, last.sharp_view}, .steps = static_cast<float>(steps), .shift = ShiftTo(last.views, to), .turn = TurnsTo(last.views, to)};
        for (const auto& way : earlier.shift.eyes) with_last &= std::hypot(way[0], way[1], way[2]) < kFarApart;
        std::array<Picture, 2> made;
        for (u32 i = 0; i < 2; ++i) {
            made[i].width = made[i].height = next.fill.views[i].side;
            made[i].layers = 2;
            made[i].swapped = next.swapped;
        }
        const std::array<Filling, 2> both{{{&eye_chain, &made[0]}, {&sharp_chain, &made[1]}}};
        const size_t copies = Fill(both, [&](vk::CommandBuffer list) {
            std::array<VkImage, 2> images{};
            blend_card.Begin(list);
            const bool done = Fill::Blend(g_vulkan->GetAllocator(), g_vulkan->GetDevice(), list, later, with_last ? &earlier : nullptr, Dev("fillpaint"), images, 0, &with_last);
            blend_card.End(list);
            made[0].image = images[0], made[1].image = images[1];
            return done;
        });
        if (copies != 2) return false;
        filled_steps = steps, shown_step = last.views.steps + steps, filled_between = true;
        // (Its steps stay the held picture's: Frame and the counts go by them.)
        eye_views.eye = to.eye, eye_views.fov = to.fov, eye_views.head = to.head, eye_views.time = to.time;
        sharp_shown = next.shown;
        const double took = fetch_took + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        blend_took = with_last ? std::min(took, 9.0) : blend_took * 0.9; // without the earlier picture for three blends at most, then it is tried again
        ++fills, ++between, between_alone += !with_last, blend_sum += took, blend_most = std::max(blend_most, took), fill_late += late;
        blend_card.Read(g_vulkan->GetDevice());
#ifdef RYGT_VR_DEV
        if (Dev("fillshot")) Shoot(made[0]), Shoot(made[1], true);
#endif
        return true;
    }

    /// PERF-GT7-930: how many steps of the race this picture has to go on for this refresh: as many as the refreshes that have passed since the
    /// one it was due at, two at most, and only steps the race has made (it stands still in its pause menu). Never back behind what was shown
    /// last: after a hitch the delay grows, and what was made up is a step or two ahead of the next picture.
    static bool CanGoOn(const Picture& picture, bool by_head_alone = false) { // (then how far off things are is enough)
        return (by_head_alone ? picture.fill.lies : picture.fill.ready) && Fill::On() && InOrder() && EvenMotion() && RacePictureLimit() == 0 && picture.views.steps != 0 && picture.shown.side != 0 && picture.smooth_to && picture.sharp_view &&
               !Dev("nofill");
    }
    u32 StepsOn(const Picture& picture) const {
        const s64 from = s64(picture.views.steps);
        if (!CanGoOn(picture)) return 0;
        const s64 ahead = s64(shown_step) - from, race = s64(g_steps_taken.load(std::memory_order_relaxed)) - from;
        return u32(std::clamp<s64>(std::min(std::max(s64(refresh) - delay - from, ahead <= 2 ? ahead : 0), race), 0, 2));
    }
    /// PERF-GT7-949 (SHADGT_VR_ONE_COPY=0: not; on with frame generation): both views to the headset with one submission, and the fps display waits while time is short.
    static bool OneCopy() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_ONE_COPY");
            return env && *env ? env[0] == '1' : Fill::Wanted();
        }();
        return on && Ab::Side('O');
    }
    /// How far the eyes have gone since the held picture was drawn: up to where a new picture, `steps` refreshes later, would have them.
    /// PERF-GT7-955: from what the runtime said in the refresh that picture's place is from, to what it said `steps` refreshes later. Both are
    /// equally old, as those of two real pictures are; asked for now, one of them would be fresher, and the car's inside would leap ahead and
    /// back. (Before, both were asked for at once, each for its own time: Varjo's runtime tells the same place then, and nothing moved.)
    static constexpr float kMostWay = 0.02f; ///< metres: a pillar 0.7 m away uncovers about as much as vr_fill_show.comp looks around
    Fill::Shift ShiftSince(const Views& drawn, u32 steps, Views& to) {
        Fill::Shift shift;
        if (!FillHead() || drawn.asked == 0 || drawn.middle != middles) return shift;
        if (time_heeded) {
            asked_then = asked_now = drawn;
            if (!HeadAt(drawn.time, asked_then) || !HeadAt(HeadLate() ? last_time : last_time - XrDuration(HeadAge() * 1e6), asked_now)) return shift;
            KeepCalm(asked_then, asked_then.time), KeepCalm(asked_now, asked_now.time);
        }
        const Views* const from = time_heeded ? &asked_then : AskedAt(drawn.asked);
        const Views* const until = time_heeded ? &asked_now : AskedAt(HeadLate() ? refresh : drawn.asked + steps); // PERF-GT7-969: the newest there is
        if (!from || !until || from->middle != until->middle || from->middle != drawn.middle) return shift;
        const Views &then = *from, &now = *until;
        std::array<XrVector3f, 2> ways;
        float longest = 0.0f;
        for (u32 eye = 0; eye < 2; ++eye) {
            const XrVector3f &a = then.eye[eye].position, &b = now.eye[eye].position;
            ways[eye] = {b.x - a.x, b.y - a.y, b.z - a.z};
            const float way = std::hypot(ways[eye].x, ways[eye].y, ways[eye].z);
            if (!(way < 0.2f)) return shift;
            longest = std::max(longest, way);
        }
        if (!HeadLate() && longest >= 0.03f) return shift; // a hitch: neither eye, or they would not match
        if (longest > kMostWay) { // PERF-GT7-969: as far as what is hidden can be filled in; let go of altogether, the car's inside would jump
            for (XrVector3f& way : ways) way = {way.x * kMostWay / longest, way.y * kMostWay / longest, way.z * kMostWay / longest};
        }
        for (u32 eye = 0; eye < 2; ++eye) {
            const XrVector3f& gone = ways[eye];
            shift.eyes[eye] = SeenFromEye(drawn.eye[eye], gone);
            XrVector3f& at = to.eye[eye].position;
            at = {drawn.eye[eye].position.x + gone.x, drawn.eye[eye].position.y + gone.y, drawn.eye[eye].position.z + gone.z};
        }
        const XrVector3f &a = then.head.position, &b = now.head.position, &h = drawn.head.position;
        const float part = longest > kMostWay ? kMostWay / longest : 1.0f;
        to.head.position = {h.x + (b.x - a.x) * part, h.y + (b.y - a.y) * part, h.z + (b.z - a.z) * part};
        to.time = drawn.time + (now.time - then.time);
        shift.follow = true;
        return shift;
    }
    /// What the runtime said in that refresh, or in the last one before it that asked; none: too long ago.
    const Views* AskedAt(u64 when) const {
        const auto& ring = g_heads_asked.places; // only this thread writes it
        for (when = std::min(when, asked_last); when != 0 && refresh - when < ring.size(); --when) {
            const Views& one = ring[when % ring.size()];
            if (one.valid && one.asked == when) return &one;
            if (refresh - when > 8) break;
        }
        return nullptr;
    }
    /// The held picture, `steps` on, to both views. False: nothing was made.
    bool MakeUpPicture(u32 steps, bool late) {
        const auto from = std::chrono::steady_clock::now();
        Views to = holding->views;
        const Fill::Shift shift = ShiftSince(holding->views, steps, to);
        std::array<Picture, 2> made;
        for (u32 i = 0; i < 2; ++i) {
            made[i].width = made[i].height = holding->fill.views[i].side;
            made[i].layers = 2;
            made[i].swapped = holding->swapped;
        }
        const auto still = [](const std::array<float, 3>& way) { return std::hypot(way[0], way[1], way[2]) < 0.00005f; };
        if (steps == 0 && (!shift.follow || (still(shift.eyes[0]) && still(shift.eyes[1])))) return false; // the picture itself does
        const std::array<Filling, 2> both{{{&eye_chain, &made[0]}, {&sharp_chain, &made[1]}}};
        const size_t copies = Fill(both, [&](vk::CommandBuffer list) {
            std::array<VkImage, 2> images{};
            CardTime& card = steps == 0 ? moved_card : fill_card;
            card.Begin(list);
            const bool done = Fill::MakeUp(g_vulkan->GetAllocator(), g_vulkan->GetDevice(), list, holding->fill, {holding->smooth_to, holding->sharp_view}, steps, shift, Dev("fillpaint"), images);
            card.End(list);
            made[0].image = images[0], made[1].image = images[1];
            return done;
        });
        if (copies != 2) {
            return false;
        }
        filled_steps = steps, shown_step = holding->views.steps + steps;
        eye_views.eye = to.eye, eye_views.head = to.head, eye_views.time = to.time;
        if (std::exchange(filled_between, false)) eye_views.fov = to.fov, sharp_shown = holding->shown; // PERF-GT7-1170: they were the later picture's
        const double took = fetch_took + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        if (steps == 0) { // PERF-GT7-969: a real picture still
            ++moved_on, moved_sum += took, moved_most = std::max(moved_most, took);
            moved_card.Read(g_vulkan->GetDevice());
#ifdef RYGT_VR_DEV
            if (Dev("fillshot") && Dev("lateshot")) Shoot(made[0]), Shoot(made[1], true);
#endif
            return true;
        }
        ++fills, fill_sum += took, fill_most = std::max(fill_most, took), fill_two += steps == 2, fill_late += late;
        if (steps_judged > holding->views.steps) { // the one after it is finished: method 1, or it could not be blended
            ++guessed_there;
        } else { // NoteGuesses tells when that one comes
            if (std::exchange(guessed_from, holding->views.steps) != holding->views.steps) guesses = {};
            ++guesses[std::min<size_t>(steps, guesses.size() - 1)];
        }
        fill_card.Read(g_vulkan->GetDevice());
#ifdef RYGT_VR_DEV
        if (Dev("fillshot")) { // both pictures beside the test's file: what was made up
            Shoot(made[0]), Shoot(made[1], true);
        }
#endif
        return true;
    }

    /// PERF-GT7-930: the card's time for the made-up pictures.
    struct CardTime {
        vk::QueryPool pool;
        double sum = 0, most = 0;
        void Begin(vk::CommandBuffer list) {
            if (!pool) {
                const auto [result, made] = g_vulkan->GetDevice().createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = 2});
                if (result != vk::Result::eSuccess) return;
                pool = made;
            }
            list.resetQueryPool(pool, 0, 2);
            list.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, 0);
        }
        void End(vk::CommandBuffer list) {
            if (pool) list.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, 1);
        }
        void Read(vk::Device device) {
            std::array<u64, 2> at{};
            if (!pool || device.getQueryPoolResults(pool, 0, 2, sizeof(at), at.data(), sizeof(u64), vk::QueryResultFlagBits::e64) != vk::Result::eSuccess) return;
            const double ms = double(at[1] - at[0]) * 1e-6 * g_vulkan->GetPhysicalDevice().getProperties().limits.timestampPeriod;
            sum += ms, most = std::max(most, ms);
        }
    };

    /// FEAT-GT7-1195 (SHADGT_VR_FILL=3): half the headset's rate, while a picture can be made between each two. Through the race's pause menu it stays as it was.
    void KeepHalf() {
        if (Fill::Method() != 3) return;
        const bool can = g_half_rate_possible && show_eyes && Fill::Blends() && InOrder() && EvenMotion() && RacePictureLimit() == 0 && AtRaceRate() && !Dev("nofill");
        const bool was = g_every_second.load(std::memory_order_relaxed), now = can && (race_moves ? fill_ready_at != 0 && refresh - fill_ready_at < 90 : was);
        if (now == was) return;
        g_every_second.store(now, std::memory_order_relaxed);
        Log("FEAT-GT7-1195: a picture for every %s", now ? "second refresh" : "refresh");
        if (!now) NoExtra();
    }
    /// DIAG-GT7-877, and SHADGT_VR_LOCK_CLOCK: the race's clock is only steered while it makes a tick for each of the headset's refreshes.
    /// `delay_was`: without the refresh more of PERF-GT7-1170, which the clock would take back.
    void KeepPace(s64 delay_was) {
        g_finish_watch.Take(just_finished);
        if (!show_eyes) {
            pace.Clear();
            return;
        }
        pace.Take(just_finished);
        pace.Judge(refresh, delay_was);
        if (!Pace::LockWanted()) return;
        const double ticks = refresh_length * 1e-9 * RaceRefreshRate(); // in one refresh of the headset
        if (EvenMotion() && InOrder() && RacePictureLimit() == 0 && lag_count != 0 && std::abs(ticks - 1.0) < 0.005 && Ab::Side('0')) {
            // How long before the look, from a model of this: 2 ms with the delay as it was, 7 with one that is held longer.
            pace.Steer(base, DelayKeep(false) != 0 && Ab::Side('9') ? 7.0 : 2.0);
        } else {
            pace.Hold();
        }
    }

    void Frame() {
        XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState state{XR_TYPE_FRAME_STATE};
        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
        if (!SmoothInside()) {
            AwaitPicture();
        }
        const auto waits_from = std::chrono::steady_clock::now();
        if (!Ok(xrWaitFrame(session, &wait, &state), "xrWaitFrame") ||
            !Ok(xrBeginFrame(session, &begin), "xrBeginFrame")) {
            lost = true;
            return;
        }
        // DIAG-GT7-815: how long the headset's software holds this thread, and whether it shows the pictures at all.
        const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waits_from).count();
        wait_sum += waited, wait_most = std::max(wait_most, waited), not_shown += !state.shouldRender;
        if (KeyPressed(VK_HOME, home_down) || g_recentre_asked.exchange(false, std::memory_order_relaxed)) {
            recentre = true;
        }
        if (recentre) {
            Recentre(state.predictedDisplayTime);
        }
        Report();
        // Refreshes so far, the missed ones too.
        const double period = state.predictedDisplayPeriod > 0 ? double(state.predictedDisplayPeriod) : 1e9 / 90;
        // FIX-GT7-814: a frame counts as one refresh, and one more as soon as the late parts of the frames before it make up a
        // whole one. Rounded each by itself, frames 1.44 refreshes long (a headset in use, the card full) counted as one
        // each: 695 in 10 s for 900. The race's steps ran ahead of the count, and finished pictures waited for refreshes
        // long gone. The length is the shortest told: a late runtime tells a longer one.
        refresh_length = refresh_length == 0 ? period : std::min(refresh_length, period);
        period_least = period_least == 0 ? period : std::min(period_least, period);
        period_most = std::max(period_most, period);
        u64 whole = 1;
        if (last_time != 0) {
            const double late = double(state.predictedDisplayTime - last_time) / refresh_length - 1.0;
            refresh_part += late;
            if (late > 0.6 && late < 1.0 && refresh_part < 1.0) { // told as 1.8 refreshes: one was missed now, not when the rest has come together
                ++whole, refresh_part -= 1.0;
            } else if (refresh_part >= 1.0) {
                whole += u64(refresh_part);
                refresh_part -= std::floor(refresh_part);
            } else if (refresh_part <= -1.0) {
                whole = 0;
                refresh_part = std::max(refresh_part + 1.0, -1.0);
            }
        }
        refresh += whole;
        last_time = state.predictedDisplayTime;
        if (display_begun == 0) display_begun = last_time;
        // What the game draws with this shows about two of its frames later.
        Locate(state.predictedDisplayTime + (show_eyes ? kAhead : 0), state.predictedDisplayTime);
        NoteWorn(state.predictedDisplayTime);
        if (SmoothInside()) {
            AwaitPicture();
        }
#ifdef RYGT_VR_DEV
        SideCount* const side = SideNow();
        const std::array<u32, 5> moves_were = moves;
        const u32 delays_were = delay_changes + delay_resets, taken_were = taken, waits_were = waits, won_were = waits_won;
#endif
        const u64 step_was = shown_step;
        const u32 fills_were = fills;
        // In its pause menu the race stands still, and its pictures count a few steps on and back again.
        if (const u64 steps = g_steps_taken.load(std::memory_order_relaxed); steps != race_steps) {
            if (const u64 stood = refresh - race_step_at; show_eyes && race_steps != 0 && stood >= 6 && stood < 30) missed_ever += stood - 5; // FEAT-GT7-1198: a hitch, no pause; the first ones were counted while race_moves held
            race_steps = steps, race_step_at = refresh;
        }
        race_moves = refresh - race_step_at < 5;
        if (refresh - race_step_at >= 30) {
            stood_at = refresh;
            if (extra != 0 && !g_every_second.load(std::memory_order_relaxed)) NoExtra();
        }
        KeepHalf();
        const s64 delay_was = base;
        if (Pace::On() && show_eyes) {
            if (display_from == 0) display_from = last_time;
            pace.Look(refresh, whole, Pace::Now(), double(last_time - display_from) * 1e-6, refresh_length * 1e-6);
        }
        AwaitDue();
        const auto taking = std::chrono::steady_clock::now();
        const u32 taken_before = taken;
        const bool fetched = FetchImages();
        TakePicture();
        fetches_won += fetched && taken != taken_before;
        if (taken == taken_before && holding && show_eyes && holding->views.steps == eye_views.steps) { // PERF-GT7-930: no new one for this refresh
            const u32 steps = StepsOn(*holding);
            const bool back = filled_between && steps < filled_steps; // PERF-GT7-1170: a blended one may be three steps on, a guessed one two at most
            if (!ShowBetween(Choose(*holding), false) && !back && ((steps != 0 && steps != filled_steps) || (HeadLate() && CanGoOn(*holding, steps == 0)))) MakeUpPicture(steps, false);
        }
        const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - taking).count();
        if (Pace::On()) KeepPace(delay_was);
        ++take_count, take_sum += took, take_most = std::max(take_most, took), take_long += took > 6.0;
        const Kind kind = fills == fills_were ? taken != taken_before ? kReal : kAgain : taken != taken_before ? kLate : kMadeUp;
        if (show_eyes && taken != taken_before) Load::g_pictures.fetch_add(1, std::memory_order_relaxed);
        repeated += kind == kAgain && show_eyes && race_moves;
        if (show_eyes && race_moves && whole != 0 && whole < 90) { // FEAT-GT7-1198 (at half the rate the one between two is meant to be made up)
            const u64 lost_ones = whole > 1 ? whole - 1 : 0;
            skipped_ever += lost_ones, missed_ever += lost_ones + (kind != kReal && !(kind == kMadeUp && g_every_second.load(std::memory_order_relaxed)));
        }
        real_shown += kind == kReal, made_shown += kind == kLate || kind == kMadeUp;
        if (Fill::On()) g_shown_real.fetch_add(kind == kReal, std::memory_order_relaxed), g_shown_made.fetch_add(kind == kLate || kind == kMadeUp, std::memory_order_relaxed);
        uneven += show_eyes && race_moves && step_was != 0 && shown_step - step_was != whole;
        if (show_eyes && eye_views.time != 0) {
            const double late = double(state.predictedDisplayTime - eye_views.time) * 1e-6;
            late_sum += late, late_squares += late * late, ++late_count;
#ifdef RYGT_VR_DEV
            if (side) side->age += late, side->age_squares += late * late, ++side->ages;
#endif
        }
#ifdef RYGT_VR_DEV
        if (side) {
            side->passed += whole, ++side->used, side->pictures += taken - taken_were, side->filled += fills - fills_were, side->uneven += step_was != 0 && shown_step - step_was != whole, side->repeats += taken == taken_were && fills == fills_were, side->delays += delay_changes + delay_resets - delays_were;
            side->slow += took > 6.0, side->waits += waits - waits_were, side->waits_won += waits_won - won_were;
            for (size_t i = 0; i < moves.size(); ++i) side->wrong += i != 2 ? moves[i] - moves_were[i] : 0;
        }
#endif

        if (!(OneCopy() && took > 5.0 && ++card_skipped < 45)) { // (on a slow PC every refresh is short of time: twice a second then)
            card_skipped = 0;
            const auto card_from = std::chrono::steady_clock::now();
            UpdateCard();
            card_sum += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - card_from).count();
        }
#ifdef RYGT_VR_DEV
        g_places.Set(Ab::Side('p'));
#endif
        g_places.Builders(InStereo() && Ab::Side('A')); // PERF-GT7-1184
        core_trial.Step(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(), counted,
                        show_eyes && !EverySecond());
        Views seen = eye_views;
        FocusShown sharp_part = sharp_shown;
        bool panel_drawn = false;
        if (state.shouldRender && !show_eyes && panel_shown) {
            {
                std::scoped_lock lock{g_views_mutex};
                seen = g_views;
            }
            panel_drawn = DrawPanel(seen, sharp_part);
        }
        const Chain& wide_chain = panel_drawn ? panel_chain : eye_chain;
        const Chain& middle_chain = panel_drawn ? panel_sharp_chain : sharp_chain;
        std::array<XrCompositionLayerProjectionView, 4> eyes{}; // the last two: the sharp part, if it goes along
        XrCompositionLayerProjection stereo{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        std::array<XrCompositionLayerProjectionView, 2> sharp_eyes{};
        XrCompositionLayerProjection sharp{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        XrCompositionLayerQuad flat{XR_TYPE_COMPOSITION_LAYER_QUAD}, card{XR_TYPE_COMPOSITION_LAYER_QUAD};
        std::array<const XrCompositionLayerBaseHeader*, 3> layers{};
        u32 layer_count = 0;
        if (state.shouldRender && (show_eyes || panel_drawn) && wide_chain.filled && seen.valid) {
            for (u32 eye = 0; eye < 2; ++eye) {
                eyes[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
                eyes[eye].pose = seen.eye[eye];
                eyes[eye].fov = seen.fov[eye];
                eyes[eye].subImage.swapchain = wide_chain.handle;
                eyes[eye].subImage.imageRect.extent = {s32(wide_chain.width), s32(wide_chain.height)};
                eyes[eye].subImage.imageArrayIndex = eye;
            }
            stereo.space = space;
            stereo.viewCount = 2;
            stereo.views = eyes.data();
            layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&stereo);
            if (g_four_views) {
                // There have to be four. Without a sharp picture the wide one does for both.
                eyes[2] = eyes[0];
                eyes[3] = eyes[1];
                stereo.viewCount = 4;
            }
            if (sharp_part.side != 0 && !Dev("nosharp")) {
                // The middle part of the same view again, over it.
                for (u32 eye = 0; eye < 2; ++eye) {
                    sharp_eyes[eye] = eyes[eye];
                    const XrFovf& fov = eyes[eye].fov;
                    const auto part = [](float from, float to, float at) {
                        return std::atan(std::tan(from) + (std::tan(to) - std::tan(from)) * at);
                    };
                    const float x = 0.5f / sharp_part.zoom_x, y = 0.5f / sharp_part.zoom_y;
                    sharp_eyes[eye].fov = {part(fov.angleLeft, fov.angleRight, sharp_part.x - x),
                                           part(fov.angleLeft, fov.angleRight, sharp_part.x + x),
                                           part(fov.angleUp, fov.angleDown, sharp_part.y - y),
                                           part(fov.angleUp, fov.angleDown, sharp_part.y + y)};
                    sharp_eyes[eye].subImage.swapchain = middle_chain.handle;
                    sharp_eyes[eye].subImage.imageRect.extent = {s32(middle_chain.width), s32(middle_chain.height)};
                }
                if (g_four_views) {
                    eyes[2] = sharp_eyes[0];
                    eyes[3] = sharp_eyes[1];
                }
                sharp.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                   XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
                sharp.space = space;
                sharp.viewCount = 2;
                sharp.views = sharp_eyes.data();
                if (!g_four_views) {
                    layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&sharp);
                }
            }
        } else if (state.shouldRender && !show_eyes && !panel_shown && flat_chain.filled) {
            flat.space = space;
            flat.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            flat.subImage.swapchain = flat_chain.handle;
            flat.subImage.imageRect.extent = {s32(flat_chain.width), s32(flat_chain.height)};
            flat.pose = {{0, 0, 0, 1}, {0, 0, -kPanelAway}};
            flat.size = {2.0f * kPanelHalf, 2.0f * kPanelHalf * float(flat_chain.height) / float(flat_chain.width)};
            layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&flat);
        }
        if (layer_count != 0 && card_visible && card_chain.filled && !card_failed && !Dev("nocounter")) {
            card.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                              XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
            card.space = head;
            card.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            card.subImage.swapchain = card_chain.handle;
            card.subImage.imageRect.extent = {s32(card_chain.width), s32(card_chain.height)};
            card.size = {kCardPixel * float(card_chain.width), kCardPixel * float(card_chain.height)};
            card.pose = {{0, 0, 0, 1}, {kCardLeft + 0.5f * card.size.width, kCardTop - 0.5f * card.size.height, -1.0f}};
            layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&card);
        }
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = state.predictedDisplayTime;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        end.layerCount = layer_count;
        end.layers = layer_count != 0 ? layers.data() : nullptr;
#ifdef RYGT_VR_DEV
        TestLate();
#endif
        if (show_eyes && layer_count != 0) NoteSlack(kind, state.predictedDisplayTime);
        const auto ends_from = std::chrono::steady_clock::now();
        if (!Ok(xrEndFrame(session, &end), "xrEndFrame") && ++failed_frames > 100) {
            lost = true;
        }
        const double ended = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ends_from).count();
        if (in_direct3d) { // PERF-GT7-1197: the next images now, so that the card is done with them when they are written
            for (Chain* const chain : {&eye_chain, &sharp_chain, &card_chain, &panel_chain, &panel_sharp_chain, &flat_chain}) {
                if (!lost && chain->filled && !chain->straight.images.empty() && !chain->ThroughCopy() && HoldEarly(*chain)) direct3d.Mark(chain->straight);
            }
        }
        end_sum += ended, end_most = std::max(end_most, ended);
        if (show_eyes) TryRuntimeAgain();
        if (!show_eyes && !head_lines.empty()) WriteHeads(std::getenv("SHADGT_VR_HEAD_RECORD")); // the race is over
        if (show_eyes && layer_count != 0 && seen.valid) NotePlace(seen, kind, state.predictedDisplayTime), RecordHead(seen, kind, state.predictedDisplayTime);
    }
#ifdef RYGT_VR_DEV
    /// RYGT_TEST_END_LATE=<ms>,<ms>..: ten seconds each, a picture is handed over so much later: when does the headset miss it?
    void TestLate() const {
        static const std::vector<double> times = [] {
            std::vector<double> all;
            for (const char* at = std::getenv("RYGT_TEST_END_LATE"); at && *at;) {
                char* end = nullptr;
                all.push_back(std::clamp(std::strtod(at, &end), 0.0, 12.0));
                if (end == at) break;
                at = *end == ',' ? end + 1 : end;
            }
            return all;
        }();
        if (times.empty() || !show_eyes) return;
        const size_t now = refresh / 900 % times.size();
        static size_t told = ~size_t{0};
        if (now != told) told = now, Log("TEST-GT7-949: from here on %.1f ms late", times[now]);
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(s64(times[now] * 1000));
        while (std::chrono::steady_clock::now() < until) {
        }
    }
#endif

    /// Stereo in a race and its pause menu, the normal picture elsewhere. The race module also runs behind
    /// the menu before a race, after the finish and in replays: in VR mode the game draws those as a
    /// small flat picture over the old one, with its menus on top.
    void DriveGame() {
        const auto now = std::chrono::steady_clock::now();
        if (const u64 frames = RytyGt7RaceFrames(); frames != race_frames) {
            race_frames = frames;
            race_seen = now;
        }
        bool want = g_running.load(std::memory_order_relaxed) && RytyGt7RaceOnTrack() &&
                          now - race_seen < std::chrono::milliseconds(250);
        if (Dev("off")) {
            want = false;
        } else if (!want && Dev("keep")) {
            return;
        }
        if (want != wanted) {
            wanted = want;
            since = now;
        }
        // A display request of the game's own (a Retry can bring one) turns VR off and leaves the
        // no-headset flag on: then stereo is asked for again.
        const bool on = g_game[kNoHeadset] != 0 && (g_game[kVrOn] != 0 || !want);
        UseOneCpuHalf(on && want);
        // On during the countdown, off at once.
        if ((want && now - since < std::chrono::milliseconds(300)) || now < next_request ||
            on == want) {
            return;
        }
        if (RequestStereo(want) && want) {
            recentre = true;
        }
        next_request = now + std::chrono::milliseconds(want ? 3000 : 100);
    }

    static constexpr XrDuration kAhead = 20'000'000; // ns

    u32 family, index;
    u32 copy_family, copy_index; ///< PERF-GT7-369: the finished pictures' way to the headset
    XrSession session = XR_NULL_HANDLE;
    XrSpace room = XR_NULL_HANDLE, space = XR_NULL_HANDLE, head = XR_NULL_HANDLE;
    XrActionSet actions = XR_NULL_HANDLE;
    XrSpace gaze = XR_NULL_HANDLE;
    bool told_gaze = false;
    vk::Queue queue, copy_queue;
    vk::CommandPool pool, copy_pool;
    vk::CommandBuffer commands, copy_commands;
    vk::Fence fence;
    Direct3D direct3d;        ///< FEAT-GT7-1196
    bool in_direct3d = false; ///< the session is Direct3D's
    Chain eye_chain, flat_chain, sharp_chain, panel_chain, panel_sharp_chain, card_chain;
    Drawn panel, panel_wide, panel_sharp;
    bool panel_tried = false, panel_shown = false;
    vk::Sampler panel_sampler;
    vk::PipelineLayout panel_layout;
    vk::Pipeline panel_pipeline;
    FocusShown sharp_shown; ///< what the sharp chain's newest image shows; no side: nothing
    Views eye_views;
    bool show_eyes = false, told_views = false, lost = false, wanted = false;
    bool recentre = false, centred = false, home_down = false;
    // FIX-GT7-896 (NoteWorn): the headset was taken off, and more than 30 cm from the middle; it is on again and comes to rest.
    bool away = false, far_away = false, settling = false;
    bool focused = false;                      ///< the session's state, as Poll last heard it
    XrPosef still_at{{0, 0, 0, 1}, {0, 0, 0}}; ///< the head, since `still_since` (0: not known)
    XrTime still_since = 0, settles_from = 0, worn_at = 0;
    XrTime worn_views = 0;                     ///< the time of the last place that was looked at
    u32 failed_frames = 0, frames = 0, taken = 0;
    u64 waiting = 0; ///< refreshes that left a finished picture for the next one (PERF-GT7-357)
    u64 made = 0, made_to = 0; ///< the pictures the GPU finished, shown or not, and the last one counted
    u32 held = 0;                 ///< headset frames the newest picture has been up
    Picture* holding = nullptr;   ///< PERF-GT7-930: the shown picture, kept for the ones made up from it
    u64 shown_step = 0;           ///< the race's step the headset shows, made up or not
    u32 filled_steps = 0;         ///< how far on the last one made up from it was
    // PERF-GT7-1170
    bool filled_between = false;  ///< and it was made with the picture after it
    s64 base = 0;                 ///< the delay without the refresh more for it
    u32 extra = 0;                ///< that one: 0 or 1
    std::array<bool, 90> missed{}; ///< of the last pictures: it came too late to blend the step before it
    size_t miss_count = 0;
    std::array<u32, 4> step_gaps{}; ///< FEAT-GT7-1195: pictures by the race's steps since the one before, since the last report
    u64 miss_last = 0, steps_judged = 0;
    u32 between = 0, between_alone = 0, repeated = 0; ///< since the last report; alone: the earlier picture was not used
    double blend_took = 0;        ///< ms, the last one made with the earlier picture; less with each made without
    double blend_sum = 0, blend_most = 0;
    std::array<u32, 3> guesses{}; ///< from the held picture of step `guessed_from`, by how many steps on: the one after it has not come yet
    u64 guessed_from = 0;
    u32 guessed_late = 0, guessed_gap = 0, guessed_there = 0; ///< since the last report: what became of them
#ifdef RYGT_VR_DEV
    std::array<double, 8> stage_sum{};
    u32 stage_count = 0;
#endif
    u32 moved_on = 0; ///< PERF-GT7-969: real pictures that went by the head's newest place
    double moved_sum = 0, moved_most = 0;
    u32 fills = 0, fill_two = 0, fill_late = 0;
    double fill_sum = 0, fill_most = 0;
    CardTime fill_card, moved_card, blend_card;
    // PERF-GT7-949, DIAG-GT7-949
    std::array<XrPosef, 2> head_eyes{XrPosef{{0, 0, 0, 1}, {0, 0, 0}}, XrPosef{{0, 0, 0, 1}, {0, 0, 0}}}; ///< the eyes as seen from the head
    Shake::Calm calm;
    u64 asked_last = 0, located_in = 0;
    std::chrono::steady_clock::time_point located_at{};
    Views asked_then, asked_now;
    XrPosef raw_head{{0, 0, 0, 1}, {0, 0, 0}};
    std::vector<HeadLine> head_lines;
    u32 head_written = 0;
    u32 heeds = 0;
    u32 unheeded = 0;
    bool time_ignored = false;            ///< it was seen to tell the same one; neither: not known yet
    bool time_heeded = false;             ///< the runtime tells another place for another time
    struct RuntimeTry {
        u32 count = 0, agains = 0;
        double again = 0, later = 0, next = 0, past = 0; ///< mm: the same time asked again, after so many ms; a refresh on; 100 ms ago
        double again_turn = 0;                           ///< degrees
    } tries;
    Views tried;
    std::chrono::steady_clock::time_point tried_at{};
    XrTime display_begun = 0;
    u32 middles = 0; ///< how often the middle was set
    u64 race_steps = 0, race_step_at = 0, fill_ready_at = 0, stood_at = 0; ///< the last: the last refresh in which the race had stood still for a third of a second
    bool race_moves = false, off_known = false;
    std::array<ToldPlace, 8> told_places{};
    size_t told_at = 0;
    Shake::Place was_off{};
    std::array<KindCount, kKinds> kinds{};
    Shake::Meter head_meter, drawn_meter; ///< where the head was, and where the pictures had it
    u32 uneven = 0, delay_resets = 0;
    double image_sum = 0, fence_sum = 0, card_sum = 0; ///< ms
    double direct3d_wait = 0, direct3d_run = 0;        ///< ms, FEAT-GT7-1196
    u32 card_skipped = 0; ///< refreshes in a row without the fps display, for want of time
    u32 without_sharp = 0;        ///< refreshes a race's first eye pictures waited for the sharp view (GFX-GT7-437)
    std::array<u32, 4> holds{};   ///< pictures by that, since the last report
    u64 refresh = 0;              ///< refreshes so far (GFX-GT7-368)
    u64 shown_at = 0;             ///< the refresh the newest picture was first shown at
    XrTime last_time = 0;
    double refresh_length = 0, refresh_part = 0; ///< ns; how late the frames since the last whole refresh were (FIX-GT7-814)
    double period_least = 0, period_most = 0;    ///< ns a refresh, as told since the last report
    double wait_sum = 0, wait_most = 0, end_sum = 0, end_most = 0; ///< ms in the headset's software (DIAG-GT7-815)
    u32 not_shown = 0;                           ///< frames it does not show: nobody wears it
    u64 refresh_told = 0;
    u64 judged = 0;               ///< the last picture whose lag was noted
    std::array<u64, 90> noted{};  ///< PERF-GT7-969: the refreshes they were noted at
    bool full_rate = true, settled = false;
    std::array<s64, 90> lags{};   ///< refreshes between pictures' steps and the GPU finishing them
    size_t lag_count = 0;
    s64 delay = 0;                ///< refreshes from a picture's steps to showing it: base + extra
    u32 delay_changes = 0;
    u32 lower_for = 0;            ///< pictures in a row that a lower delay would have done for (PERF-GT7-876)
    std::array<double, 3> copies_took{}; ///< ms, the last pictures' copies to the headset
    size_t copies_at = 0;
    u32 waits = 0, waits_won = 0, waits_left_out = 0;
    double waits_ms = 0;
    u32 fetches = 0, fetches_won = 0; ///< PERF-GT7-1179: refreshes that waited for the images first; a picture was there after it
    double fetch_took = 0, fetch_sum = 0; ///< ms, in this refresh; since the last report
    double take_sum = 0, take_most = 0; ///< ms a refresh spent on taking a picture over
    u32 take_count = 0;
    u32 take_long = 0;                  ///< refreshes that spent over 6
    /// Pictures by the race's steps since the one before, less the refreshes that one was shown for: 0 is
    /// even motion, anything else a jump.
    std::array<u32, 5> moves{};
    double late_sum = 0, late_squares = 0; ///< ms from the time the head was located for to the refresh
    u32 late_count = 0;
    Pace::Keeper pace; ///< DIAG-GT7-877
    std::vector<Pace::Finished> just_finished;
    XrTime display_from = 0;
    double usual_age = 20; ///< ms before a picture's refresh that the newest place of the head was for (PERF-GT7-875)
    u32 age_count = 32;
    double ahead_ms = 0, ahead_most = 0, ahead_lead = 0;
    u32 ahead_count = 0;
#ifdef RYGT_VR_DEV
    HeadsAhead ahead_before;
    std::array<double, 2> apart_same{}, apart_next{}; ///< mm, degrees
    u32 apart_count = 0;
    std::array<std::array<SideCount, 2>, kSideLetters.size()> side_counts{};
    char side_what = 0;
    bool side_new = false;
    u64 side_since = 0;
#endif
    u64 shown = 0, race_frames = 0;
    std::chrono::steady_clock::time_point since{}, next_request{}, race_seen{},
        reported{};
};

} // namespace

#ifdef RYGT_VR_DEV
bool DevWord(const char* word) {
    return Dev(word);
}
#endif
bool FrameJitter(float& x, float& y) {
    if (Jitter() <= 0.0f) return false;
    x = g_frame_jitter_x.load(std::memory_order_relaxed);
    y = g_frame_jitter_y.load(std::memory_order_relaxed);
    return true;
}

float TaaShareWanted() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_TAA_SHARE");
        return env && *env ? std::clamp(static_cast<float>(std::atof(env)), 0.0f, 1.0f) : 0.12f;
    }();
    return wanted;
}

float TaaMark() { // vr_taa.frag's c[5]
    return Dev("nocount") ? 3.0f : 2.0f;
}

/// GFX-GT7-798 (SHADGT_VR_GLINT, 1 to 64): how bright a small light may be before vr_taa.frag's mean takes it for one picture's noise.
/// It presses bright values below 1, so a glint of three pixels on paint or chrome weighs no more than the paint beside it and goes out.
float GlintKnee() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_GLINT");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 1.0f, 64.0f) : 1.0f;
    }();
#ifdef RYGT_VR_DEV
    if (Dev("noglint")) return 1.0f;
    if (Dev("glint16")) return 16.0f;
    if (Dev("glint32")) return 32.0f;
#endif
    return wanted;
}

/// GFX-GT7-445: 1: beside the sun vr_taa.frag blends as the game does; SHADGT_VR_SUN_TAA=0, word "suntaa": 0, not so.
float SunAsGame() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SUN_TAA");
        return env && env[0] == '0' ? 0.0f : 1.0f;
    }();
#ifdef RYGT_VR_DEV
    if (Dev("suntaa")) return 0.0f;
    if (Dev("turnpaint")) return 2.0f;
    if (Dev("taaparts")) return 3.0f;
    if (Dev("taaold")) return 4.0f;
    if (Dev("noturns")) return -1.0f;
#endif
    return wanted;
}

// GFX-GT7-430: how vr_taa.frag, which stands in for the game's TAA, blends: the share of a new picture and how
// fast a sample counts less with its distance from the pixel's middle (0: only the nearest one counts).
// GFX-GT7-706: `wide`: the wide view's own share, SHADGT_VR_TAA_SHARE_WIDE. Its pixels are large and lie at the edge
// of the eye, which sees flicker best; a glance uncovers nothing in it, for it does not move with the eyes.
bool TaaShare(float& share, float& falloff, bool wide) {
    if (Common::BindlessOn() && !HeapViews()) return false; // FIX-GT7-951: the game's own shader runs then, and has its own use for these constants
    static const float wanted = TaaShareWanted();
    static const float wanted_wide = [] {
        const char* const env = std::getenv("SHADGT_VR_TAA_SHARE_WIDE");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.02f, 1.0f) : 0.07f;
    }();
    share = wide && wanted > 0.0f ? wanted_wide : wanted, falloff = 3.0f;
#ifdef RYGT_VR_DEV
    if (Dev("taagame")) return false;
    if (Dev("taa08")) share = 0.08f;
    if (Dev("taa18")) share = 0.18f;
    if (wide && Dev("wide05")) share = 0.05f;
    if (wide && Dev("wide07")) share = 0.07f;
    if (wide && Dev("wide12")) share = 0.12f;
    if (Dev("taaplain")) falloff = 0.0f;
    if (Dev("taasoft")) falloff = 1.0f;
#endif
    return share > 0.0f;
}

// --- Foveated rendering ---------------------------------------------------------------------------
// The GPU's shading rate image: one texel for each 16x16 pixels of each eye. It is written at a flip,
// between two frames, so one image serves all of them.

struct Rates {
    static constexpr u32 kTile = 16, kSlots = 16;
    VkImage image{};
    VkBuffer staging{};
    u8* mapped{};
    u32 width = 0, height = 0; ///< of the eye picture
    u32 slot = 0, frames = 0;
    bool written = false;
    std::array<XrVector3f, 2> gaze{};
    std::array<XrFovf, 2> fov{};
    bool tracked = false;
    vk::ImageView view{};
};
Rates g_rates;                                        // the recorder's
std::atomic<VkImageView> g_rate_view{};               // for passes, once written
std::atomic<u64> g_rate_size{};                       // width << 32 | height

bool MakeRates(u32 width, u32 height) {
    if (g_rates.image && g_rates.width == width && g_rates.height == height) {
        return true;
    }
    if (g_rates.width != 0) {
        return false; // the eye size never changes while the game runs
    }
    g_rates.width = width;
    g_rates.height = height;
    const u32 columns = (width + Rates::kTile - 1) / Rates::kTile;
    const u32 rows = (height + Rates::kTile - 1) / Rates::kTile;
    const VkImageCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8_UINT,
        .extent = {columns, rows, 1},
        .mipLevels = 1,
        .arrayLayers = 2,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    const VmaAllocationCreateInfo device_memory{.usage = VMA_MEMORY_USAGE_AUTO, .priority = Vulkan::TargetMemoryPriority};
    const VkBufferCreateInfo buffer{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = u64{columns} * rows * 2 * Rates::kSlots,
                                    .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    const VmaAllocationCreateInfo host{
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                 VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO,
        .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
    VmaAllocation image_memory{}, buffer_memory{};
    VmaAllocationInfo mapped{};
    if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &device_memory, &g_rates.image, &image_memory,
                       nullptr) != VK_SUCCESS ||
        vmaCreateBuffer(g_vulkan->GetAllocator(), &buffer, &host, &g_rates.staging, &buffer_memory,
                        &mapped) != VK_SUCCESS) {
        g_rates.image = {};
        Log("no memory for the shading rates: no foveated rendering");
        return false;
    }
    g_rates.mapped = static_cast<u8*>(mapped.pMappedData);
    const auto [result, view] = g_vulkan->GetDevice().createImageView(
        {.image = vk::Image{g_rates.image},
         .viewType = vk::ImageViewType::e2DArray,
         .format = vk::Format::eR8Uint,
         .subresourceRange = Range(2)});
    if (result != vk::Result::eSuccess) {
        g_rates.image = {};
        return false;
    }
    g_rates.view = view;
    Log("foveated rendering: %ux%u rates for each eye", columns, rows);
    return true;
}

/// PERF-GT7-845 (SHADGT_VR_SOFT=<pixel program>,<..>): nothing by itself yet.
const std::vector<u32>& SoftPrograms() {
    static const std::vector<u32> programs = [] {
        std::vector<u32> all;
        const char* at = std::getenv("SHADGT_VR_SOFT");
        while (at && *at) {
            char* end = nullptr;
            const u32 hash = u32(std::strtoul(at, &end, 16));
            if (end == at) break;
            if (hash != 0) all.push_back(hash);
            at = *end == ',' ? end + 1 : end;
        }
        return all;
    }();
    return programs;
}

/// GFX-GT7-712 (SHADGT_VR_RATES): the largest block of pixels that shares one shader run in the wide view: 4 (4x4, as it
/// was made for one large view), 2 (2x2) or 0 (none). At 1280 pixels its blocks showed: clouds were made of squares.
/// GFX-GT7-747: 0 unless asked. Only the left eye had it (what is drawn for the right alone goes to passes of one layer, which take
/// no rates), so the eyes differed; and it saves 1 to 2 % of the card at High Speed Ring, where the card is the limit.
u32 LargestRate() {
    static const u32 wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_RATES");
        return env && *env ? u32(std::clamp(std::atoi(env), 0, 4)) : 0u;
    }();
    return Dev("norates") ? 0u : Dev("rates2") ? 2u : Dev("rates4") ? 4u : wanted;
}

/// Full detail around the gaze, then one shader run for 2x2 pixels, then for 4x4. An eye resolves about
/// 60 / (1 + degrees / 2.3) pixels per degree, so with gaze the rings hide; without it they are wider.
void WriteRates(u8* out, u32 columns, u32 rows, const XrFovf& fov, const XrVector3f& gaze, bool tracked) {
    const float near_cos = std::cos((tracked ? 12.0f : 20.0f) / 57.29578f);
    const float far_cos = std::cos((tracked ? 25.0f : 35.0f) / 57.29578f);
    const float near_2 = near_cos * near_cos, far_2 = far_cos * far_cos;
    const u8 coarsest = LargestRate() > 2 ? 0xa : 0x5;
    const float left = std::tan(fov.angleLeft), right = std::tan(fov.angleRight);
    const float up = std::tan(fov.angleUp), down = std::tan(fov.angleDown);
    for (u32 row = 0; row < rows; ++row) {
        const float y = up + (down - up) * (float(row) + 0.5f) / float(rows);
        for (u32 column = 0; column < columns; ++column) {
            const float x = left + (right - left) * (float(column) + 0.5f) / float(columns);
            const float along = std::max(x * gaze.x + y * gaze.y - gaze.z, 0.0f);
            const float cos_2 = along * along / (x * x + y * y + 1.0f);
            *out++ = cos_2 >= near_2 ? 0x0 : cos_2 >= far_2 ? 0x5 : coarsest; // log2 width << 2 | log2 height
        }
    }
}

// PERF-GT7-845: 2x2 everywhere, for passes of soft things in either view.
constexpr u32 kSoftSide = 256; // tiles: 4096 pixels
std::atomic<VkImageView> g_soft_view{};
void MakeSoftRates(Scheduler& scheduler) {
    static u32 frames = 0;
    static VkImageView made{};
    if (frames > 3 || SoftPrograms().empty() || !g_vulkan->IsShadingRateAttachmentOn()) return;
    if (frames++ == 3) g_soft_view = made; // recorded and past by now
    if (frames != 1) return;
    const VkImageCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8_UINT,
        .extent = {kSoftSide, kSoftSide, 1},
        .mipLevels = 1,
        .arrayLayers = 2,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    const VmaAllocationCreateInfo device_memory{.usage = VMA_MEMORY_USAGE_AUTO, .priority = Vulkan::TargetMemoryPriority};
    VkImage image{};
    VmaAllocation memory{};
    frames = 100; // (in case it fails)
    if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &device_memory, &image, &memory, nullptr) != VK_SUCCESS) return;
    const auto [result, view] = g_vulkan->GetDevice().createImageView({.image = vk::Image{image},
                                                                       .viewType = vk::ImageViewType::e2DArray,
                                                                       .format = vk::Format::eR8Uint,
                                                                       .subresourceRange = Range(2)});
    if (result != vk::Result::eSuccess) return;
    scheduler.EndRendering();
    const auto commands = scheduler.CommandBuffer();
    vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eNone,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{image},
        .subresourceRange = Range(2),
    };
    commands.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    vk::ClearColorValue two{};
    two.uint32[0] = 0x5; // log2 width << 2 | log2 height
    commands.clearColorImage(vk::Image{image}, vk::ImageLayout::eGeneral, two, Range(2));
    barrier.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer;
    barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
    barrier.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShadingRateAttachmentKHR;
    barrier.dstAccessMask = vk::AccessFlagBits2::eFragmentShadingRateAttachmentReadKHR;
    barrier.oldLayout = vk::ImageLayout::eGeneral;
    commands.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    made = static_cast<VkImageView>(view);
    frames = 1;
}

/// At a flip: the rates for the next frame.
void UpdateRates(Scheduler& scheduler, u32 width, u32 height) {
    MakeSoftRates(scheduler);
    // PERF-GT7-973: no pass takes them then (PassRates), and yet nearly every picture sent new ones, with a full stop of the card, as the eyes moved.
    if (LargestRate() < 2 && Ab::Side('Q')) return;
    if (!g_vulkan->IsShadingRateAttachmentOn() || !MakeRates(width, height)) {
        return;
    }
    Views views;
    {
        std::scoped_lock lock{g_views_mutex};
        views = g_views;
    }
    if (!views.valid) {
        return;
    }
    if (g_rates.written && ++g_rates.frames == 3) {
        // Passes that other threads still recorded for the frames before are past by now.
        g_rate_size = u64{width} << 32 | height;
        g_rate_view = static_cast<VkImageView>(g_rates.view);
    }
    XrVector3f direction = views.gaze_valid ? views.gaze : XrVector3f{0, 0, -1};
#ifdef RYGT_VR_DEV
    if (Dev("look")) {
        direction = {0.5f, 0.0f, -0.866f}; // 30 degrees to the right
        views.gaze_valid = true;
    }
#endif
    direction = Turn(views.head.orientation, direction);
    std::array<XrVector3f, 2> gaze;
    static u32 largest = 0;
    bool same = g_rates.written && g_rates.tracked == views.gaze_valid && largest == LargestRate();
    largest = LargestRate();
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrQuaternionf& q = views.eye[eye].orientation;
        gaze[eye] = Turn({-q.x, -q.y, -q.z, q.w}, direction);
        const XrVector3f& old = g_rates.gaze[eye];
        same = same && std::abs(gaze[eye].x - old.x) + std::abs(gaze[eye].y - old.y) < 0.005f &&
               std::memcmp(&g_rates.fov[eye], &views.fov[eye], sizeof(XrFovf)) == 0;
    }
    if (same) {
        return;
    }
    const u32 columns = (width + Rates::kTile - 1) / Rates::kTile;
    const u32 rows = (height + Rates::kTile - 1) / Rates::kTile;
    const u64 size = u64{columns} * rows;
    const u64 offset = size * 2 * g_rates.slot;
    g_rates.slot = (g_rates.slot + 1) % Rates::kSlots;
    for (u32 eye = 0; eye < 2; ++eye) {
        WriteRates(g_rates.mapped + offset + size * eye, columns, rows, views.fov[eye], gaze[eye],
                   views.gaze_valid);
    }
#ifdef RYGT_VR_DEV
    if (static u32 told = 0; told++ < 4 || told % 2000 == 0) { // DIAG-GT7-746
        for (u32 eye = 0; eye < 2; ++eye) {
            const u8* const p = g_rates.mapped + offset + size * eye;
            Log("rates of eye %u: %u of %u in full detail, gaze %.2f %.2f %.2f (tracked %u), fov %.2f %.2f %.2f %.2f", eye, u32(std::count(p, p + size, u8{0})),
                u32(size), gaze[eye].x, gaze[eye].y, gaze[eye].z, u32(views.gaze_valid), views.fov[eye].angleLeft, views.fov[eye].angleRight,
                views.fov[eye].angleUp, views.fov[eye].angleDown);
        }
    }
#endif
    scheduler.EndRendering();
    const auto commands = scheduler.CommandBuffer();
    vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = g_rates.written ? vk::ImageLayout::eGeneral : vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{g_rates.image},
        .subresourceRange = Range(2),
    };
    commands.pipelineBarrier2(
        vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    commands.copyBufferToImage(vk::Buffer{g_rates.staging}, vk::Image{g_rates.image},
                               vk::ImageLayout::eGeneral,
                               vk::BufferImageCopy{.bufferOffset = offset,
                                                   .imageSubresource = Layers(2),
                                                   .imageExtent = {columns, rows, 1}});
    barrier.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer;
    barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
    barrier.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShadingRateAttachmentKHR;
    barrier.dstAccessMask = vk::AccessFlagBits2::eFragmentShadingRateAttachmentReadKHR;
    barrier.oldLayout = vk::ImageLayout::eGeneral;
    commands.pipelineBarrier2(
        vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    g_rates.written = true;
    g_rates.gaze = gaze;
    g_rates.fov = views.fov;
    g_rates.tracked = views.gaze_valid;
}

/// Where the next frame's sharp view looks. It stays while the eyes move little: each move
/// makes the game's smoothing over time start over at the view's edge.
/// GFX-GT7-432 (SHADGT_VR_SHARP_DENSITY=0.5..2): the sharp view's pixels to a degree, as a factor of what the headset
/// asks for. The same pixels cover a smaller part around the gaze: 1 covers 44 degrees, 1.5 30. The runtime brings them
/// down to the headset's own, so each of those is made of 1.5 x 1.5: real samples against grain.
float SharpDensity() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SHARP_DENSITY");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.5f, 2.0f) : 1.0f;
    }();
    return Dev("dense10") ? 1.0f : Dev("dense12") ? 1.25f : Dev("dense15") ? 1.5f : Dev("dense20") ? 2.0f : wanted;
}

std::atomic<bool> g_eyes_followed{false}; ///< PERF-GT7-945: the sharp view is where the driver looks

std::optional<FocusShown> AimSharpView() {
    Views views;
    {
        std::scoped_lock lock{g_views_mutex};
        views = g_views;
    }
    if (!FocusReady() || !views.valid) {
        return std::nullopt;
    }
    // A blink or a moment's loss keeps the last place. Lost for longer: the middle, and as wide as can be.
    static XrVector3f last{0, 0, -1};
    static std::chrono::steady_clock::time_point seen_at{};
    const auto now = std::chrono::steady_clock::now();
    if (views.gaze_valid) last = views.gaze, seen_at = now;
    bool tracked = now - seen_at < std::chrono::seconds(1);
    XrVector3f direction = tracked ? last : XrVector3f{0, 0, -1};
#ifdef RYGT_VR_DEV
    tracked |= Dev("dense") || Dev("look") || Dev("gazeswing") || Dev("gazejump");
    if (Dev("look")) {
        direction = {0.34f, 0.0f, -0.94f}; // 20 degrees to the right
    } else if (Dev("gazeswing")) {
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        direction = {float(0.4 * std::sin(t)), float(0.2 * std::cos(t * 0.7)), -0.9f};
    } else if (Dev("gazejump")) { // eight jumps of 15 degrees a second
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        direction = u64(t * 8.0) & 1 ? XrVector3f{0.12f, 0.05f, -0.99f} : XrVector3f{-0.12f, -0.02f, -0.99f};
    }
#endif
    g_eyes_followed.store(tracked, std::memory_order_relaxed);
    const float dense = tracked ? SharpDensity() : std::min(SharpDensity(), 1.0f);
    direction = Turn(views.head.orientation, direction);
    float x = 0.0f, y = 0.0f, across = 0.0f, high = 0.0f;
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrQuaternionf& q = views.eye[eye].orientation;
        const XrVector3f gaze = Turn({-q.x, -q.y, -q.z, q.w}, direction);
        const float left = std::tan(views.fov[eye].angleLeft), right = std::tan(views.fov[eye].angleRight);
        const float up = std::tan(views.fov[eye].angleUp), down = std::tan(views.fov[eye].angleDown);
        const float away = std::max(-gaze.z, 0.1f);
        x += 0.5f * (gaze.x / away - left) / (right - left);
        y += 0.5f * (up - gaze.y / away) / (up - down);
        across = right - left;
        high = up - down;
    }
    static float at_x = 0.5f, at_y = 0.5f;
    // As many pixels to a degree as the headset asks for. Its own eye views are narrower (Locate).
    const float sharp = static_cast<float>(FocusSide());
    const float native = g_native_height;
    const float density = g_asked_height / (native > 0.0f ? native : high) * dense;
    float kStill = 0.05f / dense; // tangent, about 3 degrees; less where the sharp view is smaller
    // FEAT-GT7-974 (SHADGT_VR_FOCUS_STILL=0.5..15): how many degrees the eyes may go before the sharp view follows them; never past its edge.
    static const float still = [] {
        const char* const env = std::getenv("SHADGT_VR_FOCUS_STILL");
        const float degrees = env ? std::strtof(env, nullptr) : 0.0f;
        return degrees > 0.0f ? std::tan(std::clamp(degrees, 0.5f, 15.0f) / 57.29578f) : 0.0f;
    }();
    if (still > 0.0f && Ab::Side('S')) kStill = std::min(still, 0.8f * 0.5f * sharp / density);
#ifdef RYGT_VR_DEV
    static u32 moved = 0, asked = 0;
    static auto told_at = now;
    ++asked, moved += std::abs(x - at_x) * across > kStill || std::abs(y - at_y) * high > kStill;
    if (now - told_at > std::chrono::seconds(10)) {
        const double s = std::chrono::duration<double>(now - told_at).count();
        Log("DIAG-GT7-972: the sharp view moved %.1f times a second of %.0f; it stays within %.1f degrees", moved / s, asked / s, std::atan(kStill) * 57.29578f);
        moved = asked = 0, told_at = now;
    }
#endif
    if (std::abs(x - at_x) * across > kStill || std::abs(y - at_y) * high > kStill) {
        at_x = x;
        at_y = y;
    }
    return FocusShown{.x = at_x, .y = at_y, .zoom_x = across * density / sharp, .zoom_y = high * density / sharp,
                      .dense = dense};
}

/// GFX-GT7-362: the eyes' copy for the headset with their edges smoothed, instead of the plain blit.
/// The eyes go first into an image of the picture's own (what the game's eye image allows is not
/// ours to know), which vr_aa.comp reads. SmoothingReady: the pipeline and images, false: blit as
/// before; SmoothedCopy: into the frame's command list.
vk::PipelineLayout g_smooth_layout;
vk::Pipeline g_smooth_pipeline;
bool SmoothingReady(Picture& picture, u32 width, u32 height) {
    if (!PostPass() && Fill::Wanted() && picture.layers == 2 && picture.format == vk::Format::eR8G8B8A8Unorm && !picture.smooth_to) { // PERF-GT7-930 reads it
        const auto [result, view] = g_vulkan->GetDevice().createImageView(
            {.image = vk::Image{picture.image}, .viewType = vk::ImageViewType::e2DArray, .format = picture.format, .subresourceRange = Range(2)});
        if (result == vk::Result::eSuccess) picture.smooth_to = view;
    }
    if (!PostPass() || picture.layers != 2 || picture.format != vk::Format::eR8G8B8A8Unorm) {
        return false;
    }
    const vk::Device device = g_vulkan->GetDevice();
    static vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout& layout = g_smooth_layout;
    vk::Pipeline& pipeline = g_smooth_pipeline;
    static bool made = false;
    if (!made) {
        made = true;
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{
            {{0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
             {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute}}};
        const vk::DescriptorSetLayoutCreateInfo set_info{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = 2,
            .pBindings = bindings.data()};
        const vk::ShaderModule module = CompileSPV(VR_AA_COMP, device);
        if (module && device.createDescriptorSetLayout(&set_info, nullptr, &set_layout) == vk::Result::eSuccess) {
            const vk::PushConstantRange post_range{vk::ShaderStageFlagBits::eCompute, 0, sizeof(PostConstants)};
            const vk::PipelineLayoutCreateInfo layout_info{.setLayoutCount = 1, .pSetLayouts = &set_layout,
                                                           .pushConstantRangeCount = 1, .pPushConstantRanges = &post_range};
            if (device.createPipelineLayout(&layout_info, nullptr, &layout) == vk::Result::eSuccess) {
                const vk::ComputePipelineCreateInfo info{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
                    .layout = layout};
                (void)device.createComputePipelines({}, 1, &info, nullptr, &pipeline);
            }
        }
        device.destroyShaderModule(module);
        Log(pipeline ? "the eyes' post pass: smoothing %s, sharpening %.2f" : "the eyes' post pass could not be built",
            SmoothEdges() ? "on" : "off", Sharpen());
    }
    if (!pipeline) {
        return false;
    }
    if (!picture.smooth_from) {
        const VkImageCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_A2B10G10R10_UNORM_PACK32, // GFX-GT7-707: as the game's
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 2,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        };
        const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO, .priority = Vulkan::TargetMemoryPriority};
        if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &allocation, &picture.smooth_from,
                           &picture.smooth_from_memory, nullptr) != VK_SUCCESS) {
            picture.smooth_from = {};
            return false;
        }
        const vk::ImageViewCreateInfo from{.image = vk::Image{picture.smooth_from},
                                           .viewType = vk::ImageViewType::e2DArray,
                                           .format = vk::Format::eA2B10G10R10UnormPack32,
                                           .subresourceRange = Range(2)};
        const vk::ImageViewCreateInfo to{.image = vk::Image{picture.image},
                                         .viewType = vk::ImageViewType::e2DArray,
                                         .format = vk::Format::eR8G8B8A8Unorm,
                                         .subresourceRange = Range(2)};
        const auto [r1, v1] = device.createImageView(from);
        const auto [r2, v2] = device.createImageView(to);
        if (r1 != vk::Result::eSuccess || r2 != vk::Result::eSuccess) {
            if (r1 == vk::Result::eSuccess) device.destroyImageView(v1);
            if (r2 == vk::Result::eSuccess) device.destroyImageView(v2);
            vmaDestroyImage(g_vulkan->GetAllocator(), picture.smooth_from, picture.smooth_from_memory);
            picture.smooth_from = {};
            return false;
        }
        picture.smooth_from_view = v1;
        picture.smooth_to = v2;
    }
    return true;
}

void SmoothedCopy(vk::CommandBuffer commands, Picture& picture, vk::Image eyes, u32 width, u32 height) {
    const vk::ImageMemoryBarrier2 into_copy{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{picture.smooth_from},
        .subresourceRange = Range(2),
    };
    commands.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &into_copy});
    const std::array<vk::Offset3D, 2> corners{
        {{.x = 0, .y = 0, .z = 0}, {.x = s32(width), .y = s32(height), .z = 1}}};
    const vk::ImageBlit region{.srcSubresource = Layers(2), .srcOffsets = corners,
                               .dstSubresource = Layers(2), .dstOffsets = corners};
    commands.blitImage(eyes, vk::ImageLayout::eGeneral, vk::Image{picture.smooth_from}, vk::ImageLayout::eGeneral,
                       region, vk::Filter::eNearest);
    const vk::MemoryBarrier2 copied{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead | vk::AccessFlagBits2::eShaderStorageWrite,
    };
    commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
    const vk::DescriptorImageInfo from{.imageView = vk::ImageView{picture.smooth_from_view},
                                       .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo to{.imageView = vk::ImageView{picture.smooth_to},
                                     .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 2> writes{
        {{.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &from},
         {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &to}}};
    commands.bindPipeline(vk::PipelineBindPoint::eCompute, g_smooth_pipeline);
    commands.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, g_smooth_layout, 0, writes);
    const PostConstants post = Post(picture.color);
    commands.pushConstants(g_smooth_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(post), &post);
    commands.dispatch((width + 7) / 8, (height + 7) / 8, 2);
}

/// PERF-GT7-930: into the frame's command list, what a made-up picture after this one needs.
/// `earlier`: the picture before `before`, for a check.
void KeepForFill(vk::CommandBuffer commands, Picture& picture, const Picture* before, [[maybe_unused]] const Picture* earlier, vk::Image wide) {
    Fill::Inputs in;
    if (!picture.views.valid || picture.views.steps == 0 || !FocusFillInputs(commands, wide, in)) {
        return;
    }
    std::array<Fill::Eye, 2> eyes;
    for (u32 i = 0; i < 2; ++i) {
        const XrPosef& pose = picture.views.eye[i];
        const XrFovf& fov = picture.views.fov[i];
        eyes[i] = {{pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w},
                   {pose.position.x, pose.position.y, pose.position.z},
                   {std::tan(fov.angleLeft), std::tan(fov.angleRight), std::tan(fov.angleUp), std::tan(fov.angleDown)}};
    }
    const FocusShown& shown = picture.shown;
    in.near_goes = FillNear();
    in.color = picture.color;
    if (!FillJitterOut()) {
        for (Fill::Inputs::View& view : in.views) view.jitter = {};
    } else if (static bool told = false; !told && in.views[0].jitter != std::array<float, 2>{}) {
        told = true;
        Log("PERF-GT7-1171: the jitter is taken out of the motion for made-up pictures, first %.3f %.3f of a pixel", in.views[0].jitter[0], in.views[0].jitter[1]);
    }
    Fill::Keep(g_vulkan->GetAllocator(), g_vulkan->GetDevice(), commands, in, picture.fill, before ? &before->fill : nullptr, eyes, {shown.x, shown.y, shown.zoom_x, shown.zoom_y},
               picture.views.steps);
#ifdef RYGT_VR_DEV
    if (FocusShotDue() && before && before->fill.ready && picture.views.steps > before->views.steps) { // DIAG-GT7-929: this picture made up from the one before
        std::array<VkImage, 2> made{};
        Fill::Shift shift{.follow = FillHead()}, half = shift;
        for (u32 e = 0; shift.follow && e < 2; ++e) {
            const XrVector3f &a = before->views.eye[e].position, &b = picture.views.eye[e].position;
            shift.eyes[e] = SeenFromEye(before->views.eye[e], {b.x - a.x, b.y - a.y, b.z - a.z});
            for (u32 i = 0; i < 3; ++i) half.eyes[e][i] = 0.5f * shift.eyes[e][i];
        }
        if (Fill::MakeUp(g_vulkan->GetAllocator(), g_vulkan->GetDevice(), commands, before->fill, {before->smooth_to, before->sharp_view}, u32(picture.views.steps - before->views.steps),
                         shift, Dev("fillpaint"), made, 1)) {
            for (u32 v = 0; v < 2; ++v) FocusShotKeep(commands, 4, v != 0, made[v]);
        }
        // For a clip: the refresh between the two, if the race made two steps.
        if (picture.views.steps - before->views.steps == 2 &&
            Fill::MakeUp(g_vulkan->GetAllocator(), g_vulkan->GetDevice(), commands, before->fill, {before->smooth_to, before->sharp_view}, 1, half, false, made, 1)) {
            for (u32 v = 0; v < 2; ++v) FocusShotKeep(commands, 7, v != 0, made[v]);
        }
        FocusShotKeep(commands, 5, false, picture.image), FocusShotKeep(commands, 5, true, picture.sharp);
        // PERF-GT7-1170: the real picture before this one, blended from this one and the one before that: as if it had not been there. Kept under this one's
        // number, seen as this one is, for the head's place of the one it stands for. (This one's motion begins at the one left out, not at the outer one.)
        if (earlier && earlier->fill.ready && picture.fill.ready && earlier->smooth_to && earlier->sharp_view && picture.smooth_to && picture.sharp_view && before->views.steps > earlier->views.steps &&
            picture.views.steps - earlier->views.steps <= 4 && earlier->views.middle == picture.views.middle && before->views.middle == picture.views.middle) {
            Views to = picture.views;
            for (u32 e = 0; e < 2; ++e) to.eye[e].position = before->views.eye[e].position;
            const Fill::Between later{.kept = &picture.fill, .picture = {picture.smooth_to, picture.sharp_view}, .steps = -static_cast<float>(picture.views.steps - before->views.steps), .shift = ShiftTo(picture.views, to), .no_strips = NoStrips()};
            const Fill::Between last{.kept = &earlier->fill, .picture = {earlier->smooth_to, earlier->sharp_view}, .steps = static_cast<float>(before->views.steps - earlier->views.steps), .shift = ShiftTo(earlier->views, to), .turn = TurnsTo(earlier->views, to)};
            if (Fill::Blend(g_vulkan->GetAllocator(), g_vulkan->GetDevice(), commands, later, Dev("fillalone") ? nullptr : &last, Dev("fillpaint"), made, 1)) {
                for (u32 v = 0; v < 2; ++v) FocusShotKeep(commands, 8, v != 0, made[v]);
                FocusShotNote("blend " + std::to_string(earlier->views.steps) + " " + std::to_string(before->views.steps) + " " + std::to_string(picture.views.steps));
            }
        }
    }
#endif
}

/// Into the frame's command list: the sharp view's copy for the headset, with its soft edge.
void CopySharpView(vk::CommandBuffer commands, Picture& picture, vk::Image wide) {
    picture.shown = {};
    FocusShown shown;
    if (!FocusPicture(commands, wide, shown)) {
        return;
    }
    const vk::Device device = g_vulkan->GetDevice();
    static vk::DescriptorSetLayout set_layout;
    static vk::PipelineLayout layout;
    static vk::Pipeline pipeline;
    static bool made = false;
    if (!made) {
        made = true;
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{
            {{0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
             {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute}}};
        const vk::DescriptorSetLayoutCreateInfo set_info{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = 2,
            .pBindings = bindings.data()};
        const vk::ShaderModule module = PostPass() ? CompileSPV(VR_FOCUS_AA_COMP, device) : CompileSPV(VR_FOCUS_COMP, device);
        if (module && device.createDescriptorSetLayout(&set_info, nullptr, &set_layout) == vk::Result::eSuccess) {
            const vk::PushConstantRange post_range{vk::ShaderStageFlagBits::eCompute, 0, sizeof(PostConstants)};
            const vk::PipelineLayoutCreateInfo layout_info{.setLayoutCount = 1, .pSetLayouts = &set_layout,
                                                           .pushConstantRangeCount = 1, .pPushConstantRanges = &post_range};
            if (device.createPipelineLayout(&layout_info, nullptr, &layout) == vk::Result::eSuccess) {
                // FEAT-GT7-1233 (SHADGT_VR_FOCUS_OUTLINE=1): a green line around the sharp view, to see where it is.
                const char* const outline_env = std::getenv("SHADGT_VR_FOCUS_OUTLINE");
                const u32 outline = outline_env && outline_env[0] == '1' ? std::max(shown.side / 256, 3u) : 0u;
                const vk::SpecializationMapEntry outline_entry{0, 0, sizeof(outline)};
                const vk::SpecializationInfo outline_info{1, &outline_entry, sizeof(outline), &outline};
                const vk::ComputePipelineCreateInfo info{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main", .pSpecializationInfo = &outline_info},
                    .layout = layout};
                (void)device.createComputePipelines({}, 1, &info, nullptr, &pipeline);
            }
        }
        device.destroyShaderModule(module);
        Log(pipeline ? "the sharp view goes to the headset" : "the sharp view's copy could not be built");
    }
    if (!pipeline) {
        return;
    }
    if (!picture.sharp) {
        const VkImageCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {shown.side, shown.side, 1},
            .mipLevels = 1,
            .arrayLayers = 2,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
        };
        const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO, .priority = Vulkan::TargetMemoryPriority};
        if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &allocation, &picture.sharp, &picture.sharp_memory,
                           nullptr) != VK_SUCCESS) {
            picture.sharp = {};
            return;
        }
        const auto [result, view] = device.createImageView({.image = vk::Image{picture.sharp},
                                                            .viewType = vk::ImageViewType::e2DArray,
                                                            .format = vk::Format::eR8G8B8A8Unorm,
                                                            .subresourceRange = Range(2)});
        if (result != vk::Result::eSuccess) {
            vmaDestroyImage(g_vulkan->GetAllocator(), picture.sharp, picture.sharp_memory);
            picture.sharp = {};
            return;
        }
        picture.sharp_view = view;
    }
    const vk::ImageMemoryBarrier2 target{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{picture.sharp},
        .subresourceRange = Range(2),
    };
    commands.pipelineBarrier2(
        vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &target});
    const vk::DescriptorImageInfo from{.imageView = vk::ImageView{shown.view},
                                       .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo to{.imageView = vk::ImageView{picture.sharp_view},
                                     .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 2> writes{
        {{.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &from},
         {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &to}}};
    commands.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
    commands.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
    const PostConstants post = Post(picture.color, shown.dense);
    commands.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(post), &post);
    commands.dispatch((shown.side + 7) / 8, (shown.side + 7) / 8, 2);
    picture.shown = shown;
}

bool WantsFoveation() {
    // FIX-GT7-1284: only where a pass will bring rates. By default none does (GFX-GT7-747), but every pipeline still said that one may
    // come, and on a Radeon RX 7900 XTX the race stayed black in the headset with that.
    return g_device_ok && Foveation() && (LargestRate() >= 2 || !SoftPrograms().empty());
}

bool SoftProgram(u32 hash) {
    const auto& programs = SoftPrograms();
    return !programs.empty() && std::ranges::find(programs, hash) != programs.end() && g_soft_view.load(std::memory_order_relaxed) && Ab::Side('u');
}

bool IsSoftRates(const void* chained) {
    const auto* const rates = static_cast<const VkRenderingFragmentShadingRateAttachmentInfoKHR*>(chained);
    return rates && rates->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR && rates->imageView != VK_NULL_HANDLE &&
           rates->imageView == g_soft_view.load(std::memory_order_acquire);
}

std::optional<vk::RenderingFragmentShadingRateAttachmentInfoKHR> PassRates(u32 width, u32 height,
                                                                           u32 layers, bool depth, bool soft) {
    if (const VkImageView view = soft ? g_soft_view.load(std::memory_order_acquire) : VkImageView{}) {
        return vk::RenderingFragmentShadingRateAttachmentInfoKHR{
            .imageView = vk::ImageView{view},
            .imageLayout = vk::ImageLayout::eGeneral,
            .shadingRateAttachmentTexelSize = {Rates::kTile, Rates::kTile},
        };
    }
    const VkImageView view = g_rate_view.load(std::memory_order_acquire);
    if (!view) {
        return std::nullopt;
    }
    const bool eyes = g_rate_size.load(std::memory_order_relaxed) == (u64{width} << 32 | height);
#ifdef RYGT_VR_DEV
    static std::mutex mutex;
    static std::vector<std::array<u32, 3>> told;
    {
        std::scoped_lock lock{mutex};
        const std::array<u32, 3> size{width, height, layers};
        if (std::ranges::find(told, size) == told.end()) {
            told.push_back(size);
            Log("pass of %ux%u, %u layers%s", width, height, layers, eyes ? ", an eye's size" : "");
        }
    }
#endif
    if (LargestRate() < 2 || !eyes || layers != 2 || !(depth || Dev("allrates"))) {
        return std::nullopt;
    }
    return vk::RenderingFragmentShadingRateAttachmentInfoKHR{
        .imageView = vk::ImageView{view},
        .imageLayout = vk::ImageLayout::eGeneral,
        .shadingRateAttachmentTexelSize = {Rates::kTile, Rates::kTile},
    };
}

float MonitorAspect() {
    return g_monitor_aspect.load(std::memory_order_relaxed);
}

bool Requested() {
    static const bool requested = [] {
        const char* env = std::getenv("SHADGT_VR");
        return env && env[0] == '1';
    }();
    return requested;
}

/// The game's shadow maps are square, too, and would pass for eye pictures of the same size (FocusNoteImage).
u32 BesideShadows(u32 side) {
    const char* const shadows = std::getenv("SHADGT_GT7_SHADOW_MAP_SIZE");
    return side == 1024 || (shadows && side == u32(std::atoi(shadows))) ? side + 16 : side;
}

/// The side of the game's square eye pictures. Its own are 1344x1512, 1.4 times PSVR's panel: coarse on
/// a headset with a wider view and a finer panel. Not to be asked before the headset was (ReadHeadset).
u32 EyePixels() {
    static const u32 pixels = [] {
        // FEAT-GT7-975 (SHADGT_VR_OUTER_PERCENT): of what the headset asks for; comes before SHADGT_VR_EYE_PIXELS.
        const char* const percent_env = std::getenv("SHADGT_VR_OUTER_PERCENT");
        if (const float percent = percent_env ? std::strtof(percent_env, nullptr) : 0.0f; percent > 0.0f) {
            return std::min(BesideShadows(std::clamp(u32(g_asked_height * std::min(percent, 400.0f) / 1600.0f + 0.5f) * 16, 960u, 3216u)), g_most_side);
        }
        const char* const env = std::getenv("SHADGT_VR_EYE_PIXELS");
        const int wanted = env ? std::atoi(env) : 0;
        if (wanted <= 0 && FocusWanted()) {
            // The sharp view needs a square one. Not finer than makes sense on a headset that asks for little.
            return std::min(BesideShadows(std::clamp(u32(g_asked_height * 0.6f / 16.0f + 0.5f) * 16, 960u, 2048u)), g_most_side);
        }
        return wanted <= 0 ? 0u : std::min(static_cast<u32>(std::clamp(wanted, 960, 4096)) & ~15u, g_most_side);
    }();
    return pixels;
}

/// FEAT-GT7-975 (SHADGT_VR_FOCUS_WIDTH, degrees): the side of the sharp view's picture for that width at SHADGT_VR_SHARP_DENSITY; 0 without it.
/// A headset's first start does not know its view's height yet and takes a usual one: that once the width is a little off.
u32 SharpPixels() {
    const char* const env = std::getenv("SHADGT_VR_FOCUS_WIDTH");
    const float degrees = env ? std::strtof(env, nullptr) : 0.0f;
    if (!(degrees > 0.0f)) {
        const char* const sharp = std::getenv("SHADGT_VR_SHARP_PIXELS");
        const int wanted = sharp ? std::atoi(sharp) : 0;
        return wanted <= 0 ? 0 : std::max(std::min({static_cast<u32>(std::clamp(wanted, 640, 4096)), g_most_side, u32(g_asked_height)}) & ~15u, 640u);
    }
    const float across = 2.0f * std::tan(std::clamp(degrees, 10.0f, 90.0f) * 0.5f / 57.29578f);
    const float pixels = across * g_asked_height / (g_view_height > 0 ? g_view_height : 2.3f) * SharpDensity();
    return std::clamp(u32(pixels / 16.0f + 0.5f) * 16, 640u, g_most_side);
}

/// The game makes its eye pictures (0x1783300) with 960x1080 times a scale, 1.4 unless its "vrscale"
/// argument says otherwise, and sizes everything else it draws a race with by them. Two constants of our
/// own, in the padding before that function, take the place of its 960 and 1080.
void SetEyeSize(u8* game) {
    static constexpr u64 kConstants = 0x17832f8, kWidth = 0x1783311, kHeight = 0x1783319;
    static constexpr std::array<u8, 8> padding{0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    static constexpr std::array<u8, 8> width{0xc5, 0xfa, 0x59, 0x0d, 0x9f, 0xc0, 0x7c, 0x02};
    static constexpr std::array<u8, 8> height{0xc5, 0xfa, 0x59, 0x05, 0x9b, 0xc0, 0x7c, 0x02};
    if (EyePixels() == 0 || !Matches(game, kConstants, padding, "the space for the eye size") ||
        !Matches(game, kWidth, width, "the eye width") ||
        !Matches(game, kHeight, height, "the eye height")) {
        return;
    }
    u8* const start = game + At(kConstants);
    constexpr size_t size = kHeight + 8 - kConstants;
    DWORD old = 0;
    if (!VirtualProtect(start, size, PAGE_EXECUTE_READWRITE, &old)) {
        Log("the game's code cannot be changed: its own eye size stays");
        return;
    }
    // All of a race's pictures lie in one block (0x27ba9e0): 176 MiB, 443 on a PS4 Pro. It is full at
    // about 2200x2200; past that the reflection map is missing and the game reads null.
    static constexpr u64 kProBlock = 0x27ba9f2, kBlock = 0x27baa03;
    static constexpr u32 kProBytes = 0x1bb00000, kBytes = 0x0b000000; // mov ecx, mov eax
    const u64 pixels = u64{EyePixels()} * EyePixels();
    if (pixels > 2048 * 2048) {
        DWORD was = 0;
        u8* const code = game + At(kProBlock);
        constexpr size_t length = kBlock + 5 - kProBlock;
        // MoreRaceRoom has already added to both for other pictures: that stays on top.
        u32 pro_now = 0, now = 0;
        std::memcpy(&pro_now, game + At(kProBlock) + 1, sizeof(pro_now));
        std::memcpy(&now, game + At(kBlock) + 1, sizeof(now));
        if (game[At(kProBlock)] != 0xb9 || game[At(kBlock)] != 0xb8 || pro_now < kProBytes || now < kBytes) {
            Log("the block of the race's pictures is not known: too small for these eye pictures");
        } else if (VirtualProtect(code, length, PAGE_EXECUTE_READWRITE, &was)) {
            const u64 eyes = (std::min<u64>(u64{kBytes} * pixels / (1344 * 1512), 0x7f000000) + 0x1fffff) & ~0x1fffffull;
            const u32 bytes = u32(std::min<u64>(eyes + (now - kBytes), 0x7fe00000));
            const u32 pro_bytes = u32(std::min<u64>(std::max<u64>(eyes, kProBytes) + (pro_now - kProBytes), 0x7fe00000));
            std::memcpy(game + At(kProBlock) + 1, &pro_bytes, sizeof(pro_bytes));
            std::memcpy(game + At(kBlock) + 1, &bytes, sizeof(bytes));
            VirtualProtect(code, length, was, &was);
            FlushInstructionCache(GetCurrentProcess(), code, length);
            Log("%u MiB for the race's pictures, on a Pro %u", bytes >> 20, pro_bytes >> 20);
        }
    }
    const float side = (static_cast<float>(EyePixels()) + 0.5f) / 1.4f; // the game cuts the fraction off
    const std::array<float, 2> constants{side, side};
    const s32 to_width = static_cast<s32>(kConstants) - static_cast<s32>(kWidth + 8);
    const s32 to_height = static_cast<s32>(kConstants + 4) - static_cast<s32>(kHeight + 8);
    std::memcpy(start, constants.data(), sizeof(constants));
    std::memcpy(game + At(kWidth) + 4, &to_width, sizeof(to_width));
    std::memcpy(game + At(kHeight) + 4, &to_height, sizeof(to_height));
    VirtualProtect(start, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), start, size);
    Log("eye pictures of %ux%u asked for", EyePixels(), EyePixels());
}

/// The reflection map's filter (0x27ea910) leaves when its source object is not there, but not when that
/// object has no data yet, as happened with eye pictures of 2304 and more (a read of null). Now it leaves
/// then too.
void SkipEmptyReflections(Native::NearCode& code, u8* game) {
    static constexpr u64 kTest = 0x27ea97e, kGoOn = 0x27ea98b, kLeave = 0x27ed94c;
    // mov rax, [rsi+0x58]; test rax, rax; je kLeave
    static constexpr std::array<u8, 13> test{0x48, 0x8b, 0x46, 0x58, 0x48, 0x85, 0xc0,
                                             0x0f, 0x84, 0xc1, 0x2f, 0x00, 0x00};
    if (!Matches(game, kTest, test, "the reflection filter's test")) {
        return;
    }
    u8* const cave = code.Alloc(32);
    u8* const at = game + At(kTest);
    DWORD old = 0;
    if (!cave || !VirtualProtect(at, test.size(), PAGE_EXECUTE_READWRITE, &old)) {
        return;
    }
    const auto jump = [](u8* from, const u8* to) {
        const s32 distance = static_cast<s32>(to - (from + 4));
        std::memcpy(from, &distance, sizeof(distance));
    };
    std::memcpy(cave, test.data(), test.size());
    jump(cave + 9, game + At(kLeave));
    // cmp qword ptr [rax+0xe8], 0; je kLeave; jmp kGoOn
    static constexpr std::array<u8, 10> data{0x48, 0x83, 0xb8, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x84};
    std::memcpy(cave + 13, data.data(), data.size());
    jump(cave + 23, game + At(kLeave));
    cave[27] = 0xe9;
    jump(cave + 28, game + At(kGoOn));
    at[0] = 0xe9;
    jump(at + 1, cave);
    VirtualProtect(at, test.size(), old, &old);
    FlushInstructionCache(GetCurrentProcess(), cave, 32);
    FlushInstructionCache(GetCurrentProcess(), at, test.size());
}

/// The interface inside the car is drawn with a view kept level with the world, while the scene's leans
/// with the car: on a banked turn it was rotated by the whole lean. It now takes the scene's view. The
/// view objects' byte +0x24 says which; both makers (the panels, the marks on cars) clear it.
void LeanInterface(u8* game) {
    // xor eax, eax; then al goes to the view object's +0x18 (written again later) and +0x24.
    static constexpr std::array<u8, 14> panels{0x31, 0xc0, 0x88, 0x85, 0xa8, 0xfe, 0xff,
                                               0xff, 0x88, 0x85, 0xb4, 0xfe, 0xff, 0xff};
    static constexpr std::array<u8, 8> marks{0x31, 0xc0, 0x88, 0x47, 0x18, 0x88, 0x47, 0x24};
    static constexpr u64 kPanels = 0x36dbed0, kMarks = 0x3709e6e;
    if (!Matches(game, kPanels, panels, "the panels' view") ||
        !Matches(game, kMarks, marks, "the marks' view")) {
        return;
    }
    for (const u64 address : {kPanels, kMarks}) {
        u8* const at = game + At(address);
        DWORD old = 0;
        if (VirtualProtect(at, 2, PAGE_EXECUTE_READWRITE, &old)) {
            at[0] = 0xb0, at[1] = 0x01; // mov al, 1
            VirtualProtect(at, 2, old, &old);
            FlushInstructionCache(GetCurrentProcess(), at, 2);
        }
    }
}

/// The race steps once per display refresh: 1/60 s of physics and one tick of its clock, whatever the
/// refresh rate. At the headset's rate a step is one refresh long. The clock's ticks stay 1/60 s
/// everywhere (lap times, rules, replays): the steps that would put it ahead give none. What moves by
/// the clock (the cars' places) reads it in milliseconds, so those also count the time since the tick.
using RaceSteps = void(PS4_SYSV_ABI*)(u8*, int);
RaceSteps g_race_steps{};
u32 g_race_rate = 60;                    // steps per second now
float g_step_seconds = 0.016683333f;     // the next step's length
u64* g_since_tick{};                     // in 1/3 ms, as the game's ticks * 50; next to its code
// mov dword ptr [reg + offset], 1.001f / 60: the same step for the race's other modules.
constexpr std::array<u64, 3> kStepConstants{0x1e9a637, 0x1edc112, 0x1eedf68};

/// GFX-GT7-795 (SHADGT_VR_EFFECTS_CLOCK=0: off): spray, smoke, dust, sparks and the drops on the windscreen take a picture for 1/60 s.
/// At 90 steps a second they ran 1.5 times too fast: short lives, long steps. Four places give them their time: the race's steps since the
/// last picture times 1.001/60 (0x1edc324), the refreshes times 1/60 or 1/120 (0x1ee764c), a fixed 1/60 (0x349ee9d) and a tenth of
/// the first. The tyres' effects also leave a picture's amount out below 0.3, 0.1, 0.01 and 0.001: these shrink with the step.
struct EffectsClock {
    double rates[2]{60.0, 120.0};
    float step = 0.016683333f, least = 0.3f, least_light = 0.1f, least_far = 0.01f, least_ground = 0.001f;
    float fixed = 1.0f / 60.0f;
};
EffectsClock* g_effects_clock{}; // near the game's code, which reads it
u32 g_effects_rate = 60;

void SetEffectsRate(u32 rate) {
    if (!g_effects_clock) return;
    g_effects_rate = rate;
    const float part = 60.0f / static_cast<float>(rate);
    *g_effects_clock = {.rates = {double(rate), 2.0 * rate}, .step = 0.016683333f * part, .least = 0.3f * part, .least_light = 0.1f * part,
                        .least_far = 0.01f * part, .least_ground = 0.001f * part, .fixed = 1.0f / static_cast<float>(rate)};
}

/// The clocks that count pictures: this one is as long as its steps, also where fewer than 90 are made.
void SetEffectsPicture(int steps) {
    if (!g_effects_clock || g_effects_rate == 60) return;
    const int count = std::clamp(steps, 1, 6);
    // FIX-GT7-901: in stereo the game counts one refresh a picture, however long that was. In the flat seconds before the start it counts the
    // two it waits for, so the steps must not count again: its smoke and spray ran twice too fast there.
    const int refreshes = InStereo() ? count : 1;
    g_effects_clock->rates[0] = double(g_effects_rate) / refreshes, g_effects_clock->rates[1] = 2.0 * g_effects_rate / refreshes;
    g_effects_clock->fixed = static_cast<float>(count) / static_cast<float>(g_effects_rate);
}

/// The refresh rate changed: the step's constants, and the number of refreshes in 1/60 s that most of
/// the game's effects and cameras divide theirs by.
void SetRaceRate(u32 rate) {
    g_race_rate = rate;
    g_step_seconds = 1.001f / rate;
    *g_since_tick = 0;
    for (const u64 at : kStepConstants) {
        DWORD old = 0;
        if (VirtualProtect(g_game + At(at), 4, PAGE_EXECUTE_READWRITE, &old)) {
            std::memcpy(g_game + At(at), &g_step_seconds, 4);
            VirtualProtect(g_game + At(at), 4, old, &old);
            FlushInstructionCache(GetCurrentProcess(), g_game + At(at), 4);
        }
    }
    // FIX-GT7-895: with it HeadsetUpdate sees to this number in every update, and has the pedals' table made anew.
    if (u8* const scale = *reinterpret_cast<u8**>(g_game + At(0x58faaf0)); scale && !Gt7RaceRate::HeadsetInstalled()) {
        *reinterpret_cast<float*>(scale + 0x20) = rate / 60.0f;
    }
    SetEffectsRate(Dev("fxfast") ? 60 : rate);
    Log("the race steps at %u Hz", rate);
}

#ifdef RYGT_VR_DEV
/// Word "autodrive": the game's own driver takes the player's car (0x1eab2b0, what its /race/auto_drive calls),
/// so that a test races among the other cars. Kind 0 is the player, 1 the computer.
std::atomic<bool> g_race_runs{false}; // its clock; before it, in the menu, a change of driver stops the start
bool g_drive_again = false; ///< DIAG-GT7-811: the player's car is another one now, the computer has to take it again
void AutoDrive(u8* race) {
    static int taken = -1, tries = 0;
    if (std::exchange(g_drive_again, false)) taken = -1, tries = 0;
    const bool want = Dev("autodrive");
    if (want == (taken >= 0) || (want && (!g_race_runs || ++tries % 45 != 1))) return;
    static constexpr std::array<u8, 17> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x48};
    static const bool known = Matches(g_game, 0x1eab2b0, entry, "the change of driver");
    u8* const entries = known ? *reinterpret_cast<u8**>(race + (Is173() ? 0x33b00 : 0x33608)) : nullptr;
    if (!entries) return;
    const auto change = reinterpret_cast<void(PS4_SYSV_ABI*)(u8*, int, int, bool)>(g_game + At(0x1eab2b0));
    if (!want) {
        change(race, taken, 0, false), taken = -1;
        return;
    }
    std::string kinds;
    int player = -1;
    for (int slot = 0; slot < 32; ++slot) {
        u8* const at = race + (Is173() ? 0x99f18 : 0x99cd8) + 0x20 * slot; // +4: its entry, +0x10: its object
        u8* const object = *reinterpret_cast<u8**>(at + 0x10);
        const int entry_index = *reinterpret_cast<s16*>(at + 4);
        if (!object || entry_index < 0 || entry_index >= 64) continue;
        const int kind = *reinterpret_cast<int*>(entries + 0x158 * entry_index + 0x2c);
        const auto ask = [&](int method) { return (*reinterpret_cast<bool(PS4_SYSV_ABI***)(u8*)>(object))[method / 8](object); };
        kinds += std::to_string(slot) + ":" + std::to_string(entry_index) + "=" + std::to_string(kind) +
                 (ask(0x88) ? "x" : "") + (ask(0x90) ? "+ " : "- ");
    }
    // The drivers themselves: which kind drives each slot now, and which it has.
    if (u8* const holder = *reinterpret_cast<u8**>(race + (Is173() ? 0x2560 : 0x2558))) {
        if (u8* const drivers = *reinterpret_cast<u8**>(holder + 0x90)) {
            for (int slot = 0; slot < 16; ++slot) {
                const int now = *reinterpret_cast<s8*>(drivers + 0x608 + slot);
                kinds += "| " + std::to_string(slot) + " now " + std::to_string(now) + " has ";
                for (int kind = 0; kind < 4; ++kind) {
                    kinds += *reinterpret_cast<u64*>(drivers + 8 + 0x20 * slot + 8 * kind) ? '1' : '0';
                }
                // Only the player's car has both its own driver and the computer's (kinds 0 and 1).
                if (now == 0 && *reinterpret_cast<u64*>(drivers + 8 + 0x20 * slot) &&
                    *reinterpret_cast<u64*>(drivers + 16 + 0x20 * slot)) {
                    player = slot;
                }
            }
        }
    }
    if (const char* const env = std::getenv("RYGT_VR_AUTODRIVE_SLOT")) player = std::atoi(env);
    // The menus' cars have none: no end to the tries (it once came before the race did).
    static int told = 0;
    if (player >= 0 || (kinds.find(" now 0") != std::string::npos && ++told < 20)) Log("drivers %s: the player's is %d", kinds.c_str(), player);
    if (player >= 0) change(race, taken = player, 1, false);
}
#endif

#ifdef RYGT_VR_DEV
/// DIAG-GT7-811 "cockpits": the player's car becomes the next one of a list, again and again in one race, by the game's own
/// steps of RequestChangePlayerCarOnly (0x36c7b20): the car leaves (the entry set's function at +0x2a0); the race mode's
/// callback (0x36c07d0) has the entry built anew (0x1aaa460, with the hook at 0x1aaaac6) and loaded.
/// SHADGT_COCKPIT_CARS=<file "code label">, _DONE=<file of codes>, _FAILED=<file of codes>, _MS (4000, the least time),
/// _MOST_MS (15000), _RETRY_S (240). Ends with "cockpits: all shown" or "cockpits: gives up": then the script ends the game.
void Cockpits(u8* race) {
    if (!Dev("cockpits")) return;
    static constexpr std::array<u8, 16> context_code{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x30, 0x4c};
    static constexpr std::array<u8, 16> leave_code{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x0f, 0xb6, 0x1e, 0x48, 0x83, 0xfb, 0x01, 0x77, 0x27};
    static constexpr std::array<u8, 16> retry_code{0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0xe8, 0x35, 0x9e, 0xff, 0xff, 0x48, 0x8b, 0x58, 0x28, 0x48};
    static constexpr std::array<u8, 16> done_code{0x83, 0xbf, 0xa4, 0x01, 0x00, 0x00, 0x03, 0x74, 0x01, 0xc3, 0x48, 0x8b, 0x47, 0x30, 0x48, 0x8b};
    static const bool known = Matches(g_game, 0x3943770, context_code, "the race's context") &&
                              Matches(g_game, 0x1a9a710, leave_code, "the car's leave") &&
                              Matches(g_game, 0x3949930, retry_code, "Retry") &&
                              Matches(g_game, 0x36c3420, done_code, "the car change's end");
    static bool over = false;
    if (!known || over) return;
    const auto number = [](const char* name, int other) { const char* const e = std::getenv(name); return e && *e ? std::atoi(e) : other; };
    static const u64 hold = u64(number("SHADGT_COCKPIT_MS", 4000)), most = u64(number("SHADGT_COCKPIT_MOST_MS", 15000));
    static const u64 retry_after = 1000 * u64(number("SHADGT_COCKPIT_RETRY_S", 240));
    static const char* const done_path = std::getenv("SHADGT_COCKPIT_DONE");
    static const char* const failed_path = std::getenv("SHADGT_COCKPIT_FAILED");
    const auto note = [](const char* path, s32 code) {
        if (std::FILE* const f = path ? std::fopen(path, "a") : nullptr) std::fprintf(f, "%d\n", code), std::fclose(f);
    };
    static std::vector<s32> left = [] {
        std::vector<s32> all, done;
        s32 code = 0;
        for (const char* const path : {done_path, failed_path}) {
            if (std::FILE* const f = path ? std::fopen(path, "r") : nullptr) {
                while (std::fscanf(f, "%d", &code) == 1) done.push_back(code);
                std::fclose(f);
            }
        }
        if (const char* const path = std::getenv("SHADGT_COCKPIT_CARS")) {
            if (std::FILE* const f = std::fopen(path, "r")) {
                while (std::fscanf(f, "%d %*s", &code) == 1) if (std::find(done.begin(), done.end(), code) == done.end()) all.push_back(code);
                std::fclose(f);
            }
        }
        Log("cockpits: %zu cars to show", all.size());
        return all;
    }();

    const auto at = [](u8* p, u64 where) { return p ? *reinterpret_cast<u8**>(p + where) : nullptr; };
    u8* const context = reinterpret_cast<u8*(PS4_SYSV_ABI*)()>(g_game + At(0x3943770))(); // as the game's own callers
    u8* const sequence = at(context, 0x28); // GTRaceApp::Sequence::Impl
    if (!sequence || at(at(sequence, 0xd8), 0) != race) return;
    u8* const mode = at(sequence, 0xc0); // GTRaceMode::OfflineMode::Impl
    u8* const entries = at(at(at(sequence, 0xa8), 0x18), 0); // GTRaceApp::EntrySet
    u8* const players = at(at(at(sequence, 0xa8), 0x90), 0); // +0x204: the first player's racer
    if (!mode || at(mode, 0) != g_game + At(0x550e308) || !entries || !players) return; // image offset 0x551e308
    auto& state = *reinterpret_cast<volatile int*>(mode + 0x1a4); // 3 a change runs, 4 the page before the race, 6 the race
    auto* const flags = reinterpret_cast<volatile u8*>(mode);
    const bool busy = reinterpret_cast<volatile u8*>(sequence)[0xa0] != 0;
    const u64 now = GetTickCount64();
    // The game's own wait for the car (session +0x18, +0xda) can be over before the loading has begun: that byte is still
    // set from the race's start and only cleared by the race's next update. So the racer itself is asked too.
    const auto car_there = [&] {
        u8* const session = at(race, Is173() ? 0x2560 : 0x2558);
        u8* const cars = at(at(session, 0x48), 0x19b8);
        u8* const loads = at(session, 0x18);
        const int id = *reinterpret_cast<int*>(players + 0x204);
        if (!cars || !loads || id < 0 || id >= 0x30) return false;
        u8* const racer = cars + 0x10 + 0xad0 * u64(id);
        return loads[0xda] != 0 && racer[0x10] != 0 && racer[0x2c] == 1 && racer[0x42a] != 0 && at(racer, 0x30) != nullptr;
    };

    enum { Wait, Changing, Showing };
    static int step = Wait, shown = 0;
    static s32 car = 0;
    static bool begun = false;                               // the first race ran
    static u64 since = 0, waits = 0, there = 0, quiet = 0, race_from = 0;
    const auto give_up = [&](const char* why) {
        Log("cockpits: gives up at car %d, %d shown: %s; state %d busy %d step %p", car, shown, why, int(state), int(busy),
            static_cast<void*>(at(sequence, 0x88)));
        if (car) note(failed_path, car);
        over = true;
    };
    switch (step) {
    case Wait: // the race runs for 3 s first
        if (!g_race_runs || state != 6 || busy || !car_there()) {
            since = now;
            if (!waits) waits = now;
            if (begun && now - waits > 60000) give_up("no race");
            return;
        }
        if (now - since < 3000) return;
        if (begun) g_drive_again = true;
        begun = true, race_from = now, step = Showing, since = now - most; // the race's first car has been shown
        return;
    case Changing:
        if (now - since > 30000) return give_up("the car did not come");
        if (busy || state == 3 || !car_there()) { there = 0; return; }
        if (!there) there = now;
        if (now - there < 300) return;
        state = 6; // the game may have set 4 (the page before the race); it was a race: Pause and Retry ask for that
        g_drive_again = true;
        Log("cockpits: car %d ready after %llu ms", car, static_cast<unsigned long long>(now - since));
        step = Showing, since = now, quiet = 0;
        return;
    case Showing: {
        // At least `hold`, then until no program has been built for 0.7 s (a new car's 100-200 take 3-10 s).
        if (::Vulkan::ShaderWork::building.load(std::memory_order_relaxed) != 0) quiet = 0;
        else if (!quiet) quiet = now;
        const u64 time = now - since;
        if (time < hold || (time < most && (!quiet || now - quiet < 700))) return;
        if (car) note(done_path, car), car = 0, ++shown;
        if (state != 6 || busy) { since = waits = now, step = Wait; return; } // the race ended by itself
        if (left.empty()) {
            Log("cockpits: all shown (%d)", shown);
            over = true;
            return;
        }
        if (now - race_from > retry_after) { // before the race is over: the game's own Retry
            const bool ok = reinterpret_cast<bool(PS4_SYSV_ABI*)(u8*)>(g_game + At(0x3949930))(context + 0x28);
            Log("cockpits: retry %d", int(ok));
            if (!ok) return give_up("no retry");
            step = Wait, since = waits = now;
            return;
        }
        u8* const leave = at(entries, 0x2a0); // a std::function<bool(u8)>'s object; its call is the third of its table
        if (!leave || !entries[0x3b8]) return give_up("no function to leave");
        const u8 player = 0;
        car = left.front(), left.erase(left.begin());
        Vulkan::RytyGt7SetPlayerCar(car); // before the entry is built
        // First what the callback asks for, then the leave: with another thread the callback could come before it, find
        // state 6, and the player would be gone for good. The mode's "a racer has ended" (0x36c1e70) also skips state 3.
        flags[0x1b5] = 0; // the first player
        flags[0x1b4] = 1; // only the player's car
        state = 3;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!(*reinterpret_cast<bool(PS4_SYSV_ABI***)(void*, const u8*)>(leave))[2](leave, &player)) {
            state = 6, flags[0x1b4] = 0, flags[0x1b5] = 0xff;
            return give_up("the leave was refused");
        }
        step = Changing, since = now, there = 0;
        return;
    }
    }
}

/// DIAG-GT7-809: a line when the player's car starts another lap. The game's lap record of a car (0x1f2b780): +0x74 its lap,
/// 0 before the line; +0x60 the metres along it.
void NoteLap(u8* race) {
    static int last = 0;
    const auto at = [](u8* p, u64 where) { return p ? *reinterpret_cast<u8**>(p + where) : nullptr; };
    u8* const session = at(race, Is173() ? 0x2560 : 0x2558);
    u8* const cars = at(at(session, 0x48), 0x19b8);
    u8* const players = at(at(session, 0x540), 0x310);
    if (!cars || !players) return;
    const u64 mask = *reinterpret_cast<u64*>(players + 0xc8);
    if (!mask || std::countr_zero(mask) >= 32) return;
    const int lap = *reinterpret_cast<int*>(cars + 0x10 + 0xad0 * std::countr_zero(mask) + 0x74);
    if (lap == last || lap < 0 || lap > 1000) return;
    Log("the player's lap: %d", last = lap);
}

/// FIX-GT7-895 (RYGT_TEST_STEP_COUNTS=1): once a second, how often the counters of the slipstream and of light damage went on, for
/// the car where they did most: with each of 90 steps, or with each of 60 ticks (SHADGT_VR_RACE_PHYSICS). In a car's state: +0xf8a
/// steps to the next point of its path, +0xf89 that point's number (it goes on where the steps are one), +0x113e five timers.
u8* g_counted_race = nullptr; // of the update that runs
void CountSteps(int ticks) {
    static const bool on = [] {
        const char* const env = std::getenv("RYGT_TEST_STEP_COUNTS");
        return env && env[0] == '1';
    }();
    if (!on || !g_counted_race) return;
    struct Car {
        const u8* state = nullptr;
        std::array<u8, 2> path{};
        std::array<u16, 5> damage{};
        u32 path_went = 0;
        std::array<u32, 5> damage_went{};
    };
    static std::array<Car, 64> cars;
    static u32 steps = 0, ticked = 0;
    static auto from = std::chrono::steady_clock::now();
    const auto at = [](const u8* p, u64 where) { return p ? *reinterpret_cast<u8* const*>(p + where) : nullptr; };
    const bool newer = Is173();
    const u8* const control = at(g_counted_race, newer ? 0x2568 : 0x2560); // GTVehicle::CarControl, as in gt7_race_rate.inl
    if (!control || at(control, 0) != g_game + (newer ? 0x5838790 : 0x543dc70)) return;
    const u8* const list = at(at(control, 0x1c8), 8);
    const u8* const first = at(list, 0);
    const s32 count = first ? std::clamp(*reinterpret_cast<const s32*>(list + 8), 0, s32(cars.size())) : 0;
    for (s32 n = 0; n < count; ++n) {
        const u8* const state = at(first + u64(n) * (newer ? 0x4f70 : 0x4f60), newer ? 0x4b98 : 0x4b88);
        Car& car = cars[n];
        if (!state) {
            car.state = nullptr;
            continue;
        }
        const Car before = car;
        std::memcpy(car.path.data(), state + (newer ? 0xf89 : 0xf85), sizeof(car.path));
        std::memcpy(car.damage.data(), state + (newer ? 0x113e : 0x113a), sizeof(car.damage));
        if (std::exchange(car.state, state) != state) continue; // another car: nothing to compare with
        car.path_went += car.path != before.path;
        for (size_t i = 0; i < car.damage.size(); ++i) car.damage_went[i] += u16(before.damage[i] - car.damage[i]) == 1;
    }
    ++steps, ticked += u32(std::max(ticks, 0));
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - from).count();
    if (seconds < 1.0) return;
    u32 path = 0, damage = 0, hurt = 0;
    for (Car& car : cars) {
        const u32 most = std::ranges::max(car.damage_went);
        path = std::max(path, car.path_went), damage = std::max(damage, most), hurt += most != 0;
        car.path_went = 0, car.damage_went = {};
    }
    // After a pause the second is longer: nothing was counted in it.
    if (seconds < 2.0) {
        Log("step counts: %.1f steps, %.1f ticks a second; slipstream %.1f, damage %.1f (%u cars with some)", steps / seconds,
            ticked / seconds, path / seconds, damage / seconds, hurt);
    }
    steps = ticked = 0, from = now;
}
#endif

/// 0x1ee71c0 sets up a frame's steps: their length (+0x10) and number.
/// How many cars are in the list that the picture's tick goes through (0x1d03fc0 to 0x1d04099 of 1.73); every read may fail.
void CountCars(const u8* race) {
    const auto read = [](u64 at, auto& to) { return at >= 0x10000 && Native::CopyPageWithoutFault(&to, reinterpret_cast<const void*>(at), sizeof(to)); };
    u64 scene = 0, list = 0;
    s32 which = -1;
    std::array<u64, 2> ends{};
    const bool good = read(reinterpret_cast<u64>(race) + 0x9c5e8, scene) && read(scene + 0x180e0, list) && read(list + 0x118, which) && which >= 0 && which <= 2 &&
                      read(list + 0xb8 + u64(which) * 0x20, ends) && ends[1] >= ends[0] && ends[1] - ends[0] <= 64 * 0x18;
    Load::g_cars.store(good ? int((ends[1] - ends[0]) / 0x18) : -1, std::memory_order_relaxed);
}

void PS4_SYSV_ABI RaceStepsHook(u8* race, int steps) {
#ifdef RYGT_VR_DEV
    // DIAG-GT7-809 "carsweep" (collecting shaders): the race three times faster (SHADGT_SWEEP_SPEED), so a run sees the
    // whole lap, after 12 s at its own speed: at the start the whole field is near. Not more than four pictures' worth of
    // steps at once: the game takes any number, but a slow picture must not make the next one slower.
    const int real_steps = steps; // the headset's pictures go by these
    static const int sweep_speed = [] {
        const char* const env = std::getenv("SHADGT_SWEEP_SPEED");
        return env && *env ? std::clamp(std::atoi(env), 1, 20) : 3;
    }();
    static u64 sweep_since = 0;
    if (!g_race_runs) sweep_since = 0;
    else if (sweep_since == 0) sweep_since = GetTickCount64();
    if (g_race_runs && steps > 0 && GetTickCount64() - sweep_since > 12000 && Dev("carsweep"))
        steps = std::max(steps, std::min(steps, 4) * sweep_speed);
    if (g_race_runs) NoteLap(race);
#else
    const int real_steps = steps;
#endif
    HudSteady::NoteStep(race); // FIX-GT7-874
    if (static u32 count = 0; Is173() && ++count % 450 == 0) CountCars(race); // DIAG-GT7-959
    Pace::NoteStep(g_steps_taken.load(std::memory_order_relaxed) + u64(std::max(real_steps, 0))); // DIAG-GT7-877
#ifdef RYGT_VR_DEV
    HudLog::NoteTotal(g_steps_taken.load(std::memory_order_relaxed) + u64(std::max(real_steps, 0)));
    Even::Step(race, steps, g_game); // DIAG-GT7-958
#endif
    g_race_steps(race, steps);
#ifdef RYGT_VR_DEV
    if (static bool fast = false; g_effects_clock && Dev("fxfast") != fast) { // the effects as before, for a comparison within a run
        fast = !fast, SetEffectsRate(fast ? 60 : g_race_rate);
        Log("effects' clock: %s", fast ? "a picture is 1/60 s" : "real");
    }
#endif
#ifdef RYGT_VR_DEV
    AutoDrive(race);
    Cockpits(race);
    if (g_race_runs) g_run_steps += u64(std::max(steps, 0));
#endif
#ifdef RYGT_VR_DEV
    for (int i = 1; i <= std::min(real_steps, 8); ++i) g_step_at[(g_steps_taken.load(std::memory_order_relaxed) + u64(i)) % g_step_at.size()].store(StageNow(), std::memory_order_relaxed);
#endif
    g_steps_taken.fetch_add(u64(std::max(real_steps, 0)), std::memory_order_relaxed);
    const u32 wanted = RaceRefreshRate();
    if ((wanted ? wanted : 60) != g_race_rate) {
        SetRaceRate(wanted ? wanted : 60);
    }
    Gt7RaceRate::HeadsetUpdate(race, g_race_rate); // FIX-GT7-895
#ifdef RYGT_VR_DEV
    g_counted_race = race;
#endif
    if (g_race_rate != 60) {
        *reinterpret_cast<float*>(*reinterpret_cast<u8**>(race + (Is173() ? 0x2e8d8 : 0x2e8b8)) + 0x10) = g_step_seconds;
    }
}

/// The clock ticks the step that ends now gives (the game: +0x7e4, always 1). +0x7e1: the race runs.
int PS4_SYSV_ABI RaceTicks(u8* session) {
#ifdef RYGT_VR_DEV
    g_race_runs = session[0x7e1] != 0;
#endif
    if (g_race_rate == 60) {
#ifdef RYGT_VR_DEV
        CountSteps(*reinterpret_cast<int*>(session + 0x7e4));
#endif
        return *reinterpret_cast<int*>(session + 0x7e4);
    }
    static u32 since = 0, rest = 0; // the time since the last tick, in 1/(60 * rate) s
    since = since % g_race_rate + 60;
    const int ticks = since >= g_race_rate ? 1 : 0;
    since -= ticks * g_race_rate;
#ifdef RYGT_VR_DEV
    CountSteps(ticks);
#endif
    // FIX-GT7-895: whether the next step gives a tick. The game asks for the ticks near the end of a step: what counts in it (the
    // referee, contacts, damage) came before, so it has to know now. That holds with several steps in an update too.
    Gt7RaceRate::HeadsetStep(since + 60 >= g_race_rate, since + 60 > g_race_rate, ticks != 0, since / 60.0f);
    if (session[0x7e1]) {
        *g_since_tick = since * 50 / g_race_rate;
    }
    // The game also counts time in whole 1/3000 s: lengths that leave nothing out.
    rest = rest % g_race_rate + 3000;
    g_step_seconds = rest / g_race_rate * (1.001f / 3000);
    *reinterpret_cast<float*>(*reinterpret_cast<u8**>(session + 0x1228) + 0x10) = g_step_seconds;
    return ticks;
}

void HookRaceSteps(Native::NearCode& code, u8* exe_base, u8* game) {
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                              0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 4> step{0x7c, 0xab, 0x88, 0x3c};
    // movsxd r14, dword ptr [rax+0x7e4]
    static constexpr u64 kTicks = 0x1f1fea2;
    static constexpr std::array<u8, 7> ticks{0x4c, 0x63, 0xb0, 0xe4, 0x07, 0x00, 0x00};
    // imul rax, qword ptr [rax+0x7c8], 50 (then / 3): the clock in milliseconds. +0x7d0 also counts
    // before the start.
    static constexpr std::array<u8, 8> race_ms{0x48, 0x6b, 0x80, 0xc8, 0x07, 0x00, 0x00, 0x32};
    static constexpr std::array<u8, 8> session_ms{0x48, 0x6b, 0x80, 0xd0, 0x07, 0x00, 0x00, 0x32};
    static constexpr std::array<u64, 11> kClocks{0x1f1d43b, 0x1f19d05, 0x1f1d407, 0x1f2dc79,
                                                 0x1f2df6c, 0x1f36230, 0x1f3657d, 0x1f3b19d,
                                                 0x1f9be62, 0x1f9c1e9, 0x2440eae};
    bool known = Matches(game, 0x1ee71c0, entry, "the race's step") &&
                 Matches(game, kTicks, ticks, "the race's clock");
    for (const u64 at : kStepConstants) {
        known = known && Matches(game, at, step, "the race's step");
    }
    for (const u64 at : kClocks) {
        known = known && Matches(game, at, at == kClocks[0] ? session_ms : race_ms, "the race's clock");
    }
    u8* const cave = known ? code.Alloc(128) : nullptr;
    if (!cave) {
        return;
    }
    // At 0 the time since the tick; at 8 and 32 the two clocks, at 64 the ticks.
    g_since_tick = reinterpret_cast<u64*>(cave);
    const auto clock = [&](u8* at, const std::array<u8, 8>& multiply) {
        // imul rax, qword ptr [rax+clock], 50; add rax, qword ptr [rip+cave]; ret
        std::memcpy(at, multiply.data(), multiply.size());
        at[8] = 0x48, at[9] = 0x03, at[10] = 0x05;
        const s32 back = s32(cave - (at + 15));
        std::memcpy(at + 11, &back, 4);
        at[15] = 0xc3;
    };
    clock(cave + 8, session_ms);
    clock(cave + 32, race_ms);
    // push rax, rdi, rsi, rdx, rcx; mov rdi, rax; mov rax, RaceTicks; call rax; movsxd r14, eax; pop; ret
    static constexpr std::array<u8, 10> before{0x50, 0x57, 0x56, 0x52, 0x51, 0x48, 0x89, 0xc7, 0x48, 0xb8};
    static constexpr std::array<u8, 11> after{0xff, 0xd0, 0x4c, 0x63, 0xf0, 0x59,
                                              0x5a, 0x5e, 0x5f, 0x58, 0xc3};
    const auto give = &RaceTicks;
    std::memcpy(cave + 64, before.data(), before.size());
    std::memcpy(cave + 74, &give, 8);
    std::memcpy(cave + 82, after.data(), after.size());
    FlushInstructionCache(GetCurrentProcess(), cave, 128);

    g_race_steps = reinterpret_cast<RaceSteps>(Hook(
        code, exe_base, 0x1ee71c0, entry, reinterpret_cast<void*>(&RaceStepsHook), "GT7 race step"));
    if (!g_race_steps) {
        return;
    }
    const auto call = [&](u64 where, size_t size, const u8* to) {
        u8* const at = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(at, size, PAGE_EXECUTE_READWRITE, &old)) {
            return;
        }
        const s32 distance = s32(to - (at + 5));
        at[0] = 0xe8;
        std::memcpy(at + 1, &distance, 4);
        std::memset(at + 5, 0x90, size - 5);
        VirtualProtect(at, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), at, size);
    };
    call(kTicks, ticks.size(), cave + 64);
    for (const u64 at : kClocks) {
        call(at, race_ms.size(), at == kClocks[0] ? cave + 8 : cave + 32);
    }
}

// FEAT-GT7-1195: at half the headset's rate the game draws every second of its updates only, as it does for its own cameras of 30 pictures a second.
// Each update makes one step of the race and a packet for the render thread, and that leaves out what comes less than the packet's number at +0x30
// after the last one drawn. So the race and the wheel keep their steps, each picture is two steps on, and nothing queues up. Holding the flips back
// instead filled the queue before them (92 ms from a step to the headset, not 35), with steps of 1 and 3.
using MailboxPut = void(PS4_SYSV_ABI*)(u8*, u8**); // (mailbox, packet)
MailboxPut g_mailbox_put{};

void PS4_SYSV_ABI MailboxPutHook(u8* mailbox, u8** packet) {
    if (s32& least = *reinterpret_cast<s32*>(*packet + 0x30); least == 1 && EverySecond()) least = 2;
    g_mailbox_put(mailbox, packet);
}

/// The call in the update loop goes to the hook. Where the code is another one, SHADGT_VR_FILL=3 blends at the full rate, as 2.
void HookUpdateLoop(Native::NearCode& code, u8* game) {
    const bool newer = Is173();
    const u64 where = newer ? 0x316f015 : 0x304ea97, target = newer ? 0x316f540 : 0x304f030;
    u8* const at = game + where;
    s32 distance = 0;
    std::memcpy(&distance, at + 1, 4);
    if (at[0] != 0xe8 || where + 5 + s64(distance) != target) {
        Log("FEAT-GT7-1195: the game's update loop is not the known one: no half rate");
        return;
    }
    u8* const stub = code.Alloc(16);
    DWORD old = 0;
    if (!stub || !VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old)) return;
    g_mailbox_put = reinterpret_cast<MailboxPut>(game + target);
    const auto hook = &MailboxPutHook; // mov rax, hook; jmp rax
    stub[0] = 0x48, stub[1] = 0xb8, stub[10] = 0xff, stub[11] = 0xe0;
    std::memcpy(stub + 2, &hook, 8);
    FlushInstructionCache(GetCurrentProcess(), stub, 12);
    distance = s32(stub - (at + 5));
    std::memcpy(at + 1, &distance, 4);
    VirtualProtect(at, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 5);
    g_half_rate_possible = true;
}

#ifdef RYGT_VR_DEV
// DIAG-GT7-461: logs every path the game asks its data volume (PDISTD::FileSystemMPH) for.
// The index's hash (IndexerMPH, 0x31849d0: `u32 (this, const char* key)`) sees every volume path;
// the volume's `bool lookup(this, path)` (0x317ff60) and `stat(out, this, path)` (0x3180180) are
// hooked too, for the answer and the volume object. SHADGT_MPH_LOG=<file> gets one line a call:
// "key <path>", "lookup <0|1> <path>", "stat <path>". SHADGT_MPH_PROBE=<file> names more paths, one
// a line, asked through the lookup once the volume object is known; their answers are logged as
// "probe <0|1> <path>". Diagnostics builds only.
using MphLookup = bool(PS4_SYSV_ABI*)(u8*, const char*);
using MphStat = u64(PS4_SYSV_ABI*)(u8*, u8*, const char*, u64, u64, u64);
using MphIndex = u32(PS4_SYSV_ABI*)(u8*, const char*);
MphLookup g_mph_lookup{};
MphStat g_mph_stat{};
MphIndex g_mph_index{};
std::recursive_mutex g_mph_lock; // the probes go through the hooked lookup, which hashes again
std::FILE* g_mph_log{};
u8* g_mph_volume{};
bool g_mph_probed = false;
u8* g_mph_game{};
u32 g_mph_keys = 0;
bool MphReadable(const void* at, size_t size) {
    MEMORY_BASIC_INFORMATION info{};
    return at && VirtualQuery(at, &info, sizeof info) && info.State == MEM_COMMIT &&
           !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
           static_cast<const u8*>(at) + size <= static_cast<const u8*>(info.BaseAddress) + info.RegionSize;
}
/// The volume object (PDISTD::FileSystemMPH, vtable 0x54dcd50, its indexer at +0x58): looked for
/// behind the file manager's device list (the singleton at 0x67f3980, the list at +0x20).
u8* MphFindVolume(const u8* indexer) {
    u8* const vtable = g_mph_game + At(0x54dcd50);
    const auto is_volume = [&](u8* at) {
        return MphReadable(at, 0x70) && *reinterpret_cast<u8**>(at) == vtable &&
               *reinterpret_cast<const u8**>(at + 0x58) == indexer;
    };
    u8* const manager = g_mph_game + At(0x67f3980);
    if (!MphReadable(manager, 0x40)) {
        return nullptr;
    }
    std::fprintf(g_mph_log, "# manager words:");
    for (int i = 0; i < 8; ++i) {
        std::fprintf(g_mph_log, " %#llx", (unsigned long long)reinterpret_cast<u64*>(manager)[i]);
    }
    std::fprintf(g_mph_log, "\n");
    std::vector<u8*> seen;
    std::vector<u8*> todo;
    for (int i = 2; i < 8; ++i) {
        todo.push_back(reinterpret_cast<u8**>(manager)[i]);
    }
    for (size_t n = 0; n < todo.size() && seen.size() < 400; ++n) {
        u8* const at = todo[n];
        if (!MphReadable(at, 0x100) || std::find(seen.begin(), seen.end(), at) != seen.end()) {
            continue;
        }
        seen.push_back(at);
        if (is_volume(at)) {
            return at;
        }
        for (int i = 0; i < 32; ++i) { // the words of a node or an array of pointers
            todo.push_back(reinterpret_cast<u8**>(at)[i]);
        }
    }
    return nullptr;
}
void MphProbes() { // under g_mph_lock, once the volume is known
    if (g_mph_probed || !g_mph_volume || !g_mph_lookup) {
        return;
    }
    g_mph_probed = true;
    std::fprintf(g_mph_log, "# volume object %p\n", static_cast<void*>(g_mph_volume));
    const char* const probes = std::getenv("SHADGT_MPH_PROBE");
    if (!probes || !*probes) {
        return;
    }
    if (std::FILE* const list = std::fopen(probes, "r")) {
        char line[512];
        while (std::fgets(line, sizeof line, list)) {
            line[std::strcspn(line, "\r\n")] = 0;
            if (line[0]) {
                std::fprintf(g_mph_log, "probe %d %s\n", g_mph_lookup(g_mph_volume, line) ? 1 : 0, line);
            }
        }
        std::fclose(list);
    }
}
bool PS4_SYSV_ABI MphLookupHook(u8* volume, const char* path) {
    const bool found = g_mph_lookup(volume, path);
    std::scoped_lock lock{g_mph_lock};
    g_mph_volume = volume;
    std::fprintf(g_mph_log, "lookup %d %s\n", found ? 1 : 0, path ? path : "(null)");
    MphProbes();
    std::fflush(g_mph_log);
    return found;
}
u64 PS4_SYSV_ABI MphStatHook(u8* out, u8* volume, const char* path, u64 a, u64 b, u64 c) {
    {
        std::scoped_lock lock{g_mph_lock};
        g_mph_volume = volume;
        std::fprintf(g_mph_log, "stat %s\n", path ? path : "(null)");
        MphProbes();
        std::fflush(g_mph_log);
    }
    return g_mph_stat(out, volume, path, a, b, c);
}
u32 PS4_SYSV_ABI MphIndexHook(u8* indexer, const char* key) {
    {
        std::scoped_lock lock{g_mph_lock};
        std::fprintf(g_mph_log, "key %s\n", key ? key : "(null)");
        if (++g_mph_keys == 50 && !g_mph_volume) {
            g_mph_volume = MphFindVolume(indexer);
            std::fprintf(g_mph_log, "# volume %s\n", g_mph_volume ? "found" : "not found behind the manager");
            MphProbes();
        }
        std::fflush(g_mph_log);
    }
    return g_mph_index(indexer, key);
}
void MphLookupLog(Native::NearCode& code, u8* exe_base) {
    const char* const path = std::getenv("SHADGT_MPH_LOG");
    if (!path || !*path) {
        return;
    }
    // push rbp; mov rbp, rsp; push r15; push r14; push rbx; sub rsp, 0x128
    static constexpr std::array<u8, 16> lookup{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,
                                               0x53, 0x48, 0x81, 0xec, 0x28, 0x01, 0x00, 0x00};
    // push rbp; mov rbp, rsp; push r15; push r14; push r13; push r12; push rbx
    static constexpr std::array<u8, 13> pushes{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                               0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    g_mph_game = exe_base + Native::kEbootToExe;
    g_mph_log = std::fopen(path, "w");
    if (!g_mph_log) {
        Log("DIAG-GT7-461: cannot write %s", path);
        return;
    }
    g_mph_index = reinterpret_cast<MphIndex>(Hook(
        code, exe_base, 0x31849d0, pushes, reinterpret_cast<void*>(&MphIndexHook), "GT7 volume index"));
    g_mph_stat = reinterpret_cast<MphStat>(Hook(
        code, exe_base, 0x3180180, pushes, reinterpret_cast<void*>(&MphStatHook), "GT7 volume stat"));
    g_mph_lookup = reinterpret_cast<MphLookup>(Hook(
        code, exe_base, 0x317ff60, lookup, reinterpret_cast<void*>(&MphLookupHook), "GT7 volume lookup"));
    Log("DIAG-GT7-461: volume paths to %s (index %d, stat %d, lookup %d)", path, g_mph_index != nullptr,
        g_mph_stat != nullptr, g_mph_lookup != nullptr);
}

/// Logs the large pictures the game makes and every one it could not (0x178df80).
using MakeTarget = bool(PS4_SYSV_ABI*)(u64*, u32, u32, u32, u32, u32, u32, u32, u32);
MakeTarget g_make_target{};
bool PS4_SYSV_ABI MakeTargetHook(u64* out, u32 width, u32 height, u32 format, u32 a4, u32 a5, u32 a6,
                                 u32 a7, u32 a8) {
    const bool made = g_make_target(out, width, height, format, a4, a5, a6, a7, a8);
    static std::atomic<u32> small{};
    if (((width == 480 && height == 640) || (width == 320 && height == 426) || (width == 240 && height == 320) || (width == 160 && height == 213) || (width == 512 && height == 256)) && small.fetch_add(1) < 60) {
        std::string from; // DIAG-GT7-800: who asks for the small picture of spray: what looks like a return address on the stack
        const u64* const stack = static_cast<const u64*>(__builtin_frame_address(0));
        for (u32 i = 0, found = 0; i < 700 && found < 14; ++i) {
            const u8* const at = reinterpret_cast<const u8*>(stack[i]);
            if (at < g_game + 0x400000 || at >= g_game + 0x3d00000 || (at[-5] != 0xe8 && at[-2] != 0xff && at[-3] != 0xff && at[-6] != 0xff)) continue;
            char text[24];
            std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(at - g_game));
            from += text, ++found;
        }
        Log("small target %ux%u format %#x, %u %u %#x %#x %u from%s", width, height, format, a4, a5, a6, a7, a8, from.c_str());
    }
    static std::atomic<u32> logged{};
    if ((!made || width >= 1000) && logged.fetch_add(1) < 600) {
        Log("target %ux%u format %#x, %u %u %#x %#x %u: %s, from %#llx", width, height, format, a4, a5, a6,
            a7, a8, made ? "made" : "REFUSED",
            static_cast<unsigned long long>(static_cast<u8*>(__builtin_return_address(0)) - g_game));
    }
    return made;
}
#endif

#ifdef RYGT_VR_DEV
#endif

#ifdef RYGT_VR_DEV
void StartWatch(u8* game); // ryty_vr_watch.cpp
#endif
/// The mirrors take their detail from the eyes' own settings (0x1c34f20). Word 0: detail of the mirrors
/// (below 1 is coarser), 1: of the reflection cube, 2: distance of the mirrors, 3: of the cube. At 16: the settings.
float* g_side_views{};
#ifdef RYGT_VR_DEV
float* g_eye_lod{};
float* g_car_lod{};
#endif
#if defined(RYGT_VR_DEV) || defined(RYGT_PGO_TRAIN)
/// SHADGT_VR_DEV_ALL_TRACKS=1: every place and event of the world map is open, to test on them.
void OpenTracks(u8* game) {
    if (!std::getenv("SHADGT_VR_DEV_ALL_TRACKS")) return;
    static constexpr std::array<u8, 4> entry{0x55, 0x48, 0x89, 0xe5};
    static constexpr std::array<u8, 3> yes{0xb0, 0x01, 0xc3}; // mov al, 1; ret
    for (const u64 where : {0x172f5c0ull, 0x172f770ull, 0x3a0a450ull}) { // place, kind of event, event
        DWORD old = 0;
        if (!Matches(game, where, entry, "an open track") ||
            !VirtualProtect(game + At(where), yes.size(), PAGE_EXECUTE_READWRITE, &old)) continue;
        std::memcpy(game + At(where), yes.data(), yes.size());
        VirtualProtect(game + At(where), yes.size(), old, &old);
        FlushInstructionCache(GetCurrentProcess(), game + At(where), yes.size());
    }
}
#endif

/// GFX-GT7-380 (SHADGT_VR_CAR_LOD): how far away cars keep their finer models, a factor. The game divides its
/// distances by 3.4 for the headset (lodVR.discreteBase; 1 on a screen, 1.5 on a PS4 Pro in VR). 0x2570890 picks a
/// car's level, 0x25755ab does the same sums for many cars; both start from the view's number at +0x34.
/// GFX-GT7-431: only for the eyes, whose views LeanSideViews marks by that number's lowest bit. Mirrors and the
/// cars' reflections, too small and blurred to show it, keep the game's models.
/// FEAT-GT7-899: 3.4 unless set (as far as on a screen); the launcher's Graphics page has a slider for it.
float CarDetail() {
    const char* const env = std::getenv("SHADGT_VR_CAR_LOD");
    return env && *env ? std::clamp(std::strtof(env, nullptr), 0.5f, 10.0f) : 3.4f;
}
void FinerCars(Native::NearCode& code, u8* game) {
    const float factor = CarDetail();
#ifndef RYGT_VR_DEV
    if (factor == 1.0f) return;
#endif
    static constexpr std::array<u8, 5> one{0xc5, 0xfa, 0x10, 0x42, 0x34};        // vmovss xmm0, [rdx+0x34]
    static constexpr std::array<u8, 6> many{0xc4, 0xc1, 0x7a, 0x10, 0x40, 0x34}; // vmovss xmm0, [r8+0x34]
    if (!Matches(game, 0x25708e0, one, "a car's detail") || !Matches(game, 0x25755ab, many, "the cars' detail")) return;
    u8* const cave = code.Alloc(128);
    if (!cave) return;
    const std::array<float, 2> factors{factor, 1.0f}; // the eyes, other views
    std::memcpy(cave, factors.data(), sizeof(factors));
#ifdef RYGT_VR_DEV
    g_car_lod = reinterpret_cast<float*>(cave);
#endif
    const auto make = [&](u8* at, std::span<const u8> was, std::initializer_list<u8> marked) {
        const auto times = [&](const u8* by) { // vmulss xmm0, xmm0, [by]; ret
            static constexpr u8 mul[4]{0xc5, 0xfa, 0x59, 0x05};
            const s32 d = s32(by - (at + 8));
            std::memcpy(at, mul, 4), std::memcpy(at + 4, &d, 4);
            at[8] = 0xc3, at += 9;
        };
        std::memcpy(at, was.data(), was.size()), at += was.size();
        for (const u8 b : marked) *at++ = b; // test byte [the number], 1
        *at++ = 0x74, *at++ = 9;             // jz to the second
        times(cave), times(cave + 4);
    };
    make(cave + 16, one, {0xf6, 0x42, 0x34, 0x01});
    make(cave + 64, many, {0x41, 0xf6, 0x40, 0x34, 0x01});
    FlushInstructionCache(GetCurrentProcess(), cave, 128);
    const auto patch = [&](u64 where, size_t size, const u8* to) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        const s32 d = s32(to - (p + 5));
        p[0] = 0xe8, std::memcpy(p + 1, &d, 4), std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old), FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    patch(0x25708e0, one.size(), cave + 16);
    patch(0x25755ab, many.size(), cave + 64);
}
void LeanSideViews(Native::NearCode& code, u8* game) {
    static constexpr std::array<u8, 13> lod{0xc5, 0xfa, 0x11, 0x4e, 0x34, 0xc5, 0xfa, 0x10, 0x8d, 0x50, 0xfe, 0xff, 0xff};
    static constexpr std::array<u8, 5> mirror_far{0xc5, 0xfa, 0x10, 0x63, 0x38};
    static constexpr std::array<u8, 6> mirror_world{0x48, 0x8d, 0x43, 0x44, 0xeb, 0x51};
    static constexpr std::array<u8, 5> env_far{0xc5, 0xfa, 0x10, 0x6b, 0x1c};
    static constexpr std::array<u8, 7> env_world{0xc4, 0xa1, 0x7a, 0x10, 0x4c, 0x83, 0x20};
    if (!Matches(game, 0x1c35188, lod, "a view's detail") || !Matches(game, 0x1c37982, mirror_far, "the mirrors' distance") ||
        !Matches(game, 0x1c395fe, mirror_world, "the mirrors' distance") || !Matches(game, 0x1c36e18, env_far, "the cube's distance") ||
        !Matches(game, 0x1c36fc5, env_world, "the cube's distance")) return;
    u8* const cave = code.Alloc(256);
    if (!cave) return;
    g_side_views = reinterpret_cast<float*>(cave);
    const auto env = [](const char* name) { const char* v = std::getenv(name); return v && *v ? std::strtof(v, nullptr) : 1.0f; };
    g_side_views[0] = env("SHADGT_VR_MIRROR_LOD"), g_side_views[1] = env("SHADGT_VR_CUBE_LOD");
    g_side_views[2] = env("SHADGT_VR_MIRROR_FAR"), g_side_views[3] = env("SHADGT_VR_CUBE_FAR");
    u8* at = cave + 32;
    const auto put = [&](std::initializer_list<int> bytes) { for (int b : bytes) *at++ = u8(b); };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    const int cube = Is173() ? 0xac : 0x9c, object = Is173() ? 0xb0 : 0xa0; // 1.73 keeps these 0x10 nearer to rbp
    u8* const do_lod = at;
    put({0x48, 0x89, 0x1d}), rel(cave + 16);                           // mov [settings], rbx
    put({0x41, 0x83, 0xfb, 0x04, 0x75, 0x08});                         // cmp r11d, 4; jne +8
    put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave);                          // vmulss xmm1, xmm1, [word 0]
    put({0x80, 0xbd, cube, 0xfe, 0xff, 0xff, 0x00, 0x74, 0x08});       // cmp byte [rbp-0x164], 0; je +8
    put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 4);                      // vmulss xmm1, xmm1, [word 1]
#ifdef RYGT_VR_DEV
    constexpr bool live = true; // words "eyefine" and "eyemid"
    g_eye_lod = reinterpret_cast<float*>(cave + 24);
#else
    constexpr bool live = false;
#endif
    if (const float eyes = env("SHADGT_VR_EYE_LOD"); eyes != 1.0f || live) {
        std::memcpy(cave + 24, &eyes, 4);
        put({0x41, 0x83, 0xfb, 0x00, 0x75, 0x08});                     // cmp r11d, 0; jne +8
        put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 24);                 // vmulss xmm1, xmm1, [cave + 24]
    }
    // GFX-GT7-739 (SHADGT_VR_EVEN_DETAIL, 1.5 unless set, 0: off): the course's own divisor of the detail (lodVRHq.discreteBase, 0.52 to 3.9; in xmm2
    // here) counts for the eyes as this at most.
    const char* const even = std::getenv("SHADGT_VR_EVEN_DETAIL");
    if (const float limit = even ? std::strtof(even, nullptr) : 1.5f; limit > 0.0f) {
        const float inverse = 1.0f / std::clamp(limit, 0.5f, 10.0f);
        std::memcpy(cave + 28, &inverse, 4);
        put({0x45, 0x85, 0xdb, 0x75, 0x14});                   // test r11d, r11d; jne +20
        put({0xc5, 0xea, 0x59, 0x15}), rel(cave + 28);         // vmulss xmm2, xmm2, [1 / limit]
        put({0xc5, 0xea, 0x5f, 0x15}), rel(game + At(0x3d599c4));  // vmaxss xmm2, xmm2, [1.0]
        put({0xc5, 0xf2, 0x59, 0xca});                         // vmulss xmm1, xmm1, xmm2
    }
    for (u8 b : Places::Bytes(0x1c35188, lod)) *at++ = b;
    // GFX-GT7-431: the eyes' views have the number's lowest bit set, others not.
    put({0x41, 0x83, 0xfb, 0x00, 0x75, 0x0e});                         // cmp r11d, 0; jne to the and
    put({0x80, 0xbd, cube, 0xfe, 0xff, 0xff, 0x00, 0x75, 0x05});       // cmp byte [rbp-0x164], 0; jne to the and
    put({0x80, 0x4e, 0x34, 0x01, 0xc3});                               // or byte [rsi+0x34], 1; ret
    put({0x80, 0x66, 0x34, 0xfe, 0xc3});                               // and byte [rsi+0x34], 0xfe; ret
    u8* const do_mirror_far = at;
    for (u8 b : mirror_far) *at++ = b;
    put({0xc5, 0xda, 0x59, 0x25}), rel(cave + 8), put({0xc3});         // vmulss xmm4, xmm4, [word 2]; ret
    u8* const do_mirror_world = at;
    put({0xc5, 0xfa, 0x10, 0x4b, 0x44, 0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 8); // xmm1 = [rbx+0x44] * word 2
    put({0x48, 0x8b, 0xbd, object, 0xfe, 0xff, 0xff, 0xe9}), rel(game + At(0x1c36fcc)); // mov rdi, [rbp-0x160]; jmp
    u8* const do_env_far = at;
    for (u8 b : env_far) *at++ = b;
    put({0xc5, 0xd2, 0x59, 0x2d}), rel(cave + 12), put({0xc3});        // vmulss xmm5, xmm5, [word 3]; ret
    u8* const do_env_world = at;
    for (u8 b : env_world) *at++ = b;
    put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 12), put({0xc3});        // vmulss xmm1, xmm1, [word 3]; ret
    FlushInstructionCache(GetCurrentProcess(), cave, 256);
    const auto patch = [&](u64 where, size_t size, u8 op, const u8* to) { // op: 0xe8 call, 0xe9 jmp
        u8* const p = game + At(where); DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        const s32 d = s32(to - (p + 5));
        p[0] = op; std::memcpy(p + 1, &d, 4); std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old); FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    patch(0x1c35188, 13, 0xe8, do_lod);           patch(0x1c37982, 5, 0xe8, do_mirror_far);
    patch(0x1c395fe, 6, 0xe9, do_mirror_world);   patch(0x1c36e18, 5, 0xe8, do_env_far);
    patch(0x1c36fc5, 7, 0xe8, do_env_world);
}

/// GFX-GT7-442 (SHADGT_VR_COURSE_TEXTURES, metres, 0 off): signs, walls and road show a quarter of their textures' size
/// (level 2) unless the game has loaded the rest, which it wants within 150 m and only as far as the course's left-over
/// memory goes: 118 MiB for textures of 282, always full, 35 to 89 textures asked for in vain. On a flat screen that
/// hardly shows; the sharp view has 68 pixels a degree. The pool (0x63ec920; built at 0x271c610, taken down with the course)
/// gets the pages it lacks from the direct memory the game leaves unused, and the distance grows once all of them fit.
/// Manager: +0 texture set, +8 vector of free 64 KiB pages (their direct memory offsets). Set +0x1a0: +8 count,
/// +0x48 records of 0x40, +8 (u16) all pages of a texture.
using BuildPool = void(PS4_SYSV_ABI*)(u8* manager, void* memory);
BuildPool g_build_pool{};
u8* g_pool_game{};
std::atomic<float*> g_texture_reach{};
float CourseTextures() {
    static const float metres = [] {
        const char* const env = std::getenv("SHADGT_VR_COURSE_TEXTURES");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.0f, 5000.0f) : 600.0f;
    }();
    return metres;
}
void PS4_SYSV_ABI BuildPoolHook(u8* manager, void* memory) {
    float* const reach = g_texture_reach.load();
    if (reach) *reach = 0.0f;
    g_build_pool(manager, memory);
    const auto read = []<typename T>(const u8* at, T) { T v; std::memcpy(&v, at, sizeof(v)); return v; };
    const auto pointer = [&](const u8* at) { return reinterpret_cast<u8*>(read(at, u64{})); };
    const u8* const head = pointer(pointer(manager) + 0x1a0);
    const u32 count = read(head + 8, u32{});
    const u8* const records = pointer(head + 0x48);
    u64 need = 0;
    for (u32 i = 0; i < count; ++i) need += read(records + u64{i} * 0x40 + 8, u16{});
    const u64 have = (read(manager + 0x18, u64{}) - read(manager + 0x10, u64{})) / 8;
    // The game never frees these pages: kept for the next course.
    static constexpr u64 kPage = 0x10000, kBlock = 0x200000, kMost = 1024 * 1024 * 1024 / kPage;
    static std::vector<s64> spare;
    using Allocate = s32(PS4_SYSV_ABI*)(u64 size, u64 alignment, s32 type, s64* at);
    static const auto allocate = reinterpret_cast<Allocate>( // sceKernelAllocateMainDirectMemory
        GetProcAddress(GetModuleHandleA("libkernel.prx"), "B+vc2AO2Zrc"));
    const u64 missing = std::min(need > have ? need - have : 0, kMost);
    while (allocate && spare.size() < missing) {
        s64 at = 0;
        if (allocate(kBlock, kBlock, 3, &at) != 0) break; // 3: written by the processor, read by the card
        for (u64 page = 0; page < kBlock; page += kPage) spare.push_back(at + static_cast<s64>(page));
    }
    const u64 more = std::min<u64>(missing, spare.size());
    if (more != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u8*, u64)>(g_pool_game + At(0xd62ab0))(manager + 8, have + more); // reserve
        u8* const end = pointer(manager + 0x18);
        std::memcpy(end, spare.data(), more * 8);
        const u64 now = reinterpret_cast<u64>(end) + more * 8;
        std::memcpy(manager + 0x18, &now, sizeof(now));
    }
    const bool all = have + more >= need;
    if (reach && all) *reach = CourseTextures();
    Log("course textures: %u, %llu MiB; the game's room %llu MiB, added %llu MiB%s", count, need / 16, have / 16, more / 16,
        all ? "" : ", still too little: the distance stays");
}

/// GFX-GT7-360 (SHADGT_GT7_PS5_TEXTURES: 1 both, d distance, l limit): the course's own PS5 values instead of
/// its PS4 ones. Distance: up to where textures are asked for in full (misc +0x16c -> +0x168, read at
/// 0x235ed37). Limit: the finest level kept (course +0x1abc -> +0x1ac0, read at 0x239aca2 and 0x23a3d2f).
std::atomic<u8*> g_course_misc{}, g_course_limits{};
void Ps5Textures(Native::NearCode& code, u8* game) {
    const char* const env = std::getenv("SHADGT_GT7_PS5_TEXTURES");
    const bool both = env && env[0] == '1', far_on = both || (env && env[0] == 'd'),
               limit_on = both || (env && env[0] == 'l');
#ifndef RYGT_VR_DEV
    if (!far_on && !limit_on && CourseTextures() <= 0.0f) return;
#endif
    static constexpr std::array<u8, 8> distance{0xc5, 0xfa, 0x10, 0x80, 0x6c, 0x01, 0x00, 0x00};
    static constexpr std::array<u8, 6> limit{0x8b, 0xb0, 0xbc, 0x1a, 0x00, 0x00};
    if (!Matches(game, 0x235ed37, distance, "the textures' distance") ||
        !Matches(game, 0x239aca2, limit, "the textures' limit") ||
        !Matches(game, 0x23a3d2f, limit, "the textures' limit")) {
        return;
    }
    u8* at = code.Alloc(128);
    if (!at) return;
    u8* const cave = at;
    const auto put = [&](std::span<const u8> bytes) { for (u8 b : bytes) *at++ = b; };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    static constexpr std::array<u8, 3> keep{0x48, 0x89, 0x05}; // mov [rip + rel], rax
    at += 32; // two pointers and the float of g_texture_reach
    u8* const read_distance = at;
    put(keep), rel(cave), put(distance);
    if (far_on) at[-4] = 0x68;
    put(std::to_array<u8>({0xc5, 0xfa, 0x5f, 0x05})), rel(cave + 16); // vmaxss xmm0, xmm0, [g_texture_reach]
    *at++ = 0xc3;
    u8* const read_limit = at;
    put(keep), rel(cave + 8), put(limit);
    if (limit_on) at[-4] = 0xc0;
    *at++ = 0xc3;
    FlushInstructionCache(GetCurrentProcess(), cave, 128);
    g_course_misc = cave, g_course_limits = cave + 8;
    g_texture_reach = reinterpret_cast<float*>(cave + 16);
    const auto patch = [&](u64 where, size_t size, const u8* to) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        const s32 d = s32(to - (p + 5));
        p[0] = 0xe8;
        std::memcpy(p + 1, &d, 4);
        std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    patch(0x235ed37, 8, read_distance), patch(0x239aca2, 6, read_limit), patch(0x23a3d2f, 6, read_limit);
    Log("textures: distance %s, limit %s", far_on ? "PS5" : "PS4", limit_on ? "PS5" : "PS4");
}

/// GFX-GT7-440: the game moves its camera a little in every picture for its anti-aliasing (49 places, up to 0.4 of a
/// wide view's pixel), in the eye pictures too. FrameJitter's place is written over the one its TAA would take back, so
/// the move stayed in the picture, and the sharp view enlarged it to 2 to 4 of its pixels: the headset's picture shook.
/// The view set-up reads the width of the move at 0x35835d3 (effects +0x1694) with 0 in
/// xmm0 already; for the eyes (0x62df608 = VR, 0x62df609 = a flat picture) that 0 stays. Flat pictures keep it.
u8* g_no_game_jitter{}; ///< 1: as above; 0 (word "gamejit"): the eyes are moved too
void NoGameJitter(Native::NearCode& code, u8* game) {
    static constexpr std::array<u8, 8> width{0xc5, 0xfa, 0x10, 0x80, 0x94, 0x16, 0x00, 0x00};
    if (!Matches(game, 0x35835d3, width, "the camera's jitter")) return;
    u8* at = code.Alloc(64);
    if (!at) return;
    u8* const cave = at;
    const auto put = [&](std::span<const u8> bytes) { for (u8 b : bytes) *at++ = b; };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    const auto is = [&](const u8* flag, u8 value) { // cmp byte [flag], value
        put(std::array<u8, 2>{0x80, 0x3d}), rel(flag - 1), *at++ = value;
    };
    *at++ = 1; // the switch
    at = cave + 8;
    u8* const go = at;
    is(cave, 0), put(std::array<u8, 2>{0x74, 0x12});            // je read
    is(game + kVrOn, 1), put(std::array<u8, 2>{0x75, 0x09}); // jne read
    is(game + kVrFlat, 0), put(std::array<u8, 2>{0x74, 0x08}); // je done
    put(width);                                                  // read: vmovss xmm0, [rax + 0x1694]
    *at++ = 0xe9, rel(game + At(0x35835db));                         // done: jmp back
    FlushInstructionCache(GetCurrentProcess(), cave, 64);
    u8* const p = game + At(0x35835d3);
    DWORD old = 0;
    if (!VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &old)) return;
    const s32 d = s32(go - (p + 5));
    p[0] = 0xe9;
    std::memcpy(p + 1, &d, 4);
    std::memset(p + 5, 0x90, 3);
    VirtualProtect(p, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 8);
    g_no_game_jitter = cave;
    Log("the eyes are drawn without the game's own jitter");
}

/// GFX-GT7-444: on a monitor the game blends its glow with the picture before's (currentBlendWeight); in stereo it loads
/// 1 instead (0x27b001e), so the sun's glare, which hangs on a few pixels at the roof's edge, went on and off for single
/// pictures over the whole view. Now that instruction reads this: the share of the new picture in the glow.
/// SHADGT_VR_GLOW_SHARE, 1: as the game does.
float* g_glow_share{};
float GlowShare() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_GLOW_SHARE");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.02f, 1.0f) : 0.25f;
    }();
    return wanted;
}
void SmoothGlow(Native::NearCode& code, u8* game) {
    // vmovss xmm0, [1.0]; cmp byte [0x62df609], 0
    static constexpr std::array<u8, 15> load{0xc5, 0xfa, 0x10, 0x05, 0x9e, 0x99, 0x5a, 0x01,
                                             0x80, 0x3d, 0xdc, 0xf5, 0xb2, 0x03, 0x00};
    if (GlowShare() >= 1.0f || !Matches(game, 0x27b001e, load, "the glow's share")) return;
    u8* const place = code.Alloc(16);
    u8* const at = game + At(0x27b0022);
    DWORD old = 0;
    if (!place || !VirtualProtect(at, 4, PAGE_EXECUTE_READWRITE, &old)) return;
    g_glow_share = reinterpret_cast<float*>(place);
    *g_glow_share = GlowShare();
    const s32 distance = s32(place - (at + 4));
    std::memcpy(at, &distance, 4);
    VirtualProtect(at, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 4);
    Log("the glow keeps %.0f %% of the picture before", 100.0 * (1.0 - GlowShare()));
}

/// GFX-GT7-733: other bytes in the game's code or data. False: nothing was changed.
bool Overwrite(u8* at, std::span<const u8> bytes) {
    DWORD old = 0;
    if (!VirtualProtect(at, bytes.size(), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(at, bytes.data(), bytes.size());
    VirtualProtect(at, bytes.size(), old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, bytes.size());
    return true;
}

/// GFX-GT7-733: more room in the block all of a race's pictures lie in (see SetEyeSize, which runs later and keeps what is added here).
bool MoreRaceRoom(u8* game, u32 mib, const char* what) {
    static constexpr std::array<u64, 2> places{0x27ba9f2, 0x27baa03}; // mov ecx (a Pro), mov eax
    static constexpr std::array<u8, 2> codes{0xb9, 0xb8};
    std::array<u32, 2> sizes{};
    for (size_t i = 0; i < places.size(); ++i) {
        std::memcpy(&sizes[i], game + At(places[i]) + 1, sizeof(u32));
        if (game[At(places[i])] != codes[i] || u64{sizes[i]} + (u64{mib} << 20) > 0x7fe00000) {
            Log("no more room for the race's pictures: %s stays as it was", what);
            return false;
        }
        sizes[i] += mib << 20;
    }
    for (size_t i = 0; i < places.size(); ++i) {
        std::array<u8, 4> bytes;
        std::memcpy(bytes.data(), &sizes[i], sizeof(u32));
        if (!Overwrite(game + At(places[i]) + 1, bytes)) return false;
    }
    Log("%u MiB more for the race's pictures (%s): %u, on a Pro %u", mib, what, sizes[1] >> 20, sizes[0] >> 20);
    return true;
}

/// GFX-GT7-795: the places that give the effects their time read ours instead (see EffectsClock).
void HookEffectsClock(Native::NearCode& code, u8* game) {
    const char* const env = std::getenv("SHADGT_VR_EFFECTS_CLOCK");
    if (env && env[0] == '0') return;
    struct Place {
        u64 at; // of the distance, the instruction's last 4 bytes
        std::array<u8, 8> bytes;
        size_t member;
    };
    static constexpr std::array<Place, 8> places{{
        {0x1edc328, {0xc5, 0xfa, 0x59, 0x05, 0xc4, 0x28, 0x07, 0x02}, offsetof(EffectsClock, step)},
        {0x1ee764f, {0x00, 0x48, 0x8d, 0x15, 0x9d, 0xee, 0x05, 0x02}, offsetof(EffectsClock, rates)},
        {0x25fba54, {0xc5, 0xfa, 0x10, 0x05, 0xe8, 0x22, 0x8f, 0x01}, offsetof(EffectsClock, least)},
        {0x25fb9da, {0xc5, 0xfa, 0x10, 0x15, 0x66, 0x7a, 0x76, 0x01}, offsetof(EffectsClock, least_far)},
        {0x25fba1a, {0xc5, 0xf8, 0x2e, 0x05, 0xe2, 0x2f, 0x95, 0x01}, offsetof(EffectsClock, least_light)},
        {0x26006cb, {0xc5, 0xfa, 0x10, 0x25, 0x75, 0x2d, 0x76, 0x01}, offsetof(EffectsClock, least_far)},
        {0x25fbf67, {0xc5, 0xfa, 0x10, 0x0d, 0xd9, 0x1d, 0x8f, 0x01}, offsetof(EffectsClock, least_ground)},
        {0x25fc123, {0xc5, 0xfa, 0x10, 0x0d, 0x1d, 0x1c, 0x8f, 0x01}, offsetof(EffectsClock, least_ground)},
    }};
    static constexpr u64 kFixed = 0x349ee9d;
    static constexpr std::array<u8, 5> fixed{0xb8, 0x89, 0x88, 0x88, 0x3c}; // mov eax, 1/60
    for (const Place& place : places) {
        if (!Matches(game, place.at - 4, place.bytes, "the effects' clock")) return;
    }
    if (!Matches(game, kFixed, fixed, "the effects' clock")) return;
    u8* const cave = code.Alloc(80);
    if (!cave) return;
    u8* const start = reinterpret_cast<u8*>((reinterpret_cast<u64>(cave) + 15) & ~u64{15});
    static_assert(sizeof(EffectsClock) == 40);
    g_effects_clock = new (start) EffectsClock{};
    u8* const load = start + 48; // mov eax, [fixed]; ret
    const s32 back = static_cast<s32>(start + offsetof(EffectsClock, fixed) - (load + 6)), there = static_cast<s32>(load - (game + At(kFixed) + 5));
    load[0] = 0x8b, load[1] = 0x05, load[6] = 0xc3;
    std::memcpy(load + 2, &back, 4);
    FlushInstructionCache(GetCurrentProcess(), load, 7);
    std::array<u8, 5> call{0xe8};
    std::memcpy(call.data() + 1, &there, 4);
    if (!Overwrite(game + At(kFixed), call)) return;
    for (const Place& place : places) {
        const s32 distance = static_cast<s32>(start + place.member - (game + At(place.at) + 4));
        if (!Overwrite(game + At(place.at), std::bit_cast<std::array<u8, 4>>(distance))) return;
    }
    Log("spray, smoke and sparks go by real time");
}

/// GFX-GT7-796 (SHADGT_VR_PUDDLE_RATE, 30 or 60): a wheel in standing water throws one splash each 1/15 s, a sixth of the headset's
/// pictures. The loads of that period (and of minus it) read the game's own 1/30 or 1/60 instead; others use the constant too.
void PuddleRate(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_PUDDLE_RATE");
    const int rate = env && *env ? std::atoi(env) : 0;
    if (rate != 30 && rate != 60) return;
    struct Load {
        u64 at;
        s32 was;
        bool minus;
    };
    static constexpr std::array<Load, 6> loads{{{0x252f744, 0x019bc280, false}, {0x252f74c, 0x01a20458, true}, {0x2531d5b, 0x01a1de49, true},
                                                {0x2531d63, 0x019b9c61, false}, {0x2531dc0, 0x01a1dde4, true}, {0x2531dc8, 0x019b9bfc, false}}};
    const u64 plus = rate == 30 ? 0x3f49a68 : 0x3f4f468, minus = rate == 30 ? 0x3f4f450 : 0x3f4fbac;
    const auto value = [&](u64 at) {
        float f;
        std::memcpy(&f, game + At(at), 4);
        return f;
    };
    const float period = 1.0f / static_cast<float>(rate);
    if (std::abs(value(plus) - period) > 1e-6f || std::abs(value(minus) + period) > 1e-6f) return;
    for (const Load& load : loads) {
        if (!Matches(game, load.at, std::bit_cast<std::array<u8, 4>>(load.was), "the splashes' period")) return;
    }
    for (const Load& load : loads) {
        const s32 distance = static_cast<s32>(At(load.minus ? minus : plus) - (At(load.at) + 4));
        if (!Overwrite(game + At(load.at), std::bit_cast<std::array<u8, 4>>(distance))) return;
    }
    Log("a wheel in standing water throws %d splashes a second", rate);
}

/// GFX-GT7-802 (SHADGT_VR_CAR_CUBE_RANGE, metres): a rival within 30 m mirrors the live surroundings (256x256, with the other cars, the
/// light of now), one beyond a fixed picture of 128x128 made for that part of the track: seen sharp in a headset, plastic. The game
/// picks at 0x2598017, for each car; only its limit is changed.
#ifdef RYGT_VR_DEV
float* g_car_cube_range = nullptr;
#endif
constexpr float kCarCubeRange = 60.0f; // further, a rival still in a tunnel would shine with the light outside
float CarCubeRangeWanted() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_CAR_CUBE_RANGE");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 30.0f, 300.0f) : kCarCubeRange;
    }();
    return wanted;
}
void CarCubeRange(Native::NearCode& code, u8* game) {
    // vmovss xmm0, [0x63c5638]; vmovss xmm1, [rbp-0x210]; vmulss xmm0, xmm0, xmm0
    static constexpr std::array<u8, 20> was{0xc5, 0xfa, 0x10, 0x05, 0x19, 0xd6, 0xe2, 0x03, 0xc5, 0xfa,
                                            0x10, 0x8d, 0xf0, 0xfd, 0xff, 0xff, 0xc5, 0xfa, 0x59, 0xc0};
    if (!Matches(game, 0x2598017, was, "the cars' reflections")) return;
    u8* const cave = code.Alloc(16);
    if (!cave) return;
    const float metres = CarCubeRangeWanted();
    std::memcpy(cave, &metres, 4);
    if (Overwrite(game + At(0x259801b), std::bit_cast<std::array<u8, 4>>(static_cast<s32>(cave - (game + At(0x259801f)))))) {
        Log("cars mirror the live surroundings up to %g m", metres);
    }
#ifdef RYGT_VR_DEV
    g_car_cube_range = reinterpret_cast<float*>(cave);
#endif
}

/// GFX-GT7-797 (SHADGT_VR_CUBE_PIXELS, 256: as the game has it): the picture around the cars that paint, chrome and glass mirror, with sides of 512 pixels
/// instead of 256. The size comes in as an argument (0: the default) at 0x27baae0; the filters behind it know 512.
void FinerCube(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_CUBE_PIXELS");
    if (env && *env && std::atoi(env) != 512) return;
    if (const char* const neo = std::getenv("SHADGT_NEO"); !neo || neo[0] != '1') {
        Log("SHADGT_VR_CUBE_PIXELS needs the PS4 Pro mode: the reflections keep their size"); // the filter's room is half as large without
        return;
    }
    // test r14d, r14d; mov eax, 0x100; lea rsi, [rbp-0x4c]; cmovg eax, r14d
    static constexpr std::array<u8, 16> size{0x45, 0x85, 0xf6, 0xb8, 0x00, 0x01, 0x00, 0x00, 0x48, 0x8d, 0x75, 0xb4, 0x41, 0x0f, 0x4f, 0xc6};
    static constexpr std::array<u8, 16> finer{0xb8, 0x00, 0x02, 0x00, 0x00, 0x48, 0x8d, 0x75, 0xb4, 0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00};
    if (!Matches(game, 0x27bab16, size, "the reflections' size") || !MoreRaceRoom(game, 40, "finer reflections")) return;
    if (Overwrite(game + At(0x27bab16), finer)) Log("reflection cube of 512x512");
}

/// GFX-GT7-965 (SHADGT_VR_CUBE_EVERY, 2; 3: as the game has it): in a race the game draws the live picture around the player's car, which paint, chrome and
/// glass mirror, in three steps, one a frame: 0 the whole of it, 1 the cockpit's own, 2 another small view for the cockpit. So the reflections were new 30
/// times a second at 90. The jump that ends a frame's step now goes back to the choice of the step while the next one is `from` or more:
/// from 1 all three in one frame (1), from 2 the last two together, so that the whole picture is new every second frame (2), 3 never.
/// At rainy Suzuka by turns 2 costs 1.4 % (+-0.7, stretches of 2 s, both orders; half-second stretches showed nothing), 1 at least 4.0 % (+-0.6).
/// With 1 the filter of step 0 runs on the graphics queue: on the compute queue nothing made step 1, which draws into the same picture, wait for it.
u32* g_cube_from = nullptr;
u32 CubeEvery() {
    static const u32 every = [] {
        const char* const env = std::getenv("SHADGT_VR_CUBE_EVERY");
        if (!env || !*env) return Fill::Method() == 3 ? 1u : 2u; // FEAT-GT7-1195: at half the rate every picture, so they stay as quick
        const unsigned long asked = std::strtoul(env, nullptr, 10);
        return asked == 1 || asked == 2 ? u32(asked) : 3u; // 0, off and the like: the game's way
    }();
    return every;
}
/// FEAT-GT7-1195: with SHADGT_VR_FILL=3 the patch is the one for every picture; while the game runs at the full rate it is every second one, as with the other methods.
u32 CubeEveryNow() {
    static const bool follows = [] {
        const char* const env = std::getenv("SHADGT_VR_CUBE_EVERY");
        return Fill::Method() == 3 && (!env || !*env);
    }();
    return follows && !EverySecond() ? 2u : CubeEvery();
}
void CubeEveryPicture(Native::NearCode& code, u8* game) {
    if (CubeEvery() == 3) return;
    static constexpr std::array<u8, 5> filter{0x0f, 0x95, 0xc1, 0x20, 0xc1};  // setne cl; and cl, al
    static constexpr std::array<u8, 5> leave{0xe9, 0xef, 0xd3, 0xff, 0xff};   // jmp 0x3585899
    if (!Matches(game, 0x3585104, filter, "the reflections' filter") || !Matches(game, 0x35884a5, leave, "the reflections' steps") ||
        !Places::Known(0x3585690)) {
        return;
    }
    u8* const from = game + At(0x35884a5);
    s32 distance = 0;
    std::memcpy(&distance, from + 1, 4);
    const u8* const out = from + 5 + distance;
    u8* const cave = code.Alloc(32);
    if (!cave) return;
    // mov eax, [r13]; cmp eax, [rip + from]; jae the choice; jmp out. (rax and the flags are set anew at both.)
    std::array<u8, 32> bytes{0x41, 0x8b, 0x45, 0x00, 0x3b, 0x05, 0, 0, 0, 0, 0x0f, 0x83, 0, 0, 0, 0, 0xe9};
    const auto put = [&](size_t at, const u8* to) {
        const s32 d = static_cast<s32>(to - (cave + at + 4));
        std::memcpy(bytes.data() + at, &d, 4);
    };
    constexpr size_t word = 24;
    put(6, cave + word);
    put(12, game + At(0x3585690));
    put(17, out);
    const u32 steps = CubeEvery();
    std::memcpy(bytes.data() + word, &steps, 4);
    std::memcpy(cave, bytes.data(), bytes.size());
    FlushInstructionCache(GetCurrentProcess(), cave, bytes.size());
    if (steps == 1 && !Overwrite(game + At(0x3585104), std::array<u8, 3>{0xb1, 0x00, 0x90})) return; // mov cl, 0
    if (!Overwrite(from + 1, std::bit_cast<std::array<u8, 4>>(static_cast<s32>(cave - (from + 5))))) return;
    g_cube_from = reinterpret_cast<u32*>(cave + word);
    Log("the cars' live reflections are new every %s", steps == 1 ? "frame" : "second frame");
}

/// GFX-GT7-801 (SHADGT_VR_SPRAY_SIZE): the game draws spray, smoke and dust into a small picture an eye and picks one of six sizes anew for each
/// frame (0x34ae50a), so that what the particles cover stays below half an eye's pixels. Near a limit it went back and forth, 129 times in
/// 2,800 frames: the spray jumped as if it had few pictures a second. Now a coarser size takes 6 frames in a row that ask for it, a finer
/// one 60 with some room to spare. The sum it goes by (+0x298, made in 0x34ac050) is set to one that gives the size held.
using SortParticles = u64(PS4_SYSV_ABI*)(u8*, void*, void*, void*);
SortParticles g_sort_particles{};
constexpr std::array<float, 6> kSprayAreas{0.1875f, 0.13020833f, 0.083333333f, 0.046875f, 0.032552083f, 0.020833333f}; // of the eye: 480x640 to 160x213 of 1280x1280
int SpraySizeHeld() {                                                                                                  // 0 to 5; -1: slowly
    static const int wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SPRAY_SIZE");
        return env && env[0] >= '0' && env[0] <= '5' ? env[0] - '0' : -1;
    }();
#ifdef RYGT_VR_DEV
    static constexpr std::array<const char*, 6> words{"size0", "size1", "size2", "size3", "size4", "size5"};
    for (int i = 0; i < 6; ++i) {
        if (Dev(words[i])) return i;
    }
#endif
    return wanted;
}
float SprayBudget() { // how much of an eye's pixels the particles may cover
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SPRAY_BUDGET");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.1f, 16.0f) : 4.0f;
    }();
#ifdef RYGT_VR_DEV
    if (Dev("budget05")) return 0.5f;
    if (Dev("budget2")) return 2.0f;
#endif
    return wanted;
}
u64 PS4_SYSV_ABI SortParticlesHook(u8* self, void* a, void* b, void* c) {
    const u64 result = g_sort_particles(self, a, b, c);
    if (!g_game || g_game[kVrOn] != 1 || Dev("sizegame")) return result;
    struct Held {
        u8* self = nullptr;
        int size = 0;
        u32 coarser = 0, finer = 0;
    };
    static std::array<Held, 4> all{};
    static std::mutex mutex;
    float covered, budget;
    std::memcpy(&covered, self + 0x298, 4);
    std::memcpy(&budget, self + 0x2c4, 4);
    if (!(budget > 0.0f) || !(covered >= 0.0f)) return result;
    std::scoped_lock lock{mutex};
    Held* held = nullptr;
    for (Held& one : all) {
        if (one.self == self || !one.self) {
            held = &one;
            break;
        }
    }
    if (!held) held = &all[0];
    if (held->self != self) *held = {.self = self};
    if (const int fixed = SpraySizeHeld(); fixed >= 0) {
        held->size = fixed;
    } else {
        const float room = SprayBudget();
        const bool coarser = held->size < 5 && covered * kSprayAreas[held->size] > room;
        const bool finer = held->size > 0 && covered * kSprayAreas[held->size - 1] <= 0.7f * room;
        held->coarser = coarser ? held->coarser + 1 : 0, held->finer = finer ? held->finer + 1 : 0;
        if (held->coarser >= 6) {
            ++held->size, held->coarser = 0;
        } else if (held->finer >= 60) {
            --held->size, held->finer = 0;
        }
    }
    const float says = 0.999f * budget / kSprayAreas[held->size];
    std::memcpy(self + 0x298, &says, 4);
#ifdef RYGT_VR_DEV
    if (static u32 calls = 0; ++calls % 90 == 0) Log("[spray] covered %.2f eyes, size %d, budget %.2f", covered, held->size, budget);
#endif
    return result;
}
void HoldSpraySize(Native::NearCode& code, u8* exe_base, u8* game) {
    const char* const env = std::getenv("SHADGT_VR_SPRAY_SIZE");
    if (env && env[0] == 'g') return; // game
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 24> sizes{0x08, 0x02, 0x03, 0x01, 0x10, 0x0c, 0x05, 0x05, 0x04, 0x03, 0x01, 0x01,
                                              0x10, 0x04, 0x03, 0x01, 0x20, 0x18, 0x05, 0x05, 0x08, 0x06, 0x01, 0x01};
    static constexpr std::array<u8, 9> reads{0xc4, 0xc1, 0x7a, 0x10, 0x85, 0x98, 0x02, 0x00, 0x00}; // vmovss xmm0, [r13+0x298]
    if (!Matches(game, 0x5947c30, sizes, "the spray's sizes") || !Matches(game, 0x34ae3c2, reads, "the spray's size")) return;
    g_sort_particles = reinterpret_cast<SortParticles>(
        Hook(code, exe_base, 0x34ac050, entry, reinterpret_cast<void*>(&SortParticlesHook), "GT7 particles' order"));
    if (g_sort_particles) Log("the small picture of spray changes its size slowly");
}

#ifdef RYGT_VR_DEV
/// DIAG-GT7-800: once a second: the effects' time a picture (least, most, sum of the race's, the real and the fixed clock) and
/// how many puddle splashes and tyre puffs were asked for.
using EffectsPrep = u64(PS4_SYSV_ABI*)(u8*, void*, void*, void*);
EffectsPrep g_effects_prep{};
std::atomic<u64>*g_puddle_splashes{}, *g_tyre_puffs{};
u64 PS4_SYSV_ABI EffectsPrepHook(u8* self, void* a, void* b, void* c) {
    const u64 result = g_effects_prep(self, a, b, c);
    static float least = 1e9f, most = 0.0f, sums[3]{};
    static u32 pictures = 0, none = 0;
    const auto clock = [] { return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count()); }; // ns
    static u64 since = clock(), splashes = 0, puffs = 0;
    if (const u8* const state = *reinterpret_cast<u8**>(self + 0x80)) {
        const float* const steps = reinterpret_cast<const float*>(state + 0xdc);
        least = std::min(least, steps[0]), most = std::max(most, steps[0]), none += steps[0] == 0.0f, ++pictures;
        for (int i = 0; i < 3; ++i) sums[i] += steps[i];
    }
    if (const u64 now = clock(); now - since > 1'000'000'000) {
        const float seconds = static_cast<float>(now - since) * 1e-9f;
        const u64 all_splashes = g_puddle_splashes ? g_puddle_splashes->load() : 0, all_puffs = g_tyre_puffs ? g_tyre_puffs->load() : 0;
        Log("[effects] %u pictures in %.2f s: race step %.1f to %.1f ms, %u of 0; a second: %.2f s race, %.2f real, %.2f fixed; splashes %llu, tyre calls %llu",
            pictures, seconds, least * 1e3f, most * 1e3f, none, sums[0] / seconds, sums[1] / seconds, sums[2] / seconds,
            static_cast<unsigned long long>(all_splashes - splashes), static_cast<unsigned long long>(all_puffs - puffs));
        since = now, splashes = all_splashes, puffs = all_puffs, pictures = none = 0, least = 1e9f, most = 0.0f, sums[0] = sums[1] = sums[2] = 0.0f;
    }
    return result;
}
void WatchEffects(Native::NearCode& code, u8* exe_base) {
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 6> splash{0x8b, 0x8e, 0x9c, 0x00, 0x00, 0x00};
    g_puddle_splashes = Count(code, exe_base, 0x34c5c60, splash, "GT7 puddle splash");
    g_tyre_puffs = Count(code, exe_base, 0x26221b0, entry, "GT7 tyre puffs");
    g_effects_prep = reinterpret_cast<EffectsPrep>(
        Hook(code, exe_base, 0x349ebe0, entry, reinterpret_cast<void*>(&EffectsPrepHook), "GT7 effects' time"));
}
#endif

/// GFX-GT7-733 (SHADGT_VR_MIRROR_SCALE, 1.5 or 2): the size of the car's mirrors in stereo, times 1024x256 an eye. The
/// game has a factor for it, 1.0 at 0x5904e10, which only the mirrors read (0x25ac14d, 0x25af43c): pictures, view,
/// light grid and shader constants all go by it.
void LargerMirrors(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_MIRROR_SCALE");
    if (!env || !*env) return;
    const float scale = std::strtof(env, nullptr);
    if (scale == 1.0f) return;
    if (scale != 1.5f && scale != 2.0f) {
        Log("SHADGT_VR_MIRROR_SCALE takes 1, 1.5 or 2: the mirrors keep their size");
        return;
    }
    static constexpr std::array<u8, 4> one{0x00, 0x00, 0x80, 0x3f};
    static constexpr std::array<u8, 8> grid{0xc5, 0xfa, 0x10, 0x05, 0xbb, 0x8c, 0x35, 0x03};
    static constexpr std::array<u8, 9> pass{0xc4, 0xe2, 0x79, 0x18, 0x05, 0xcb, 0x59, 0x35, 0x03};
    if (!Matches(game, 0x5904e10, one, "the mirrors' scale") || !Matches(game, 0x25ac14d, grid, "the mirrors' light grid") ||
        !Matches(game, 0x25af43c, pass, "the mirrors' pictures") ||
        !MoreRaceRoom(game, scale == 2.0f ? 72 : 32, "larger mirrors")) {
        return;
    }
    if (!Overwrite(game + At(0x5904e10), std::bit_cast<std::array<u8, 4>>(scale))) return;
    mirror_width = static_cast<u32>(1024 * scale), mirror_height = static_cast<u32>(256 * scale);
    Log("car mirrors of %ux%u an eye", mirror_width, mirror_height);
}

/// GFX-GT7-733 (SHADGT_VR_BLOOM_FINE=1): in stereo the game makes its glow from a picture of half the sides a monitor
/// gets (0x27ad9db goes to the halving at 0x27b1514). Now it goes past it. The blur's radius (0x27adc35) and how far it
/// reads (r12d, used at 0x27ada07) are in pixels of that picture: both are doubled, so the glow stays as wide.
void FineBloom(Native::NearCode& code, u8* game) {
    const char* const env = std::getenv("SHADGT_VR_BLOOM_FINE");
    if (!env || env[0] != '1') return;
    static constexpr u64 kHalve = 0x27ad9d2, kJump = 0x27ad9db, kRadius = 0x27adc2f, kCave = 0x27adc35, kBack = 0x27adc3f,
                         kFull = 0x27ada03;
    static constexpr std::array<u8, 15> halve{0x75, 0x0d, 0x80, 0x3d, 0x2e, 0x1c, 0xb3, 0x03, 0x00,
                                              0x0f, 0x84, 0x33, 0x3b, 0x00, 0x00};
    static constexpr std::array<u8, 16> radius{0x75, 0x04, 0xc5, 0xfa, 0x58, 0xc0, 0x8b, 0x40,
                                               0x34, 0x4c, 0x8d, 0x8d, 0x60, 0xf2, 0xff, 0xff};
    if (!Matches(game, kHalve, halve, "the glow's size") || !Matches(game, kRadius, radius, "the glow's radius")) return;
    u8* const cave = code.Alloc(64);
    if (!cave || !MoreRaceRoom(game, 16, "a finer glow")) return;
    size_t at = 0;
    const auto put = [&](std::initializer_list<u8> bytes) {
        for (const u8 byte : bytes) cave[at++] = byte;
    };
    const auto distance = [&](const u8* to, size_t rest) { // `rest`: bytes of the instruction after the distance
        const s32 value = static_cast<s32>(to - (cave + at + 4 + rest));
        std::memcpy(cave + at, &value, 4);
        at += 4;
    };
    put({0x80, 0x3d}), distance(game + kVrOn, 1), put({0x01});   // cmp byte [stereo], 1
    put({0x75, 0x0d});                                           // jne over the addition
    put({0x80, 0x3d}), distance(game + kVrFlat, 1), put({0x00}); // cmp byte [flat picture], 0
    put({0x75, 0x04});                                           // jne over the addition
    put({0xc5, 0xfa, 0x58, 0xc0});                               // vaddss xmm0, xmm0, xmm0
    for (size_t i = 6; i < radius.size(); ++i) cave[at++] = radius[i]; // mov eax, [rax+0x34]; lea r9, [rbp-0xda0]
    put({0xe9}), distance(game + At(kBack), 0);
    u8* const reach = cave + at;       // in place of the halving; 0x27ad9db comes here in stereo only
    put({0x45, 0x01, 0xe4});           // add r12d, r12d
    put({0xe9}), distance(game + At(kFull), 0);
    FlushInstructionCache(GetCurrentProcess(), cave, at);

    std::array<u8, 10> jump{0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90};
    const s32 to = static_cast<s32>(cave - (game + At(kCave) + 5));
    std::memcpy(jump.data() + 1, &to, 4);
    std::array<u8, 6> past{0x0f, 0x84, 0, 0, 0, 0}; // je reach
    const s32 to_reach = static_cast<s32>(reach - (game + At(kJump) + 6));
    std::memcpy(past.data() + 2, &to_reach, 4);
    if (!Overwrite(game + At(kJump), past)) return;
    if (!Overwrite(game + At(kCave), jump)) { // both or neither
        Overwrite(game + At(kJump), Places::Bytes(kHalve, halve).subspan(9));
        return;
    }
    Log("the glow is made from a picture as fine as on a monitor");
}

/// GFX-GT7-733 (SHADGT_VR_FOG): in stereo with the course's vrQuality at 0 the light in the fog gets 32 slices of depth
/// instead of 48 (0x1bd66ec); the 3D pictures are made with that number (0x27e0de7). 1: always 48. Any value, 0 too:
/// what the course asks for is logged when it changes; no line: the game made no such fog.
u64(PS4_SYSV_ABI* g_fog_setup)(u8*, const u8*, const u8*){};
u64 PS4_SYSV_ABI FogSetupHook(u8* out, const u8* course, const u8* light) {
    const u64 result = g_fog_setup(out, course, light);
    u32 quality, slices;
    std::memcpy(&quality, course + 0x18, 4);
    std::memcpy(&slices, out + 0x18, 4);
    const bool stereo = g_game && g_game[kVrOn] && !g_game[kVrFlat];
    static std::atomic<u64> seen{~0ull};
    const u64 now = u64{quality} << 32 | u64{course[0x1c]} << 16 | (slices & 0xff) << 8 | (stereo ? 1 : 0);
    if (seen.exchange(now, std::memory_order_relaxed) != now) {
        Log("light in the fog: stereo %d, vrQuality %u, vrEnable %u, %u slices", stereo ? 1 : 0, quality, course[0x1c], slices);
    }
    return result;
}
void FogSlices(Native::NearCode& code, u8* exe_base, u8* game) {
    const char* const env = std::getenv("SHADGT_VR_FOG");
    if (!env || !*env) return;
    static constexpr std::array<u8, 6> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56};
    static constexpr std::array<u8, 12> count{0x83, 0xe0, 0x01, 0xc1, 0xe0, 0x04, 0x83, 0xc8, 0x20, 0x89, 0x43, 0x18};
    static constexpr std::array<u8, 9> always{0xb8, 0x30, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90, 0x90}; // mov eax, 48
    if (!Matches(game, 0x1bd6650, entry, "the fog's setup") || !Matches(game, 0x1bd6701, count, "the fog's slices")) return;
    g_fog_setup = reinterpret_cast<decltype(g_fog_setup)>(
        Hook(code, exe_base, 0x1bd6650, entry, reinterpret_cast<void*>(&FogSetupHook), "GT7 fog setup"));
    if (env[0] == '1' && MoreRaceRoom(game, 16, "finer fog") && Overwrite(game + At(0x1bd6701), always)) {
        Log("the light in the fog has 48 slices");
    }
}

/// GFX-GT7-710 (SHADGT_VR_CROWD): in stereo the game takes no more than 0.6 of the spectators a stand asks for
/// (0x33e312f) and thins them out besides (0x33da2a0), which it does not do on a monitor. 0: as the game does,
/// 1: as many as on a monitor, 2: not thinned out either.
void FullStands(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_CROWD");
    const int wanted = env && *env ? std::atoi(env) : 0;
    static constexpr std::array<u8, 6> cut{0x0f, 0x85, 0x2a, 0x1e, 0x00, 0x00};
    static constexpr std::array<u8, 9> thin{0x75, 0x07, 0x41, 0x8b, 0x96, 0xf0, 0x03, 0x00, 0x00};
    if (wanted < 1 || !Matches(game, 0x33e12ff, cut, "the crowd's share") || !Matches(game, 0x33da2a0, thin, "the crowd's thinning")) {
        return;
    }
    const auto nops = [&](u64 where, size_t size) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        std::memset(p, 0x90, size);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    nops(0x33e12ff, cut.size());
    if (wanted > 1) nops(0x33da2a0, 2);
    Log("the stands are as full as on a monitor%s", wanted > 1 ? ", and not thinned out" : "");
}

bool PutCode(u8* p, std::span<const u8> bytes) {
    DWORD old = 0;
    if (!VirtualProtect(p, bytes.size(), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(p, bytes.data(), bytes.size());
    VirtualProtect(p, bytes.size(), old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, bytes.size());
    return true;
}

/// GFX-GT7-731 (SHADGT_VR_GRASS): in stereo the game takes the course's grass_emit_coef_VR (view settings +0x154): from
/// 0 up it replaces the density of the near grass, and the bands behind get none (0x23bc4ce). On a monitor it is -1, not
/// used. 1: -1 in stereo too, where the course is updated (0x23a446f) and where its grass is loaded (0x2248e95). Above 1
/// (test, up to 1.5): that density as well; the game takes no more than 1 a patch, the room for all the blades is not known.
/// The monitor's rule has one more factor from the grass's file (0x23bb7ea): below the VR value, the near grass gets thinner.
float g_thick_grass{}; ///< the density for stereo, 0: the game's own
void FullGrass(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_GRASS");
    const float wanted = env && *env ? std::strtof(env, nullptr) : 0.0f;
    static constexpr std::array<u8, 6> update{0x0f, 0x84, 0xa7, 0x31, 0x00, 0x00};
    static constexpr std::array<u8, 6> load{0x0f, 0x84, 0xdd, 0x00, 0x00, 0x00};
    static constexpr std::array<u8, 6> nop{0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00};
    if (!(wanted >= 1.0f) || !Matches(game, 0x23a446f, update, "the grass's share") ||
        !Matches(game, 0x2248e95, load, "the loaded grass's share")) {
        return;
    }
    if (!PutCode(game + At(0x23a446f), nop) || !PutCode(game + At(0x2248e95), nop)) return;
    g_thick_grass = wanted > 1.0f ? std::min(wanted, 1.5f) : 0.0f;
    Log("the grass is as on a monitor, density %g", g_thick_grass > 0.0f ? g_thick_grass : 1.0f);
}

/// Once a picture: the density of the game's preset (0x5906d40 -> +0x184) in stereo, its own value again outside.
/// The game compares it itself and sets its grass up anew (0x23a44af).
void ThickGrass() {
    if (g_thick_grass <= 0.0f || !g_game) return;
    u8* const preset = *reinterpret_cast<u8**>(g_game + At(0x5906d40));
    if (!preset) return;
    static u8* held{};
    static float own{};
    float now;
    std::memcpy(&now, preset + 0x184, sizeof(now));
    if (InStereo()) {
        if (now == g_thick_grass) return;
        own = now, held = preset;
        std::memcpy(preset + 0x184, &g_thick_grass, sizeof(now));
    } else if (std::exchange(held, nullptr) == preset && now == g_thick_grass) {
        std::memcpy(preset + 0x184, &own, sizeof(own));
    }
}

/// GFX-GT7-731 (SHADGT_VR_TREES=1): a Pro on a 1080p screen takes the trees' distances ending in _hs (view settings +0xec,
/// +0xfc, +0x10c) where they are above 0; in stereo never (0x23a3dea). Now any Pro does. Compare two starts of the game.
void FarTrees(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_TREES");
    static constexpr std::array<u8, 4> ask{0x34, 0x01, 0x84, 0xc2}; // xor al, 1; test dl, al
    static constexpr std::array<u8, 4> yes{0xb0, 0x01, 0x31, 0xd2}; // mov al, 1; xor edx, edx
    if (!env || env[0] != '1' || !Matches(game, 0x23a3dea, ask, "the trees' distances")) return;
    if (PutCode(game + At(0x23a3dea), yes)) Log("the trees take the Pro's distances");
}

/// GFX-GT7-732 (SHADGT_VR_MIRROR_GLARE=1): the glare of lamps is left out of the car's mirrors in stereo only
/// (0x24e9630); now they have it as on a monitor, where the course wants it there (0x63c07e2).
void MirrorGlare(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_MIRROR_GLARE");
    static constexpr std::array<u8, 16> ask{0x80, 0x7c, 0x24, 0x34, 0x00, 0x74, 0x16, 0x80,
                                            0x3d, 0xca, 0x5f, 0xdf, 0x03, 0x01, 0x75, 0x0d};
    static constexpr std::array<u8, 1> always{0xeb}; // je -> jmp
    if (!env || env[0] != '1' || !Matches(game, 0x24e9630, ask, "the mirrors' glare")) return;
    if (PutCode(game + At(0x24e9635), always)) Log("the mirrors show the glare of lamps");
}

/// GFX-GT7-732 (SHADGT_VR_FAR_HEADLIGHTS=1): seen from the cockpit, other cars' headlights light the road less far (course
/// +0x1a04, +0x1a08) than seen from outside (+0x1a24, +0x1a28), and in stereo the second value may be 0 (0x235dc34).
/// Now the cockpit has the outside view's values, in stereo too.
void FarHeadlights(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_FAR_HEADLIGHTS");
    static constexpr std::array<u8, 8> first{0xc5, 0xfa, 0x10, 0x81, 0x04, 0x1a, 0x00, 0x00};
    static constexpr std::array<u8, 8> second{0xc5, 0xfa, 0x10, 0x81, 0x08, 0x1a, 0x00, 0x00};
    static constexpr std::array<u8, 6> none{0x0f, 0x84, 0x95, 0xfc, 0xff, 0xff};
    static constexpr std::array<u8, 8> far_first{0xc5, 0xfa, 0x10, 0x81, 0x24, 0x1a, 0x00, 0x00};
    static constexpr std::array<u8, 8> far_second{0xc5, 0xfa, 0x10, 0x81, 0x28, 0x1a, 0x00, 0x00};
    const std::array<u8, 6> keep{0x90, 0xe9, u8(Is173() ? 0xbc : 0x95), 0xfc, 0xff, 0xff}; // je -> jmp
    if (!env || env[0] != '1' || !Matches(game, 0x235db91, first, "the other cars' headlights") ||
        !Matches(game, 0x235db9e, second, "the other cars' headlights") ||
        !Matches(game, 0x235dc34, none, "the other cars' headlights in VR")) {
        return;
    }
    if (PutCode(game + At(0x235db91), far_first) && PutCode(game + At(0x235db9e), far_second) && PutCode(game + At(0x235dc34), keep)) {
        Log("the other cars' headlights reach as far as from outside");
    }
}

/// GFX-GT7-732 (SHADGT_VR_SMOOTH_WET=1): some courses turn their smooth road meshes off in stereo when it is wet
/// (course +0x19c2, disableSmoothMeshIfVRWet, asked in three places); now they stay.
void SmoothWet(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_SMOOTH_WET");
    static constexpr std::array<u8, 6> one{0x0f, 0x85, 0xb6, 0x02, 0x00, 0x00};
    static constexpr std::array<u8, 6> two{0x0f, 0x85, 0x3c, 0x02, 0x00, 0x00};
    static constexpr std::array<u8, 6> three{0x0f, 0x85, 0x5b, 0x03, 0x00, 0x00};
    static constexpr std::array<u8, 6> nop{0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00};
    if (!env || env[0] != '1' || !Matches(game, 0x23d73f4, one, "the wet road's meshes") ||
        !Matches(game, 0x23d786f, two, "the wet road's meshes") ||
        (!Is173() && !Matches(game, 0x276f152, three, "the wet road's meshes"))) { // 1.73 calls the second one there
        return;
    }
    if (PutCode(game + At(0x23d73f4), nop) && PutCode(game + At(0x23d786f), nop) && (Is173() || PutCode(game + At(0x276f152), nop))) {
        Log("smooth meshes in the wet too");
    }
}

/// GFX-GT7-732 (SHADGT_VR_DARK_GAIN, in stops): how far the game may brighten a dark place, Tokyo's tunnel by day, in
/// stereo. Two limits hold its gain: the exposure's maxCameraGainEV (read at 0x1bffc56), and a second one around a slower
/// gain (0x1bf4d99), for which stereo has its own range and offset (0x632f734: 1.5, 0x632f738: -1 stop). Both ceilings
/// rise by this much; the floors stay, so bright places are as before.
struct DarkGainPlace {
    float stops;        ///< added to maxCameraGainEV
    float pad[3];
    float times[4];     ///< 2^stops, for the second ceiling
    u8 *effects, *set;  ///< development builds: the post-effects and the exposure in use, when last set up
};
DarkGainPlace* g_dark_gain{};
float DarkGainWanted() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_DARK_GAIN");
        const float stops = env && *env ? std::strtof(env, nullptr) : 0.0f;
        return stops > 0.0f ? std::min(stops, 4.0f) : 0.0f;
    }();
    return wanted;
}
void DarkGain(Native::NearCode& code, u8* game) {
#ifndef RYGT_VR_DEV
    if (DarkGainWanted() <= 0.0f) return;
#else
    if (DarkGainWanted() <= 0.0f && !std::getenv("SHADGT_VR_TEST")) return; // the words need it
#endif
    static constexpr std::array<u8, 7> most{0xc4, 0xc1, 0x7a, 0x10, 0x44, 0x24, 0x30}; // vmovss xmm0, [r12 + 0x30]
    static constexpr std::array<u8, 8> ceiling{0xc5, 0xe0, 0x59, 0xf8,                 // vmulps xmm7, xmm3, xmm0
                                               0xc5, 0x68, 0x59, 0xc8};                // vmulps xmm9, xmm2, xmm0
    if (!Matches(game, 0x1bffc56, most, "the exposure's limit") || !Matches(game, 0x1bf4d99, ceiling, "the gain's ceiling")) {
        return;
    }
    u8* const cave = code.Alloc(192);
    if (!cave) return;
    auto* const place = reinterpret_cast<DarkGainPlace*>(cave);
    *place = {.times = {1.0f, 1.0f, 1.0f, 1.0f}};
    u8* at = cave + 128; // away from the values, which change
    const auto put = [&](std::span<const u8> bytes) { for (u8 b : bytes) *at++ = b; };
    const auto rel = [&](const void* to) {
        const s32 d = s32(static_cast<const u8*>(to) - (at + 4));
        std::memcpy(at, &d, 4);
        at += 4;
    };
    // Neither may change the flags: the game tests them behind both places.
    const u8* const go_most = at;
#ifdef RYGT_VR_DEV
    put(std::array<u8, 3>{0x48, 0x89, 0x1d}), rel(&place->effects); // mov [effects], rbx
    put(std::array<u8, 3>{0x4c, 0x89, 0x25}), rel(&place->set);     // mov [set], r12
#endif
    put(most);
    put(std::array<u8, 4>{0xc5, 0xfa, 0x58, 0x05}), rel(&place->stops); // vaddss xmm0, xmm0, [stops]
    *at++ = 0xe9, rel(game + At(0x1bffc5d));
    const u8* const go_ceiling = at;
    put(ceiling);
    put(std::array<u8, 4>{0xc5, 0xc0, 0x59, 0x3d}), rel(place->times); // vmulps xmm7, xmm7, [times]
    *at++ = 0xe9, rel(game + At(0x1bf4da1));
    FlushInstructionCache(GetCurrentProcess(), cave, 192);
    const auto jump = [&](u64 where, size_t size, const u8* to) {
        std::array<u8, 8> bytes;
        bytes.fill(0x90);
        const s32 d = s32(to - (game + At(where) + 5));
        bytes[0] = 0xe9;
        std::memcpy(bytes.data() + 1, &d, 4);
        return PutCode(game + At(where), std::span{bytes}.first(size));
    };
    if (!jump(0x1bffc56, most.size(), go_most) || !jump(0x1bf4d99, ceiling.size(), go_ceiling)) return;
    g_dark_gain = place;
    if (DarkGainWanted() > 0.0f) Log("dark places may be %g stops brighter", DarkGainWanted());
}

#ifdef RYGT_VR_DEV
/// DIAG-GT7-942, the second part: who makes a picture as large as the wet road's. 1.73 only.
using PictureMake = u64(PS4_SYSV_ABI*)(void*, const u32*);
PictureMake g_picture_make{};
u64 PS4_SYSV_ABI PictureMakeHook(void* picture, const u32* spec) {
    const u32 width = spec[1], height = spec[2], slices = spec[6], format = spec[7];
    const u64 made = g_picture_make(picture, spec);
    if (width != 512 || height != 256) return made;
    static std::mutex mutex;
    static std::vector<std::array<u64, 4>> seen;
    std::array<u64, 14> from{};
    const u64* const stack = static_cast<const u64*>(__builtin_frame_address(0));
    MEMORY_BASIC_INFORMATION held{};
    if (!VirtualQuery(stack, &held, sizeof(held))) return made;
    const u32 words = static_cast<u32>(std::min<u64>(900, (reinterpret_cast<u64>(held.BaseAddress) + held.RegionSize - reinterpret_cast<u64>(stack)) / 8));
    for (u32 i = 0, found = 0; i < words && found < from.size(); ++i) {
        const u8* const at = reinterpret_cast<const u8*>(stack[i]);
        if (at < g_game + 0x400000 || at >= g_game + 0x3f00000 || (at[-5] != 0xe8 && at[-2] != 0xff && at[-3] != 0xff && at[-6] != 0xff)) continue;
        from[found++] = u64(at - g_game);
    }
    {
        std::scoped_lock lock{mutex};
        const std::array<u64, 4> key{u64{format} << 32 | slices, from[0], from[1], from[2]};
        if (seen.size() > 300 || std::ranges::find(seen, key) != seen.end()) return made;
        seen.push_back(key);
    }
    std::string text;
    for (const u64 at : from) {
        char one[24];
        std::snprintf(one, sizeof(one), " %llx", static_cast<unsigned long long>(at));
        text += one;
    }
    Log("[picture] 512x256x%u format %#x mips %u stereo %d | from%s", slices, format, spec[5], InStereo() ? 1 : 0, text.c_str());
    return made;
}
void TellPools(Native::NearCode& code, u8* exe_base) {
    const char* const env = std::getenv("SHADGT_DIAG_VIEWS");
    if (!env || env[0] != '1' || !Is173()) return;
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    g_picture_make = reinterpret_cast<PictureMake>(Native::HookEntry(code, exe_base, 0xaffa50, entry, reinterpret_cast<void*>(&PictureMakeHook), "GT7 picture make"));
}
#endif

/// GFX-GT7-941 (SHADGT_VR_WET_MIRROR, times the size; 2 unless set, 1: as the game has it): on a wet road the game draws the scene once more,
/// upside down, and the road and its puddles look into that picture and smaller, softer copies of it. Its target has room for
/// 1024x512 an eye, but a limit of the scene (0: none) holds it at 512x256: one of its pixels is some 15x30 of the sharp view's,
/// blocks in every puddle. 0x37dd500 (1.73) takes the smallest of the target's size and the limits, for the picture itself and for
/// what reads it: there the scene's limit is raised. 1.73 only.
using MirrorSize = void(PS4_SYSV_ABI*)(void*, u8*, u8*, u32*, u32*, u32, u32, float);
MirrorSize g_mirror_size{};
float g_mirror_scale = 1.0f; // set once, before the hook
u32 WetViewWidth() {
    return InStereo() ? static_cast<u32>(512 * g_mirror_scale) : 512u;
}
void PS4_SYSV_ABI MirrorSizeHook(void* made, u8* view, u8* target, u32* width, u32* height, u32 plain, u32 mips, float bias) {
    if (*width == 512 && *height == 256 && InStereo() && Ab::Side('W')) {
        *width = static_cast<u32>(512 * g_mirror_scale);
        *height = static_cast<u32>(256 * g_mirror_scale);
    }
    g_mirror_size(made, view, target, width, height, plain, mips, bias);
}
void LargerWetMirror(Native::NearCode& code, u8* exe_base) {
    const char* const env = std::getenv("SHADGT_VR_WET_MIRROR");
    const float scale = env && *env ? std::strtof(env, nullptr) : 2.0f;
    if (!(scale > 1.0f) || !Is173()) return;
    if (scale != 1.5f && scale != 2.0f) {
        Log("SHADGT_VR_WET_MIRROR takes 1, 1.5 or 2: the wet road's mirrored view keeps its size");
        return;
    }
    g_mirror_scale = scale;
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    g_mirror_size = reinterpret_cast<MirrorSize>(Native::HookEntry(code, exe_base, 0x37dd500, entry, reinterpret_cast<void*>(&MirrorSizeHook), "GT7 wet road mirror"));
    if (g_mirror_size) Log("the wet road's mirrored view is up to %ux%u an eye", static_cast<u32>(512 * scale), static_cast<u32>(256 * scale));
}

#ifdef RYGT_VR_DEV
/// The word "gainlog": once a second, what holds the game's gain. Only right after the game set its effects up, so
/// their memory is still there.
void LogGain() {
    u8* const effects = std::atomic_ref{g_dark_gain->effects}.exchange(nullptr);
    u8* const set = std::atomic_ref{g_dark_gain->set}.load();
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();
    if (!effects || set < effects || set > effects + 0x4000 || !Dev("gainlog") || now - last < std::chrono::seconds(1)) return;
    last = now;
    const auto f = [](const u8* p, u32 o) { float v; std::memcpy(&v, p + o, 4); return v; };
    s32 mix;
    std::memcpy(&mix, set + 0x68, 4);
    const bool vr = g_game[kVrOn] != 0;
    const float vr_range = f(g_game, At(0x632f734)), vr_offset = f(g_game, At(0x632f738));
    const float range = vr ? vr_range : f(set, 0xa4), offset = vr ? vr_offset : f(set, 0xd0);
    Log("gain: stereo %d, %g stops more; exposure: aim %g inside %g, speed %g, gain EV %g to %g, start %g, mix %d: %g %g %g %g",
        int(InStereo()), g_dark_gain->stops, f(set, 0xc), f(set, 0x10), f(set, 0x14), f(set, 0x34), f(set, 0x30),
        f(set, 0x38), mix, f(set, 0x6c), f(set, 0x70), f(set, 0x74), f(set, 0x78));
    Log("gain, second limit: on %u, range %g (VR %g), offset %g (VR %g), aim %g, EV %g to %g, correction %g", set[0x94],
        f(set, 0xa4), vr_range, f(set, 0xd0), vr_offset, f(set, 0xb0), f(set, 0xb8), f(set, 0xb4), f(set, 0xa8));
    u8* eye{}; // the adaptation
    std::memcpy(&eye, effects + 0x1938, 8);
    if (!eye) return;
    const float slow = f(eye, 0x444);
    Log("gain in use %g; aimed at %g; second limit %g to %g around %g; light mixed %g, seen %g, for the limit %g; around %g, "
        "sun %g, near %g",
        f(effects, 0x2e50), f(eye, 0x434), slow * std::exp2(offset - range),
        slow * std::exp2(offset + range + g_dark_gain->stops), slow, f(eye, 0x454), f(eye, 0x464), f(eye, 0x478),
        f(effects, 0x2ea4), f(effects, 0x2eb0), f(effects, 0x2ebc));
}
#endif

/// Once a picture. The words "gain1" and "gain2" stand for 1 and 2 stops.
void SetDarkGain() {
    if (!g_dark_gain || !g_game) return;
    const float stops = !InStereo() ? 0.0f : Dev("gain2") ? 2.0f : Dev("gain1") ? 1.0f : DarkGainWanted();
    if (stops != g_dark_gain->stops) {
        g_dark_gain->stops = stops;
        std::ranges::fill(g_dark_gain->times, std::exp2(stops));
    }
#ifdef RYGT_VR_DEV
    LogGain();
#endif
}

/// PERF-GT7-734 (SHADGT_VR_WET_ROAD): the game's own disableSmoothMeshIfVRWet, the course's byte +0x19c2. Its three
/// readers are reached in stereo only, and in what is taken to be the wet; 1: they act as if every course had it set.
/// SHADGT_VR_SMOOTH_WET=1 (GFX-GT7-732) goes past all three: with both on, that one counts.
void WetRoad(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_WET_ROAD");
    if (!env || env[0] != '1') return;
    static constexpr std::array<u8, 13> first{0x80, 0xba, 0xc2, 0x19, 0x00, 0x00, 0x00, 0x74, 0x04, 0xc5, 0xf8, 0x28, 0xc1};
    static constexpr std::array<u8, 17> third{0x80, 0xbf, 0xc2, 0x19, 0x00, 0x00, 0x00, 0x0f, 0x84,
                                              0x81, 0xfc, 0xff, 0xff, 0xc5, 0xf8, 0x28, 0xc1};
    if (!Matches(game, 0x23d76cf, first, "the wet road (1)") || !Matches(game, 0x23d7ad0, first, "the wet road (2)") ||
        (!Is173() && !Matches(game, 0x276f4ca, third, "the wet road (3)"))) { // 1.73 calls the second one there
        return;
    }
    const auto nops = [&](u64 where, size_t size) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return false;
        std::memset(p, 0x90, size);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
        return true;
    };
    if (nops(0x23d76d6, 2) && nops(0x23d7ad7, 2) && (Is173() || nops(0x276f4d1, 6))) Log("no smooth meshes in the wet, on any course");
}

/// GFX-GT7-363 (SHADGT_VR_GAME_TAA, test): the game's own temporal anti-aliasing in VR. Its post-effect
/// setup (from 0x1bfdd80) keeps the mode at 0 in stereo (je at 0x1bfe7e8) and clears the history
/// flag, record +0x5f9 (and r12b, !VR, at 0x1bfdf9d); 1 undoes both, 2 also the flag +0x5fa (0x1bfdfa0);
/// 3 the mode only (+0x5f9 = 1 takes a scaled path without the pass: 1 and 2 lose it everywhere).
void GameTaa(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_GAME_TAA");
    if (!env || env[0] < '1' || env[0] > '3') return;
    static constexpr std::array<u8, 22> mode{0x80, 0x3d, 0x2d, 0x0e, 0x6e, 0x04, 0x01, 0x8a, 0x54, 0x24, 0x4c,
                                             0x75, 0x09, 0x80, 0x3d, 0x21, 0x0e, 0x6e, 0x04, 0x00, 0x74, 0x28};
    static constexpr std::array<u8, 6> flags{0x45, 0x20, 0xfc, 0x44, 0x20, 0xf8};
    if (!Matches(game, 0x1bfe7d4, mode, "the anti-aliasing's mode") ||
        !Matches(game, 0x1bfdf9d, flags, "the anti-aliasing's flags")) {
        return;
    }
    const auto nops = [&](u64 where, size_t size) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        std::memset(p, 0x90, size);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    nops(0x1bfe7e8, 2);
    if (env[0] != '3') nops(0x1bfdf9d, 3);
    if (env[0] == '2') nops(0x1bfdfa0, 3);
    Log("the game's anti-aliasing is on in VR (%c)", env[0]);
}

#ifdef RYGT_VR_DEV
/// GFX-GT7-731: the game's switches the course's values go with. hs trees: on a Pro without 4K, in stereo with SHADGT_VR_TREES=1.
void LogGameValues(const char* when) {
    if (!g_game) return;
    const u8* const preset = *reinterpret_cast<u8**>(g_game + At(0x5906d40));
    float density = -1.0f;
    if (preset) std::memcpy(&density, preset + 0x184, sizeof(density));
    Log("game values %s: stereo %d, Pro %u, 4K %u, glare %u, in mirrors %u, grass density %g row %d", when, int(InStereo()),
        g_game[At(0x62df250)], g_game[At(0x62e5518)], g_game[At(0x63c07e1)], g_game[At(0x63c07e2)], density, preset ? preset[0x188] : -1);
}

/// The course's values for both consoles, whenever the course has changed.
void LogCourseValues() {
    u8* const a = g_course_misc.load(); u8* const b = g_course_limits.load();
    if (!a || !b) return;
    u8 *misc{}, *course{};
    std::memcpy(&misc, a, 8), std::memcpy(&course, b, 8);
    static u8 *last_misc{}, *last_course{};
    static u32 later{}; // some of the game's switches are set after the course; only pictures in stereo count
    if (later != 0 && InStereo() && --later == 0) LogGameValues("600 stereo pictures on");
    if (!misc || !course || (misc == last_misc && course == last_course)) return;
    last_misc = misc, last_course = course;
    Log("course flags: +0x19c2 %u, +0x19c3 %u", course[0x19c2], course[0x19c3]); // PERF-GT7-734
    const auto f = [&](u32 o) { float v; std::memcpy(&v, misc + o, 4); return v; };
    s32 l[2]; std::memcpy(l, course + 0x1abc, 8);
    Log("course values: texture distance PS4 %g PS5 %g, aggressive %u, limit PS4 %d PS5 %d, VR Pro detail of PS4 %u, "
        "detail flat %g env %g VR %g VR Pro %g, adjust %g next-gen %g %g, smooth %g, shadow VR %g %g %g %g, shadow %g %g %g %g %g %g %g %g",
        f(0x16c), f(0x168), misc[0x170], l[0], l[1], misc[0x1a4], f(0x740), f(0x750), f(0x760), f(0x770), f(0x780),
        f(0x784), f(0x788), f(0x134), f(0x63c), f(0x640), f(0x644), f(0x648), f(0x6ac), f(0x6b0), f(0x6b4), f(0x6b8),
        f(0x6bc), f(0x6c0), f(0x6c4), f(0x6c8));
    // GFX-GT7-731: a line holds 511 characters.
    const auto c = [&](u32 o) { return u32(course[o]); };
    const auto cf = [&](u32 o) { float v; std::memcpy(&v, course + o, 4); return v; };
    Log("course grass and trees: grass VR %g; trees far %g hs %g, 1 %g, 2 %g; cube far %g hs %g, 1 %g, 2 %g; mirror far %g "
        "hs %g, 1 %g, 2 %g; fewer in the cube %u; cube near %g far %g world %g",
        f(0x154), f(0xe8), f(0xec), f(0xf0), f(0xf4), f(0xf8), f(0xfc), f(0x100), f(0x104), f(0x108), f(0x10c), f(0x110),
        f(0x114), misc[0x118], f(0x18), f(0x1c), f(0x20));
    Log("course switches: smooth meshes off in the wet %u (%u), shadow VR %u, virtual probe VR %u Pro %u, photo detail %u, "
        "reflection %u %u %u %u %u %u %u %u %u",
        c(0x19c2), c(0x19c3), c(0x1ab0), c(0x1ab1), c(0x1ab2), c(0x1ad0), c(0x18e4), c(0x18e5), c(0x18e6), c(0x18e7),
        c(0x18e8), c(0x18e9), c(0x18ea), c(0x18eb), c(0x18ec));
    Log("course car lights: %u %u %u %u; %g %g %g %g, %g %g %g %g, %g %g %g %g, %g %g %g %g", c(0x19f0), c(0x19f1),
        c(0x19f2), c(0x19f3), cf(0x19f4), cf(0x19f8), cf(0x19fc), cf(0x1a00), cf(0x1a04), cf(0x1a08), cf(0x1a0c),
        cf(0x1a10), cf(0x1a14), cf(0x1a18), cf(0x1a1c), cf(0x1a20), cf(0x1a24), cf(0x1a28), cf(0x1a2c), cf(0x1a30));
    LogGameValues("at the course");
    later = 600;
}
#endif

namespace {
int MonitorEvery() {
    static const int every = [] {
        const char* const env = std::getenv("SHADGT_VR_MONITOR_EVERY");
        return env && *env ? std::atoi(env) : 1;
    }();
    return every;
}
#ifdef RYGT_VR_DEV
std::atomic<bool> g_monitor_turn{}; ///< RYGT_TEST_MONITOR: with its picture now
#endif
} // namespace

bool MonitorHidden() {
#ifdef RYGT_VR_DEV
    if (g_monitor_turn.load(std::memory_order_relaxed)) return false;
#endif
    return MonitorEvery() == 0 && g_running.load(std::memory_order_relaxed);
}

bool MonitorPictureDue() {
    SetDarkGain(); // GFX-GT7-732
#ifdef RYGT_VR_DEV
    LogCourseValues();
#endif
#ifdef RYGT_VR_DEV
    if (static const bool turns = std::getenv("RYGT_TEST_MONITOR") != nullptr; turns && g_running.load(std::memory_order_relaxed) && g_game && g_game[kVrOn] != 0) {
        // DIAG-GT7-317: 3 s with the monitor's picture, 3 s as asked, the first half second of each not counted
        using Clock = std::chrono::steady_clock;
        static const auto begun = Clock::now();
        static std::array<u64, 2> counted{}, squares{}, stretches{};
        static u64 now_in = 0, last = 0;
        const double t = std::chrono::duration<double>(Clock::now() - begun).count();
        const u64 stretch = static_cast<u64>(t / 3.0);
        const u32 side = (stretch + 1) / 2 % 2; // with, without, without, with
        if (stretch != last) {
            if (last > 4 && now_in > 100) {
                const u32 was = (last + 1) / 2 % 2;
                counted[was] += now_in, squares[was] += now_in * now_in, ++stretches[was];
                if (stretch % 4 == 0 && stretches[0] > 1 && stretches[1] > 1) {
                    const auto mean = [&](u32 i) { return double(counted[i]) / stretches[i] / 2.5; };
                    const auto error = [&](u32 i) { const double n = double(stretches[i]), m = double(counted[i]) / n; return std::sqrt(std::max(0.0, double(squares[i]) / n - m * m) / n) / 2.5; };
                    std::fprintf(stderr, "[monitor] with its picture %.1f/s (+-%.1f), as asked %.1f/s (+-%.1f), %llu stretches\n", mean(0), error(0), mean(1), error(1), (unsigned long long)(stretches[0] + stretches[1]));
                }
            }
            last = stretch, now_in = 0;
        }
        if (t - double(stretch) * 3.0 > 0.5) ++now_in;
        g_monitor_turn.store(side == 0, std::memory_order_relaxed);
        if (side == 0) return true;
    }
#endif
    const int every = MonitorEvery();
    static std::atomic<u32> pictures{};
    if (every <= 1 || !g_running.load(std::memory_order_relaxed) || !g_game || g_game[kVrOn] == 0) {
        return true;
    }
    return pictures.fetch_add(1, std::memory_order_relaxed) % u32(every) == 0;
}

/// PERF-GT7-307: on a processor with two or more level 3 caches of 16 threads each (a Ryzen with two
/// dies) the process keeps to one of them while a race is in the headset: the game, the recorder and
/// the threads behind it pass every draw along, and across the caches that took a quarter of the rate
/// (9950X3D2, race start: 64 pictures/s on the second half, 55 on the first, 52 on both).
/// SHADGT_VR_CPU_HALF: 0 off, 1, 2... that cache; else the largest, of equals the last (the first takes
/// most interrupts and other programs' threads).
/// PERF-GT7-314: the same by CPU sets, which a thread can leave: the ones that mostly spin until a time
/// comes and share nothing with a frame get the other processors. 0: as it was.
void UseCpuHalfButHelpers(DWORD_PTR half) {
    ULONG bytes = 0;
    GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    std::vector<u8> buffer(bytes);
    if (bytes == 0 || !GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), bytes,
                                                  &bytes, GetCurrentProcess(), 0)) {
        return;
    }
    g_recorder_core.LetGo();
    g_places.LetGo();
    std::vector<ULONG> ours, others;
    std::vector<std::pair<u32, ULONG>> cores; // of ours: physical core, set
    u32 others_last = 0;                      // the last core of the others
    for (ULONG at = 0; at < bytes;) {
        const auto& entry = *reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + at);
        if (entry.Size == 0) {
            break;
        }
        const bool one = half >> entry.CpuSet.LogicalProcessorIndex & 1;
        (one ? ours : others).push_back(entry.CpuSet.Id);
        if (one) {
            cores.emplace_back(entry.CpuSet.CoreIndex, entry.CpuSet.Id);
        } else {
            others_last = std::max<u32>(others_last, entry.CpuSet.CoreIndex);
        }
        at += entry.Size;
    }
    if (half == 0) {
        ours.clear(), others.clear(), cores.clear(); // no selection
    }
    std::map<u32, std::vector<ULONG>, std::greater<>> by_core; // the last core first
    for (const auto& [core, id] : cores) by_core[core].push_back(id);
    const bool places = ThreadPlaces::Wanted() && RecorderCoreMode() < 0 && by_core.size() >= 8 && cores.size() >= 16 && others.size() >= 16;
    if (places) {
        g_places.game = others, g_places.half = ours;
    }
    if (!places && RecorderCoreMode() != 0 && cores.size() >= 16) {
        const u32 last = std::ranges::max(cores).first;
        auto& plan = g_recorder_core;
        plan.all = ours;
        for (const auto& [core, id] : cores) {
            (core == last ? plan.core : plan.less).push_back(id);
        }
        if (plan.core.size() != 2) {
            plan.core.clear(); // one processor a core: nothing shares it
        }
    }
    const bool set = SetProcessDefaultCpuSets(GetCurrentProcess(), ours.empty() ? nullptr : ours.data(), ULONG(ours.size()));
    if (!places && ThreadPlaces::BuildersMode() != 0) Common::SetCompileHome({}); // PERF-GT7-1184: the race is over
    std::vector<bool> taken(by_core.size()); // from the last core down
    u32 moved = 0;
    Common::ForEachProcessThread(
        THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_LIMITED_INFORMATION, [&](void* thread, unsigned long) {
            // PERF-GT7-391: the last four are the renderer's: they wait for the card or the headset (the first of
            // them spinning, 74 % of a processor at a race start) and touch little of a frame's data.
            static constexpr std::array<std::wstring_view, 8> Helpers{
                L"SDLTimer", L"SceSndzAudioOutMain", L"TmBluetoothMainThread", L"FANAP",
                L"shadGT:GpuSchedPriorityPendingOpsRunner", L"shadGT:AsyncComputeFences", L"shadGT:PresentThread",
                L"shadGT:VR"};
            PWSTR name = nullptr;
            const bool named = SUCCEEDED(GetThreadDescription(thread, &name)) && name;
            const auto place = !places || !named ? ThreadPlaces::kPlaces.end()
                                                 : std::ranges::find(ThreadPlaces::kPlaces, std::wstring_view{name}, &ThreadPlaces::Place::name);
            if (place != ThreadPlaces::kPlaces.end()) {
                HANDLE own = nullptr;
                std::vector<ULONG> sets;
                u32 at = 0;
                for (const auto& [core, ids] : by_core) {
                    if (at >= place->first && at < place->first + place->count) sets.insert(sets.end(), ids.begin(), ids.end());
                    ++at;
                }
                if (DuplicateHandle(GetCurrentProcess(), thread, GetCurrentProcess(), &own, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                    g_places.threads.emplace_back(own, std::move(sets));
                    if (place->count == 1) taken[place->first] = true;
                }
            } else if (places && named && LoopFirst() == 2 && std::wstring_view{name} == L"shadGT:VR") { // PERF-GT7-1186
                std::vector<ULONG> sets;
                u32 at = 0;
                for (const auto& [core, ids] : by_core) {
                    if (at++ >= 4) sets.insert(sets.end(), ids.begin(), ids.end());
                }
                moved += SetThreadSelectedCpuSets(thread, sets.data(), ULONG(sets.size())) != 0;
            } else if (named &&
                std::ranges::find(Helpers, std::wstring_view{name}) != Helpers.end()) {
                moved += SetThreadSelectedCpuSets(thread, others.empty() ? nullptr : others.data(), ULONG(others.size())) != 0;
            } else if (name && std::wstring_view{name} == L"shadGT:GpuRecorder") {
                DuplicateHandle(GetCurrentProcess(), thread, GetCurrentProcess(), &g_recorder_core.recorder, 0, FALSE,
                                DUPLICATE_SAME_ACCESS);
            }
            LocalFree(name);
            return false;
        });
    if (places) {
        u32 at = 0;
        // PERF-GT7-1184: the compile cores are the processor's last ones. On a 7950X3D or 9950X3D the renderer has the first half, with the
        // larger cache: there the builders share nothing with it as it is.
        const bool overlap = by_core.begin()->first > others_last;
        for (const auto& [core, ids] : by_core) {
            if (!taken[at++] && overlap) g_places.free.insert(g_places.free.end(), ids.begin(), ids.end());
        }
        g_places.Set(true);
        Log("%zu threads of the renderer on cores of their own, the game on the other half", g_places.threads.size());
    } else if (half != 0 && RecorderCoreMode() != 0) { // by trial: on at first
        g_recorder_core.Set(true);
    }
    Log("CPU half %#llx by CPU sets: %s, %u helper threads %s, the recorder %s", static_cast<unsigned long long>(half),
        set ? "set" : "refused", moved, half ? "on the other one" : "let go", g_recorder_core.own ? "on a core of its own" : "among the others");
}

void UseOneCpuHalf(bool one) {
    static const std::pair<DWORD_PTR, DWORD_PTR> masks = []() -> std::pair<DWORD_PTR, DWORD_PTR> { // one, as it was
        const char* const env = std::getenv("SHADGT_VR_CPU_HALF");
        const int wanted = env && *env ? std::atoi(env) : -1;
        DWORD_PTR process = 0, system = 0;
        if (wanted == 0 || GetActiveProcessorGroupCount() != 1 ||
            !GetProcessAffinityMask(GetCurrentProcess(), &process, &system) || process != system) {
            return {}; // off, over 64 processors, or limited from outside
        }
        DWORD bytes = 0;
        GetLogicalProcessorInformationEx(RelationCache, nullptr, &bytes);
        std::vector<u8> buffer(bytes);
        if (bytes == 0 || !GetLogicalProcessorInformationEx(
                RelationCache, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &bytes)) {
            return {};
        }
        std::vector<std::pair<DWORD_PTR, DWORD>> caches;
        for (DWORD at = 0; at < bytes;) {
            const auto& entry = *reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + at);
            if (entry.Size == 0) {
                break;
            }
            if (entry.Relationship == RelationCache && entry.Cache.Level == 3) {
                caches.emplace_back(entry.Cache.GroupMask.Mask & process, entry.Cache.CacheSize);
            }
            at += entry.Size;
        }
        std::ranges::sort(caches);
        DWORD_PTR best = 0;
        DWORD size = 0;
        for (size_t i = 0; i < caches.size(); ++i) {
            if (caches.size() > 1 && std::popcount(caches[i].first) >= 16 &&
                (wanted > 0 ? i + 1 == size_t(wanted) : caches[i].second >= size)) {
                best = caches[i].first, size = caches[i].second;
            }
        }
        return {best, process};
    }();
    static bool applied = false; // the headset's thread only
    if (masks.first == 0 || one == applied) {
        return;
    }
    static const bool helpers_away = [] { // PERF-GT7-314
        const char* const env = std::getenv("SHADGT_VR_HELPERS_AWAY");
        return env && env[0] == '1';
    }();
    if (helpers_away) {
        UseCpuHalfButHelpers(one ? masks.first : 0);
        applied = one;
        return;
    }
    if (SetProcessAffinityMask(GetCurrentProcess(), one ? masks.first : masks.second)) {
        Log("the process runs on processors %#llx", static_cast<unsigned long long>(one ? masks.first : masks.second));
    }
    applied = one;
}

using DrawPass = u64(PS4_SYSV_ABI*)(void*, u8*);
DrawPass g_draw_pass{};
struct PassCount {
    std::atomic<u64> calls, ns;
};
bool g_count_passes{};
std::array<std::array<PassCount, 32>, 8> g_pass_counts{}; // by kind of view and bit of the pass
std::array<std::array<PassCount, 4>, 8> g_slice_counts{}; // the shadow pass (0x80) by kind and slice

void LogPassCounts() {
    static std::atomic<u64> last{};
    const u64 now = g_frames_begun.load(std::memory_order_relaxed);
    u64 from = last.load(std::memory_order_relaxed);
    if (now < from + 600 || !last.compare_exchange_strong(from, now)) {
        return;
    }
    const double frames = double(now - from);
    const auto line = [&](const char* what, u32 kind, u32 which, PassCount& count) {
        const u64 calls = count.calls.exchange(0), ns = count.ns.exchange(0);
        if (calls && from) { // the first time only empties the counts
            Log("passes: kind %u %s %#x: %.2f calls, %.0f us a frame", kind, what, which, calls / frames,
                ns / frames / 1000.0);
        }
    };
    for (u32 kind = 0; kind < 8; ++kind) {
        for (u32 bit = 0; bit < 32; ++bit) {
            line("pass", kind, 1u << bit, g_pass_counts[kind][bit]);
        }
        for (u32 slice = 0; slice < 4; ++slice) {
            line("shadow slice", kind, slice, g_slice_counts[kind][slice]);
        }
    }
}

std::array<std::atomic<u32>, 8> g_skip_passes{}; // by kind of view: 0 the eyes, 4 and 5 the mirrors
#ifdef RYGT_VR_DEV
/// DIAG-GT7-942 (SHADGT_DIAG_VIEWS=1): each kind of view the game draws in stereo, the sizes that stand in it, and who asked for it.
void TellView(const u8* view, u32 kind, u32 pass) {
    static const bool on = [] { const char* const env = std::getenv("SHADGT_DIAG_VIEWS"); return env && env[0] == '1'; }();
    if (!on || !InStereo()) return;
    static std::mutex mutex;
    static std::vector<std::array<u64, 3>> seen;
    std::string from;
    const u64* const stack = static_cast<const u64*>(__builtin_frame_address(0));
    u64 first = 0;
    for (u32 i = 0, found = 0; i < 900 && found < 16; ++i) {
        const u8* const at = reinterpret_cast<const u8*>(stack[i]);
        if (at < g_game + 0x400000 || at >= g_game + 0x3f00000 || (at[-5] != 0xe8 && at[-2] != 0xff && at[-3] != 0xff && at[-6] != 0xff)) continue;
        char text[24];
        std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(at - g_game));
        from += text, ++found;
        if (found == 3) first = u64(at - g_game);
    }
    {
        std::scoped_lock lock{mutex};
        const std::array<u64, 3> key{kind, pass, first};
        if (seen.size() > 200 || std::ranges::find(seen, key) != seen.end()) return;
        seen.push_back(key);
    }
    std::string sizes;
    for (u32 o = 0; o < 0x700; o += 4) {
        u32 whole;
        float real;
        std::memcpy(&whole, view + o, 4), std::memcpy(&real, view + o, 4);
        for (const u32 size : {256u, 512u, 1024u, 1280u, 2560u}) {
            if (whole != size && real != float(size)) continue;
            char text[32];
            std::snprintf(text, sizeof(text), " +%x:%u%s", o, size, whole == size ? "" : "f");
            sizes += text;
        }
    }
    Log("[view] kind %u pass %#x sizes%s | from%s", kind, pass, sizes.c_str(), from.c_str());
}
#endif
u64 PS4_SYSV_ABI DrawPassHook(void* handler, u8* view) {
    u32 kind, pass;
    std::memcpy(&kind, view + 0x120, 4);
    std::memcpy(&pass, view + 0x124, 4);
#ifdef RYGT_VR_DEV
    TellView(view, kind, pass);
#endif
    if (kind < g_skip_passes.size() && (g_skip_passes[kind].load(std::memory_order_relaxed) & pass)) {
        return 0;
    }
    if (!g_count_passes || kind >= g_pass_counts.size() || !pass) {
        return g_draw_pass(handler, view);
    }
    u32 slice;
    std::memcpy(&slice, view + 0x68, 4);
    const auto begin = std::chrono::steady_clock::now();
    const u64 result = g_draw_pass(handler, view);
    const u64 ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - begin).count());
    const auto add = [ns](PassCount& count) {
        count.calls.fetch_add(1, std::memory_order_relaxed);
        count.ns.fetch_add(ns, std::memory_order_relaxed);
    };
    add(g_pass_counts[kind][std::countr_zero(pass)]);
    if (pass == 0x80 && slice < 4) {
        add(g_slice_counts[kind][slice]);
    }
    LogPassCounts();
    return result;
}

/// The eyes without the game's early depth pass (its draws go, and the opaque ones test depth as usual),
/// and the mirrors without their transparent passes.
/// PERF-GT7-316, see LateCompletion.
void CompleteFramesLate(Native::NearCode& code, u8* exe_base, u8* game) {
    const char* const env = std::getenv("SHADGT_VR_LATE_COMPLETION");
    if (!env || env[0] != '1') {
        return;
    }
    static constexpr std::array<u8, 7> end{0x4c, 0x8b, 0x25, 0x99, 0xe9, 0xb4, 0x04};
    static constexpr std::array<u8, 11> release{0x49, 0x8b, 0x44, 0x24, 0x48, 0x48, 0x3d, 0x00, 0x00, 0x01, 0x00};
    static constexpr std::array<u8, 10> after{0x41, 0xbe, 0x01, 0x00, 0x00, 0x00, 0x4c, 0x8d, 0x65, 0xac};
    static constexpr std::array<u8, 5> pop{0xe8, 0x3f, 0xb1, 0xff, 0xff};
    static constexpr std::array<u8, 10> waits{0xe8, 0xca, 0x7b, 0x74, 0xfe, 0xe8, 0xb5, 0x7d, 0x2e, 0x00};
    static constexpr std::array<u8, 10> context{0xe8, 0x41, 0x1a, 0xfd, 0xff, 0xbf, 0x03, 0x00, 0x00, 0x00};
    static constexpr std::array<u8, 9> next{0xe8, 0x69, 0x1b, 0xfd, 0xff, 0x48, 0x8b, 0x3b, 0x48};
    static constexpr std::array<u8, 13> build{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 10> tick{0xe8, 0x72, 0x07, 0x40, 0x00, 0xe9, 0xe6, 0xfe, 0xff, 0xff};
    static constexpr std::array<u8, 7> state{0xe8, 0x5d, 0x02, 0x00, 0x00, 0x84, 0xc0};
    if (!Matches(game, 0x1796c20, end, "the frame end") || !Matches(game, 0x1796c6d, release, "the frame's release") ||
        !Matches(game, 0x1796dfd, after, "the frame's release") || !Matches(game, 0x30542bc, pop, "the submit loop") ||
        !Matches(game, 0x3054331, waits, "the submit loop") || !Matches(game, 0x305436a, context, "the submit loop") ||
        !Matches(game, 0x30543a2, next, "the submit loop")) {
        return;
    }
    u8* const cave = code.Alloc(256);
    if (!cave) {
        return;
    }
    g_late.game = game;
    g_late.build = reinterpret_cast<decltype(g_late.build)>(Hook(
        code, exe_base, 0x304f4a0, build, reinterpret_cast<void*>(&LateBuildHook), "GT7 frame build"));
    if (!g_late.build) {
        return;
    }
    u8* at = cave;
    const auto put = [&](std::initializer_list<int> bytes) { for (int b : bytes) *at++ = u8(b); };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    const auto host = [&](auto* function) { // mov rax, function
        const u64 address = reinterpret_cast<u64>(function);
        put({0x48, 0xb8});
        std::memcpy(at, &address, 8);
        at += 8;
    };
    u8* const do_end = at;
    put({0x4c, 0x8b, 0x25}), rel(game + At(0x62e55c0));             // mov r12, [the frame in flight]
    put({0x4c, 0x89, 0xe7}), host(&LateEndHook);                // mov rdi, r12
    put({0xff, 0xd0, 0xe9}), rel(game + At(0x1796c27));             // call rax; jmp
    u8* const do_release = at;
    put({0x4c, 0x89, 0xe7}), host(&LateKeepHook);
    put({0xff, 0xd0, 0x84, 0xc0, 0x0f, 0x85}), rel(game + At(0x1796dfd)); // call rax; test al, al; jne
    put({0x49, 0x8b, 0x44, 0x24, 0x48, 0xe9}), rel(game + At(0x1796c72)); // mov rax, [r12+0x48]; jmp
    u8* const do_context = at;
    put({0x48, 0x89, 0xde, 0x57, 0x48, 0x83, 0xec, 0x08}), host(&LateContextHook); // mov rsi, rbx; push rdi; sub rsp, 8
    put({0xff, 0xd0, 0x48, 0x83, 0xc4, 0x08, 0x5f});            // call rax; add rsp, 8; pop rdi
    put({0x84, 0xc0, 0x0f, 0x85}), rel(game + At(0x30543a7));       // test al, al; jne
    put({0xe8}), rel(game + At(0x3025db0)), put({0xe9}), rel(game + At(0x305436f));
    u8* const do_pop = at;
    host(&LatePopHook), put({0xff, 0xe0});                      // jmp rax
    u8* const do_wait = at;
    host(&LateWaitHook), put({0xff, 0xe0});
    u8* const do_numbers = at;
    host(&LateNumbersHook), put({0xff, 0xe0});
    u8* const do_tick = at;
    host(&SubmitTickHook), put({0xff, 0xe0});
    u8* const do_state = at;
    host(&LateStateHook), put({0xff, 0xe0});
    FlushInstructionCache(GetCurrentProcess(), cave, 256);
    bool patched = true;
    const auto patch = [&](u64 where, size_t size, u8 op, const u8* to) { // op: 0xe8 call, 0xe9 jmp
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) {
            patched = false;
            return;
        }
        const s32 d = s32(to - (p + 5));
        p[0] = op;
        std::memcpy(p + 1, &d, 4);
        std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    patch(0x1796c20, 7, 0xe9, do_end);      patch(0x1796c6d, 5, 0xe9, do_release);
    patch(0x30542bc, 5, 0xe8, do_pop);      patch(0x3054331, 5, 0xe8, do_wait);
    patch(0x3054336, 5, 0xe8, do_numbers);  patch(0x305436a, 5, 0xe9, do_context);
    if (Matches(game, 0x30543f9, tick, "the submit loop's tick")) {
        patch(0x30543f9, 5, 0xe8, do_tick); // PERF-GT7-425
    }
    if (Matches(game, 0x304f19e, state, "the build loop")) {
        patch(0x304f19e, 5, 0xe8, do_state); // FIX-GT7-435
    }
    g_late.ready = patched; // without it no end is early, and each hook does what the game did
    Log(patched ? "frames end early, their completion waits for the GPU" : "late completion: the code cannot be changed");
}

void SkipPasses(Native::NearCode& code, u8* exe_base, u8* game) {
    const auto wanted = [](const char* name) {
        const char* const env = std::getenv(name);
        return env && env[0] == '1';
    };
    // PERF-GT7-309: without the early pass by default (468 draws a frame at a race start, 6,500 pixels).
    const char* const keep = std::getenv("SHADGT_VR_NO_DEPTH_FILL");
    const bool fill = !(keep && keep[0] == '0'), plain = wanted("SHADGT_VR_MIRROR_PLAIN");
    const char* const skip = std::getenv("SHADGT_VR_PASS_SKIP");
    g_count_passes = wanted("SHADGT_VR_PASS_COUNT");
    if (!fill && !plain && !g_count_passes && !(skip && *skip)) {
        return;
    }
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 4> mask{0x47, 0x20, 0x08, 0x10}, all{0xff, 0xff, 0xff, 0xff};
    // Objects the early pass drew are drawn later in a state that expects their depth. Six tests choose it,
    // each skipped for the passes in this mask: with every pass in it, the state stays the usual one.
    static constexpr std::array<u64, 6> at{0x2398793, 0x23979d3, 0x2398b33, 0x3435a82, 0x20e41a2, 0x25725f1};
    for (const u64 a : at) {
        if (!Matches(game, a, mask, "the depth fill's test")) {
            return;
        }
    }
    g_draw_pass = reinterpret_cast<DrawPass>(Hook(
        code, exe_base, 0x3641e80, entry, reinterpret_cast<void*>(&DrawPassHook), "GT7 pass draw"));
    if (!g_draw_pass) {
        return;
    }
    for (const char* p = skip; p && *p;) { // kind:mask, ...
        char* end = nullptr;
        const unsigned long kind = std::strtoul(p, &end, 10);
        if (end == p || *end != ':' || kind >= g_skip_passes.size()) {
            Log("SHADGT_VR_PASS_SKIP is not understood at \"%s\"", p);
            break;
        }
        const u32 passes = u32(std::strtoul(end + 1, &end, 16));
        g_skip_passes[kind] |= passes;
        Log("kind of view %lu: passes %#x are left out", kind, passes);
        p = *end == ',' ? end + 1 : "";
    }
    if (plain) {
        g_skip_passes[4] |= 0x80003;
        g_skip_passes[5] |= 0x80003;
    }
    if (!fill) {
        return;
    }
    for (const u64 a : at) {
        DWORD old = 0;
        if (VirtualProtect(game + At(a), 4, PAGE_EXECUTE_READWRITE, &old)) {
            std::memcpy(game + At(a), all.data(), 4);
            VirtualProtect(game + At(a), 4, old, &old);
            FlushInstructionCache(GetCurrentProcess(), game + At(a), 4);
        }
    }
    g_skip_passes[0] |= 0x10000040;
}

// The game's module tasks (0x3045a60 makes them): +0 the module, +0x30 the function.
using ModuleTask = u64(PS4_SYSV_ABI*)(void**);
using WaitJobs = void(PS4_SYSV_ABI*)(void*);
WaitJobs g_wait_jobs{};
const u8* g_task_game{};
bool g_time_tasks{};
u32 g_effects_every{1};
float* g_effects_step{};                  // what the particles' time steps are multiplied by
std::atomic<void*> g_effects_resting{};   // the particle module that keeps last frame's state in this frame

struct PlaceTime {
    std::atomic<u64> place, calls, ns, start_ns;
};
std::array<PlaceTime, 512> g_task_places{}, g_wait_places{};
std::atomic<u64> g_timed_frame{}, g_timed_frame_ns{}, g_times_logged{};

u64 TimeNs() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count());
}

void LogPlaces(const char* what, std::array<PlaceTime, 512>& places, double frames) {
    struct Line {
        u64 place, calls, ns, start_ns;
    };
    std::vector<Line> lines;
    for (PlaceTime& p : places) {
        const u64 place = p.place.load(std::memory_order_relaxed);
        const Line line{place, p.calls.exchange(0), p.ns.exchange(0), p.start_ns.exchange(0)};
        if (place && line.calls) {
            lines.push_back(line);
        }
    }
    std::sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) { return a.ns > b.ns; });
    if (lines.size() > 30) {
        lines.resize(30);
    }
    for (const Line& l : lines) {
        Log("%s %#llx: %.2f calls, %.0f us a frame, begins at %.2f ms", what, static_cast<unsigned long long>(l.place),
            l.calls / frames, l.ns / frames / 1000.0, l.start_ns / double(l.calls) / 1e6);
    }
}

/// Times are counted from the first task or wait seen in the frame.
void AddPlace(std::array<PlaceTime, 512>& places, u64 place, u64 begin, u64 end) {
    for (u64 i = 0, at = place * 0x9e3779b97f4a7c15ull >> 55; i < places.size(); ++i, at = (at + 1) % places.size()) {
        u64 seen = places[at].place.load(std::memory_order_relaxed);
        if (seen != place && (seen || !places[at].place.compare_exchange_strong(seen, place)) && seen != place) {
            continue;
        }
        const u64 from = g_timed_frame_ns.load(std::memory_order_relaxed);
        places[at].calls.fetch_add(1, std::memory_order_relaxed);
        places[at].ns.fetch_add(end - begin, std::memory_order_relaxed);
        places[at].start_ns.fetch_add(begin > from ? begin - from : 0, std::memory_order_relaxed);
        return;
    }
}

void NoteFrame(u64 now_ns) {
    const u64 frame = g_frames_begun.load(std::memory_order_relaxed);
    u64 last = g_timed_frame.load(std::memory_order_relaxed);
    if (last == frame || !g_timed_frame.compare_exchange_strong(last, frame)) {
        return;
    }
    g_timed_frame_ns = now_ns;
    u64 logged = g_times_logged.load(std::memory_order_relaxed);
    if (frame >= logged + 600 && g_times_logged.compare_exchange_strong(logged, frame)) {
        LogPlaces("task", g_task_places, double(frame - logged));
        LogPlaces("wait at", g_wait_places, double(frame - logged));
    }
}

/// True for a task of the particle system in a frame that keeps the last frame's particles. All of its steps
/// rest together: each one waits for the card's answer to the one before, and the first swaps their memory.
bool EffectsRest(void** task, u64 function) {
    static const std::array<u64, 6> steps{At(0x349dbb0), At(0x349dbd0), At(0x349dcb0), At(0x349dd90), At(0x349de70), At(0x349df50)};
    static const u64 first_step = At(0x349d9b0);
    if (function == first_step) { // the first one of the frame
        static std::atomic<u32> rested{};
        const bool stereo = g_task_game[kVrOn] && !g_task_game[kVrFlat];
        const u32 before = rested.load(std::memory_order_relaxed);
        if (stereo && before + 1 < g_effects_every) {
            rested = before + 1;
            g_effects_resting = task[0];
            return true;
        }
        rested = 0;
        g_effects_resting = nullptr;
        *g_effects_step = float(std::min(before + 1, 3u));
        return false;
    }
    return std::find(steps.begin(), steps.end(), function) != steps.end() &&
           g_effects_resting.load(std::memory_order_relaxed) == task[0];
}

u64 PS4_SYSV_ABI ModuleTaskHook(void** task) {
    const auto run = reinterpret_cast<ModuleTask>(task[6]);
    const u64 function = u64(reinterpret_cast<const u8*>(task[6]) - g_task_game);
    if (g_effects_every > 1 && EffectsRest(task, function)) {
        return 0;
    }
    if (!g_time_tasks) {
        return run(task);
    }
    const u64 begin = TimeNs();
    NoteFrame(begin);
    const u64 result = run(task);
    AddPlace(g_task_places, function, begin, TimeNs());
    return result;
}

void PS4_SYSV_ABI WaitJobsHook(void* counter) {
    const u64 caller = u64(static_cast<const u8*>(__builtin_return_address(0)) - g_task_game);
    const u64 begin = TimeNs();
    NoteFrame(begin);
    g_wait_jobs(counter);
    AddPlace(g_wait_places, caller, begin, TimeNs());
}

void LeanEffects(Native::NearCode& code, u8* exe_base, u8* game) {
    const auto wanted = [](const char* name) {
        const char* const env = std::getenv(name);
        return env && env[0] == '1';
    };
    const char* const every = std::getenv("SHADGT_VR_EFFECTS_EVERY");
    const u32 rate = every ? u32(std::clamp(std::atoi(every), 1, 1000000)) : 1;
    const bool tasks = wanted("SHADGT_VR_TASK_TIMES"), waits = wanted("SHADGT_VR_WAIT_TIMES");
    g_task_game = game;
    const auto write = [](u8* p, const u8* bytes, size_t size) {
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) {
            return false;
        }
        std::memcpy(p, bytes, size);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
        return true;
    };
    const auto call = [&](u8* p, const u8* to, size_t size) {
        std::array<u8, 16> bytes;
        bytes.fill(0x90);
        const s32 d = s32(to - (p + 5));
        bytes[0] = 0xe8;
        std::memcpy(bytes.data() + 1, &d, 4);
        return write(p, bytes.data(), size);
    };
    static constexpr std::array<u8, 6> probes{0x8a, 0x91, 0xb1, 0x1a, 0x00, 0x00}; // mov dl, [rcx+0x1ab1]
    static constexpr std::array<u8, 6> no_probes{0xb2, 0x00, 0x0f, 0x1f, 0x40, 0x00};
    static constexpr std::array<u8, 6> all_probes{0xb2, 0x01, 0x0f, 0x1f, 0x40, 0x00}; // GFX-GT7-732
    if (wanted("SHADGT_VR_NO_VIRTUAL_PROBES") && Matches(game, 0x235fca1, probes, "the virtual probes' switch") &&
        write(game + At(0x235fca1), no_probes.data(), no_probes.size())) {
        Log("no virtual light probes in stereo");
    } else if (wanted("SHADGT_VR_VIRTUAL_PROBES") && Matches(game, 0x235fca1, probes, "the virtual probes' switch") &&
               write(game + At(0x235fca1), all_probes.data(), all_probes.size())) {
        Log("virtual light probes in stereo on every course");
    }
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    if (waits) {
        g_wait_jobs = reinterpret_cast<WaitJobs>(Hook(
            code, exe_base, 0x302bcb0, entry, reinterpret_cast<void*>(&WaitJobsHook), "GT7 wait for jobs"));
    }
    if (rate == 1 && !tasks) {
        return;
    }
    // mov rdi, r14 (r15); call [r14 (r15) + 0x30]: the two places that run a task.
    static constexpr std::array<u8, 7> run_1{0x4c, 0x89, 0xf7, 0x41, 0xff, 0x56, 0x30};
    static constexpr std::array<u8, 7> run_2{0x4c, 0x89, 0xff, 0x41, 0xff, 0x57, 0x30};
    // mov r14, [r13+0x80]; vmovss [rsp+0x10], xmm0: the particles' real time step; the race's is at [rsp+0x20].
    static constexpr std::array<u8, 13> step{0x4d, 0x8b, 0xb5, 0x80, 0x00, 0x00, 0x00, 0xc5, 0xfa, 0x11, 0x44, 0x24, 0x10};
    if (!Matches(game, 0x3060ac7, run_1, "a task's call") || !Matches(game, 0x3060beb, run_2, "a task's call") ||
        !Matches(game, 0x349ece8, step, "the particles' time step")) {
        return;
    }
    u8* const cave = code.Alloc(128);
    if (!cave) {
        return;
    }
    g_effects_step = reinterpret_cast<float*>(cave);
    *g_effects_step = 1.0f;
    u8* at = cave + 16;
    const auto put = [&](std::initializer_list<int> bytes) {
        for (const int b : bytes) {
            *at++ = u8(b);
        }
    };
    const auto factor = [&] { // the rip-relative address of the factor
        const s32 d = s32(cave - (at + 4));
        std::memcpy(at, &d, 4);
        at += 4;
    };
    const auto jump = [&](int modrm) {
        put({0x4c, 0x89, modrm, 0x48, 0xb8}); // mov rdi, r14 (r15); mov rax, hook
        const u64 to = reinterpret_cast<u64>(&ModuleTaskHook);
        std::memcpy(at, &to, 8);
        at += 8;
        put({0xff, 0xe0}); // jmp rax
    };
    u8* const do_1 = at;
    jump(0xf7);
    u8* const do_2 = at;
    jump(0xff);
    u8* const do_step = at; // the stack is 8 bytes lower here
    put({0x4d, 0x8b, 0xb5, 0x80, 0x00, 0x00, 0x00});  // mov r14, [r13+0x80]
    put({0xc5, 0xfa, 0x59, 0x05}), factor();          // vmulss xmm0, xmm0, [factor]
    put({0xc5, 0xfa, 0x11, 0x44, 0x24, 0x18});        // vmovss [rsp+0x18], xmm0
    put({0xc5, 0xfa, 0x10, 0x44, 0x24, 0x28});        // vmovss xmm0, [rsp+0x28]
    put({0xc5, 0xfa, 0x59, 0x05}), factor();          // vmulss xmm0, xmm0, [factor]
    put({0xc5, 0xfa, 0x11, 0x44, 0x24, 0x28, 0xc3});  // vmovss [rsp+0x28], xmm0; ret
    FlushInstructionCache(GetCurrentProcess(), cave, 128);
    if (rate > 1 && !call(game + At(0x349ece8), do_step, step.size())) {
        return;
    }
    g_time_tasks = tasks;
    g_effects_every = rate;
    call(game + At(0x3060ac7), do_1, run_1.size());
    call(game + At(0x3060beb), do_2, run_2.size());
    if (rate > 1) {
        Log("the particles are simulated every %u frames", rate);
    }
}

using DrawShadows = u64(PS4_SYSV_ABI*)(void*, u8*);
DrawShadows g_draw_shadows{};
u32 g_shadow_near{}; // slices redrawn every frame; 0: all of them

/// What the far slices were drawn with, to be read with the same values a frame later.
struct FarSlices {
    u64 frame{};  // 0: nothing to reuse
    u32 count{};
    const u8* target{};
    std::array<u8, 0x60> surface{};
    std::array<u8, 0x40> light{};            // the light's matrix, common to the slices
    std::array<std::array<u8, 8>, 4> range{}; // near and far of a slice
    std::array<std::array<u8, 0x80>, 4> matrices{};
    std::array<std::array<u8, 16>, 4> scales{};
};

/// The game's shadow drawer (0x36453d0) clears and draws slices 0 to [view+0x94]-1 of one picture with a layer per
/// slice, then gives the shaders the matrices of all [cascades+0x480] slices. With fewer in the view, the far layers
/// keep the last frame's shadows, and the matrices they were drawn with go back in.
u64 PS4_SYSV_ABI DrawShadowsHook(void* self, u8* view) {
    static std::mutex mutex;
    static FarSlices kept;
    static std::atomic<u64> reused{}, redrawn{};
    const auto get = [](const u8* at) { const u8* p; std::memcpy(&p, at, 8); return p; };
    const auto word = [](const u8* at) { u32 v; std::memcpy(&v, at, 4); return v; };
    const u64 now = g_frames_begun.load(std::memory_order_relaxed);
    const u8* const owner = get(view);
    const u8* const holder = owner ? get(owner + 0x88) : nullptr;
    u8* const cascades = holder ? const_cast<u8*>(get(holder)) : nullptr;
    const u8* const picture = get(view + 0x58);
    const u8* const target = picture ? get(picture + 0x40) : nullptr;
    const u32 count = word(view + 0x94);
    if (!cascades || !target || cascades[0x520] || word(view + 0x120) != 0) {
        return g_draw_shadows(self, view);
    }
    if (g_count_passes) {
        static std::atomic<u64> logged{};
        u64 last = logged.load();
        if (now >= last + 600 && logged.compare_exchange_strong(last, now)) {
            std::array<float, 8> split{};
            for (u32 i = 0; i < 4; ++i) {
                std::memcpy(&split[i * 2], cascades + i * 0x120, 8);
            }
            float far_end;
            std::memcpy(&far_end, view + 0x7c, 4);
            Log("eye shadows: %u slices to %.1f, %.2f-%.2f %.2f-%.2f %.2f-%.2f %.2f-%.2f; far ones reused %llu, redrawn %llu",
                count, far_end, split[0], split[1], split[2], split[3], split[4], split[5], split[6], split[7],
                static_cast<unsigned long long>(reused.load()), static_cast<unsigned long long>(redrawn.load()));
            const u8* const settings = g_side_views ? get(reinterpret_cast<const u8*>(g_side_views) + 16) : nullptr;
            if (settings) {
                std::array<float, 12> lod{};
                for (u32 i = 0; i < 4; ++i) { // lod, lodEnv, lodVR, lodVRHq
                    std::memcpy(&lod[i * 3], settings + 0x740 + i * 0x10, 12);
                }
                Log("detail: %.3f %.3f %g, cube %.3f %.3f %g, VR %.3f %.3f %g, VR Pro %.3f %.3f %g", lod[0], lod[1],
                    lod[2], lod[3], lod[4], lod[5], lod[6], lod[7], lod[8], lod[9], lod[10], lod[11]);
            }
        }
    }
    const u32 keep = g_shadow_near;
    if (!keep || count <= keep || count > 4 || word(cascades + 0x480) != count) {
        return g_draw_shadows(self, view);
    }
    std::scoped_lock lock{mutex};
    bool same = kept.frame && now == kept.frame + 1 && kept.count == count && kept.target == target &&
                std::memcmp(kept.surface.data(), target + 8, kept.surface.size()) == 0 &&
                std::memcmp(kept.light.data(), cascades + 0x570, kept.light.size()) == 0;
    for (u32 i = keep; same && i < count; ++i) {
        same = std::memcmp(kept.range[i].data(), cascades + i * 0x120, 8) == 0;
    }
    // By slice: the matrices at +0x10 and +0x50, and four numbers the shaders get (+0x698, +0x6a8, +0x6b8).
    const auto scales = [&](u32 i, bool put) {
        u8* const own = kept.scales[i].data();
        const std::array<std::array<u64, 3>, 3> parts{{{0x698 + i * 4, 0, 4}, {0x6a8 + i * 4, 4, 4}, {0x6b8 + i * 8, 8, 8}}};
        for (const auto& [at, in, size] : parts) {
            put ? std::memcpy(cascades + at, own + in, size) : std::memcpy(own + in, cascades + at, size);
        }
    };
    if (same) {
        for (u32 i = keep; i < count; ++i) {
            std::memcpy(cascades + i * 0x120 + 0x10, kept.matrices[i].data(), 0x80);
            scales(i, true);
        }
        std::memcpy(view + 0x94, &keep, 4);
        const u64 result = g_draw_shadows(self, view);
        std::memcpy(view + 0x94, &count, 4);
        reused.fetch_add(1, std::memory_order_relaxed);
        return result;
    }
    kept.frame = now;
    kept.count = count;
    kept.target = target;
    std::memcpy(kept.surface.data(), target + 8, kept.surface.size());
    std::memcpy(kept.light.data(), cascades + 0x570, kept.light.size());
    for (u32 i = keep; i < count; ++i) {
        std::memcpy(kept.range[i].data(), cascades + i * 0x120, 8);
        std::memcpy(kept.matrices[i].data(), cascades + i * 0x120 + 0x10, 0x80);
        scales(i, false);
    }
    redrawn.fetch_add(1, std::memory_order_relaxed);
    return g_draw_shadows(self, view);
}

using UpdateProbes = u64(PS4_SYSV_ABI*)(u8*, void*, void*, void*);
UpdateProbes g_update_probes{};

/// The light probes' update (0x358a170) with the game's own "0 updates a frame" on every second frame.
u64 PS4_SYSV_ABI UpdateProbesHook(u8* scene, void* a, void* b, void* c) {
    u8* probes;
    std::memcpy(&probes, scene + 0x2928, 8);
    u32 count = 0;
    if (probes) {
        std::memcpy(&count, probes + 0xbc, 4);
    }
    if (!count || !(g_frames_begun.load(std::memory_order_relaxed) & 1)) {
        return g_update_probes(scene, a, b, c);
    }
    const u32 none = 0;
    std::memcpy(probes + 0xbc, &none, 4);
    const u64 result = g_update_probes(scene, a, b, c);
    std::memcpy(probes + 0xbc, &count, 4);
    return result;
}

void LeanShadowsAndProbes(Native::NearCode& code, u8* exe_base, u8* game) {
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 7> slices{0x45, 0x89, 0x9d, 0x94, 0x00, 0x00, 0x00}; // mov [r13+0x94], r11d
    static constexpr std::array<u8, 5> distance{0xc5, 0xfa, 0x11, 0x46, 0x7c};           // vmovss [rsi+0x7c], xmm0
    const auto number = [](const char* name) {
        const char* const env = std::getenv(name);
        return env && *env ? std::strtof(env, nullptr) : 0.0f;
    };
    g_shadow_near = u32(std::clamp(number("SHADGT_VR_SHADOW_NEAR"), 0.0f, 4.0f));
    if (g_shadow_near || g_count_passes) {
        g_draw_shadows = reinterpret_cast<DrawShadows>(Hook(
            code, exe_base, 0x36453d0, entry, reinterpret_cast<void*>(&DrawShadowsHook), "GT7 shadow slices"));
    }
    if (number("SHADGT_VR_PROBE_HALF") == 1.0f) {
        g_update_probes = reinterpret_cast<UpdateProbes>(Hook(
            code, exe_base, 0x358a170, entry, reinterpret_cast<void*>(&UpdateProbesHook), "GT7 light probes"));
    }
    const u32 most = u32(std::clamp(number("SHADGT_VR_SHADOW_SLICES"), 0.0f, 4.0f));
    const float reach = number("SHADGT_VR_SHADOW_FAR");
    if ((!most && reach <= 0.0f) || !Matches(game, 0x1c3588b, slices, "the shadow slices") ||
        !Matches(game, 0x1c3581a, distance, "the shadow distance")) {
        return;
    }
    u8* const cave = code.Alloc(128);
    if (!cave) {
        return;
    }
    std::memcpy(cave, &most, 4);
    std::memcpy(cave + 4, &reach, 4);
    u8* at = cave + 16;
    const auto put = [&](std::initializer_list<int> bytes) { for (int b : bytes) *at++ = u8(b); };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    u8* const do_slices = at;
    put({0x45, 0x89, 0x9d, 0x94, 0x00, 0x00, 0x00});       // mov [r13+0x94], r11d
    put({0x41, 0x83, 0xbd, 0x20, 0x01, 0x00, 0x00, 0x00}); // cmp dword [r13+0x120], 0
    put({0x75, 0x14, 0x50, 0x8b, 0x05}), rel(cave);        // jne ret; push rax; mov eax, [most]
    put({0x44, 0x39, 0xd8, 0x7d, 0x07});                   // cmp eax, r11d; jge +7
    put({0x41, 0x89, 0x85, 0x94, 0x00, 0x00, 0x00});       // mov [r13+0x94], eax
    put({0x58, 0xc3});                                     // pop rax; ret
    u8* const do_distance = at;
    put({0x83, 0xbe, 0x20, 0x01, 0x00, 0x00, 0x00, 0x75, 0x08}); // cmp dword [rsi+0x120], 0; jne +8
    put({0xc5, 0xfa, 0x59, 0x05}), rel(cave + 4);          // vmulss xmm0, xmm0, [reach]
    put({0xc5, 0xfa, 0x11, 0x46, 0x7c, 0xc3});             // vmovss [rsi+0x7c], xmm0; ret
    FlushInstructionCache(GetCurrentProcess(), cave, 128);
    const auto patch = [&](u64 where, size_t size, const u8* to) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) {
            return;
        }
        const s32 d = s32(to - (p + 5));
        p[0] = 0xe8;
        std::memcpy(p + 1, &d, 4);
        std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    if (most) {
        patch(0x1c3588b, slices.size(), do_slices);
    }
    if (reach > 0.0f) {
        patch(0x1c3581a, distance.size(), do_distance);
    }
}

/// The panels of the display in the car: SHADGT_VR_HUD_STEADY, on unless 0 (FIX-GT7-874, ryty_vr_hud_steady.h) places them with one tick's car and
/// camera, RYGT_TEST_HUD_LOG=1 or 2 (DIAG-GT7-873, ryty_vr_hud_log.h) tells why one jumps.
void HookCarPanels(Native::NearCode& code, u8* exe_base) {
    bool log = false;
#ifdef RYGT_VR_DEV
    log = HudLog::Wanted();
#endif
    if (!HudSteady::Wanted() && !log) return;
    if (!Is173()) { // the offsets in the game's objects are 1.73's
        Log("FIX-GT7-874: the display's panels are only known in GT7 1.73");
        return;
    }
    if (!g_race_steps) { // it tells the snapshots' steps
        Log("FIX-GT7-874: the race's steps are not hooked: the display's panels stay as they are");
        return;
    }
    // push rbp; mov rbp, rsp; push r15; push r14; push r13; push r12; push rbx: all begin so
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                              0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    void* hook = reinterpret_cast<void*>(&HudSteady::UpdateHook);
#ifdef RYGT_VR_DEV
    if (log) {
        const bool light = HudLog::Light();
        hook = light ? reinterpret_cast<void*>(&HudLog::LightUpdateHook) : reinterpret_cast<void*>(&HudLog::UpdateHook);
        void* const tick = light ? reinterpret_cast<void*>(&HudLog::LightTickHook) : reinterpret_cast<void*>(&HudLog::TickHook);
        HudLog::g_tick = reinterpret_cast<HudLog::Tick>(Hook(code, exe_base, 0x1ee7560, entry, tick, "GT7 picture's tick"));
        if (light) {
            // mov rax, qword ptr [rsi+8]; test rax, rax
            static constexpr std::array<u8, 7> car{0x48, 0x8b, 0x46, 0x08, 0x48, 0x85, 0xc0};
            HudLog::g_car_switch = reinterpret_cast<HudLog::CarSwitch>(
                Hook(code, exe_base, 0x25343f0, car, reinterpret_cast<void*>(&HudLog::CarSwitchHook), "GT7 car's snapshots"));
            HudLog::g_frame_info = reinterpret_cast<HudLog::FrameInfo>(
                Hook(code, exe_base, 0x1eea7f0, entry, reinterpret_cast<void*>(&HudLog::FrameInfoHook), "GT7 picture's info"));
            HudLog::StartLight();
        }
        Log("DIAG-GT7-873: %s log (tick %d, car's switch %d, camera's %d)", light ? "light" : "full", HudLog::g_tick != nullptr,
            HudLog::g_car_switch != nullptr, HudLog::g_frame_info != nullptr);
    }
#endif
    HudSteady::g_update = reinterpret_cast<HudSteady::Update>(Hook(code, exe_base, 0x36dbd30, entry, hook, "GT7 panels in the car"));
    HudSteady::g_steps_on = HudSteady::g_update != nullptr;
    HudSteady::g_on = HudSteady::g_update != nullptr && HudSteady::Wanted();
    Log("the display's panels: steady %s, log %s", HudSteady::g_on ? "on" : "off", log && HudSteady::g_update ? "on" : "off");
}

/// FEAT-GT7-1290: the number of the player's car in the race, as the game's own function 0x1d4cbf0 finds it (ryty_sophy.cpp asks that one):
/// the first car whose bit is set. -1 without a race or a player. The objects can go at any moment, so they are read as another program would.
s32 PlayerNumber() {
    static const u64 game = u64(GetModuleHandleW(nullptr)) + Native::kEbootToExe;
    const auto read = [](u64 at, auto& value) {
        SIZE_T got = 0;
        return at >= 0x10000 && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(at), &value, sizeof(value), &got) && got == sizeof(value);
    };
    const auto next = [&](u64& at, u64 offset) { return read(at + offset, at); };
    u64 race = game + 0x6810688, players = 0;
    if (!next(race, 0) || !next(race, 0) || !next(race, 0x2560)) return -1;
    u64 grid = race;
    s32 cars = 0;
    if (!next(grid, 0x30) || !read(grid + 0xd0, cars)) return -1;
    if (!next(race, 0x540) || !next(race, 0x310) || !read(race + 0xc8, players) || !players) return -1;
    const s32 first = std::countr_zero(players);
    return first < cars ? first : -1;
}

/// FEAT-GT7-1290, ryty_vr_cockpit.h: the player's driver and steering wheel are left out, with a headset and without one.
void HideCockpitParts(Native::NearCode& code, u8* exe_base) {
    Cockpit::g_hide_driver = Cockpit::On("SHADGT_GT7_HIDE_DRIVER");
    Cockpit::g_hide_wheel = Cockpit::On("SHADGT_GT7_HIDE_WHEEL");
    if (!Cockpit::g_hide_driver && !Cockpit::g_hide_wheel) return;
    if (!Is173()) { // addresses and offsets are 1.73's
        Log("FEAT-GT7-1290: the driver and the steering wheel can only be hidden in GT7 1.73");
        return;
    }
    // push rbp; mov rbp, rsp; push r15; push r14; push r13; push r12; push rbx: all begin so
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
#ifdef RYGT_VR_DEV
    Cockpit::g_shown = [] { return Dev("cockpitshown"); };
#endif
    const auto hook = [&](u64 at, void* to, const char* name) { return Native::HookEntry(code, exe_base, at, entry, to, name); };
    Cockpit::g_player_number = &PlayerNumber;
    // The innermost first: a hook that runs needs what it calls.
    Cockpit::g_pose = reinterpret_cast<Cockpit::Pose>(hook(0x2273cd0, reinterpret_cast<void*>(&Cockpit::PoseHook), "GT7 interior's pose"));
    if (Cockpit::g_pose) {
        Cockpit::g_steer = reinterpret_cast<Cockpit::Steer>(hook(0x1f8b060, reinterpret_cast<void*>(&Cockpit::SteerHook), "GT7 interior's steering"));
    }
    if (Cockpit::g_steer && Cockpit::g_hide_driver) {
        Cockpit::g_driver = reinterpret_cast<Cockpit::Driver>(hook(0x2199050, reinterpret_cast<void*>(&Cockpit::DriverHook), "GT7 driver's drawing"));
    }
    if (Cockpit::g_pose) { // a race's own way
        Cockpit::g_race_car = reinterpret_cast<Cockpit::RaceCar>(hook(0x2179710, reinterpret_cast<void*>(&Cockpit::RaceCarHook), "GT7 race car's update"));
    }
    if (Cockpit::g_race_car && Cockpit::g_hide_driver) {
        Cockpit::g_draw = reinterpret_cast<Cockpit::Draw>(hook(0x217e490, reinterpret_cast<void*>(&Cockpit::DrawHook), "GT7 driver among the things to draw"));
    }
    if (Cockpit::g_draw) {
        Cockpit::g_race_driver = reinterpret_cast<Cockpit::RaceDriver>(hook(0x217e1e0, reinterpret_cast<void*>(&Cockpit::RaceDriverHook), "GT7 race driver's drawing"));
    }
    Log("FEAT-GT7-1290: in a race: driver %s, steering wheel %s", Cockpit::g_race_driver ? "hidden" : "shown",
        Cockpit::g_race_car && Cockpit::g_hide_wheel ? "hidden" : "shown");
    Log("FEAT-GT7-1290: driver %s, steering wheel %s", Cockpit::g_driver ? "hidden" : "shown",
        Cockpit::g_steer && Cockpit::g_hide_wheel ? "hidden" : "shown");
}

void InstallGamePatches(u8* exe_base) {
    if (!Common::IsGt7()) {
        return;
    }
    u8* const game = exe_base + Native::kEbootToExe;
    if (!Requested()) { // on a monitor: only what does not need a headset
        static Native::NearCode flat{exe_base};
        if (Places::Detect(game) != Places::Update::None) HideCockpitParts(flat, exe_base);
        return;
    }
    if (Places::Detect(game) == Places::Update::None) {
        Log("neither GT7 1.71 nor 1.73: VR is off");
        return;
    }
    MovePlaces();
    static constexpr std::array<u8, 20> getter{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                               0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48,
                                               0x81, 0xec, 0x48, 0x06, 0x00, 0x00};
    static constexpr std::array<u8, 10> loop{0x41, 0x8b, 0x87, 0x74, 0x01,
                                             0x00, 0x00, 0x83, 0xf8, 0x01};
    // The interface draws the second eye to the surface at +0x790 of its drawing context, which this
    // version never makes (a crash). Both eyes take the first one, +0x780.
    static constexpr std::array<u8, 7> surface_1{0x49, 0x8d, 0x86, 0x90, 0x07, 0x00, 0x00};
    static constexpr std::array<u8, 7> surface_2{0x48, 0x8b, 0xb0, 0x90, 0x07, 0x00, 0x00};
    static constexpr std::array<u64, 2> surfaces{0x1a1597a, 0x1947a56};
    // The getter, the switch and the frame loop: the code the addresses above were read from.
    if (!Matches(game, kPoseGetter, getter, "the head pose getter") ||
        !Matches(game, kSwitch, std::span{getter}.first(13), "the VR switch") ||
        !Matches(game, 0x3052973, loop, "the frame loop") ||
        !Matches(game, surfaces[0], surface_1, "the second eye's surface") ||
        !Matches(game, surfaces[1], surface_2, "the second eye's surface")) {
        return;
    }
    for (const u64 surface : surfaces) {
        u8* const offset = game + At(surface) + 3;
        DWORD old = 0;
        if (!VirtualProtect(offset, 1, PAGE_EXECUTE_READWRITE, &old)) {
            Log("the game's code cannot be changed: VR is off");
            return;
        }
        *offset = 0x80;
        VirtualProtect(offset, 1, old, &old);
        FlushInstructionCache(GetCurrentProcess(), offset, 1);
    }
    static Native::NearCode code{exe_base};
    g_pose_getter = reinterpret_cast<PoseGetter>(
        Hook(code, exe_base, kPoseGetter, std::span{getter}.first(13),
                          reinterpret_cast<void*>(&PoseHook), "GT7 head pose"));
    if (g_pose_getter) {
        SkipEmptyReflections(code, game);
        LeanInterface(game);
        HookRaceSteps(code, exe_base, game);
        if (Fill::Method() == 3) HookUpdateLoop(code, game);
        HookCarPanels(code, exe_base);
        LeanSideViews(code, game);
        FinerCars(code, game);
        CarCubeRange(code, game);
#if defined(RYGT_VR_DEV) || defined(RYGT_PGO_TRAIN)
        OpenTracks(game);
#endif
        Ps5Textures(code, game);
        if (CourseTextures() > 0.0f) {
            g_pool_game = game; // (its first instructions are the pose getter's)
            g_build_pool = reinterpret_cast<BuildPool>(
                Hook(code, exe_base, 0x271c610, std::span{getter}.first(13),
                                  reinterpret_cast<void*>(&BuildPoolHook), "GT7 course textures' memory"));
        }
        GameTaa(game);
        NoGameJitter(code, game);
        SmoothGlow(code, game);
        LargerMirrors(game); // GFX-GT7-733, after SetEyeSize
        FinerCube(game);
        CubeEveryPicture(code, game);
        HookEffectsClock(code, game);
        PuddleRate(game);
        HoldSpraySize(code, exe_base, game);
#ifdef RYGT_VR_DEV
        WatchEffects(code, exe_base);
#endif
        FineBloom(code, game);
        FogSlices(code, exe_base, game);
        FullStands(game);
        WetRoad(game);
        MirrorGlare(game);
        FarHeadlights(game);
        SmoothWet(game);
        DarkGain(code, game);
        LargerWetMirror(code, exe_base); // GFX-GT7-941
#ifdef RYGT_VR_DEV
        TellPools(code, exe_base);
#endif
        FullGrass(game);
        FarTrees(game);
    SkipPasses(code, exe_base, game);
    LeanShadowsAndProbes(code, exe_base, game);
    HideCockpitParts(code, exe_base);
    LeanEffects(code, exe_base, game);
    CompleteFramesLate(code, exe_base, game);
#ifdef RYGT_VR_DEV
        g_make_target = reinterpret_cast<MakeTarget>(
            Hook(code, exe_base, 0x178df80, std::span{getter}.first(6),
                              reinterpret_cast<void*>(&MakeTargetHook), "GT7 render targets"));
#endif
#ifdef RYGT_VR_DEV
        StartWatch(game);
        MphLookupLog(code, exe_base); // DIAG-GT7-461
#endif
        g_game = game;
        Log("the game's VR path is ready");
    }
}

u32 RaceRefreshRate() {
    static const u32 rate = [] {
        const char* const env = std::getenv("SHADGT_VR_RATE");
        const unsigned long value = env && *env ? std::strtoul(env, nullptr, 10) : 90;
        return value > 60 ? u32(std::min(value, 120ul)) : 0u;
    }();
    return g_race_steps && RytyGt7RaceOnTrack() ? rate : 0;
}

std::chrono::nanoseconds RaceTickShift(std::chrono::steady_clock::time_point due) {
    if (!Pace::On() || RaceRefreshRate() == 0) return {};
    return std::chrono::nanoseconds{s64(Pace::Tick(Pace::Ms(due)) * 1e6)};
}
u32 RacePictureLimit() {
    static const bool half = [] {
        const char* const env = std::getenv("SHADGT_VR_HALF_RATE");
        return env && env[0] == '1';
    }();
    return half || Dev("half") ? RaceRefreshRate() / 2 : 0;
}

bool EverySecond() { // not outside a race or while the headset's session stands still, whatever its thread said last
    return g_every_second.load(std::memory_order_relaxed) && g_running.load(std::memory_order_relaxed) && RaceRefreshRate() != 0;
}

void AddInstanceExtensions(std::vector<const char*>& extensions) {
    if (!g_game || !CreateInstance()) {
        return;
    }
    if (g_pose_getter) SetEyeSize(g_game); // the headset is known now, and the game has made no picture yet
    g_instance_extensions =
        ReadExtensions<PFN_xrGetVulkanInstanceExtensionsKHR>("xrGetVulkanInstanceExtensionsKHR");
    for (const std::string& name : g_instance_extensions) {
        if (std::ranges::none_of(extensions, [&](const char* have) { return name == have; })) {
            extensions.push_back(name.c_str());
        }
    }
}

void AddDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical_device,
                         const std::function<bool(std::string_view)>& add_extension) {
    g_device_ok = false;
    if (g_system == XR_NULL_SYSTEM_ID) {
        return;
    }
    const auto device_of = Get<PFN_xrGetVulkanGraphicsDeviceKHR>("xrGetVulkanGraphicsDeviceKHR");
    VkPhysicalDevice wanted{};
    if (!device_of ||
        !Ok(device_of(g_instance, g_system, instance, &wanted), "xrGetVulkanGraphicsDeviceKHR")) {
        return;
    }
    if (wanted != static_cast<VkPhysicalDevice>(physical_device)) {
        Log("the headset is on another graphics card than the game: VR is off");
        return;
    }
    g_device_extensions =
        ReadExtensions<PFN_xrGetVulkanDeviceExtensionsKHR>("xrGetVulkanDeviceExtensionsKHR");
    g_device_ok = true;
    for (const std::string& name : g_device_extensions) {
        if (!add_extension(name)) {
            Log("the driver lacks %s: VR is off", name.c_str());
            g_device_ok = false;
        }
    }
    if (g_device_ok && g_direct3d_offered) g_memory_shared = add_extension("VK_KHR_external_memory_win32"); // FEAT-GT7-1196
}

bool WantsQueue() {
    return g_device_ok;
}

void Start(const Instance& instance, u32 queue_family, u32 queue_index, u32 copy_family, u32 copy_index) {
    g_vulkan = &instance;
    FocusStart(instance.GetAllocator(), instance.GetDevice(), EyePixels(), SharpPixels(), &Dev);
    // The game ends with TerminateProcess: the thread runs until then.
    std::thread{[=] {
        Headset{queue_family, queue_index, copy_family, copy_index}.Run();
    }}.detach();
}

bool HeadsetRuns() {
    return g_running.load(std::memory_order_relaxed);
}

/// The sides of the cars' live reflections (GFX-GT7-797).
u32 LiveCubePixels() {
    static const u32 pixels = [] {
        const char* const env = std::getenv("SHADGT_VR_CUBE_PIXELS");
        return env && *env && std::atoi(env) != 512 ? 256u : 512u;
    }();
    return pixels;
}
void AskRecentre() {
    g_recentre_asked.store(true, std::memory_order_relaxed);
}

bool InStereo() {
    return g_game && g_game[kVrOn] && !g_game[kVrFlat] && g_running.load(std::memory_order_relaxed);
}

bool SkipMirrorDraw(u32 width, u32 height) {
    // Command processor's thread only. The mirrors are one stretch of a frame's draws, about 800 among
    // 3400 others: the first one after a longer stretch of others starts a frame's mirrors.
    static u32 others = 0;
    static u32 cube = 0; // draws of the size of the cars' live reflections since the last mirrors
    static bool skip = false;
    if (width != mirror_width || height != mirror_height) {
        ++others;
        cube += width == height && width == LiveCubePixels();
        return false;
    }
    if (std::exchange(others, 0) > 500) {
        static const char* const env = std::getenv("SHADGT_VR_MIRROR_HALF");
        static const bool wanted = !(env && env[0] == '0');
        const bool stereo = g_game && g_game[kVrOn] && !g_game[kVrFlat] &&
                            g_running.load(std::memory_order_relaxed);
        // PERF-GT7-944 (SHADGT_VR_MIRROR_REST, 1: every other frame): this many frames keep the mirrors' picture, then one draws it,
        // while the driver does not look at a mirror (PERF-GT7-945).
        static const u32 rest = [] {
            const char* const text = std::getenv("SHADGT_VR_MIRROR_REST");
            return text && *text ? std::clamp<u32>(u32(std::strtoul(text, nullptr, 10)), 1, 5) : 1u;
        }();
        static u32 kept = 0; // frames since the mirrors were drawn
        const bool looked_at = rest <= 1 || !g_eyes_followed.load(std::memory_order_relaxed) || MirrorsLookedAt();
        kept = skip ? kept + 1 : 1;
#ifdef RYGT_VR_DEV
        static u32 asked = 0, looked = 0, drawn = 0;
        looked += looked_at, drawn += !skip;
        if (++asked == 600) {
            if (rest > 1) Log("[mirrors] of 600 frames looked at in %u, drawn in %u", looked, drawn);
            asked = looked = drawn = 0;
        }
#endif
        skip = stereo && wanted && !EverySecond() && !Dev("mirrorall") && kept <= (!looked_at && Ab::Side('M') ? rest : 1);
        // PERF-GT7-966: with the whole reflections in every second frame (GFX-GT7-965) the mirrors go into those same frames. That is
        // 0.9 % (+-0.6) faster than in the frames between, where they looked better placed (rainy Suzuka, both orders). The mirrors come first in a frame, so the frames before
        // tell what this one has. One more picture of the mirrors shifts them, at most once in 30 frames. (Old side of letter D: between.)
        static bool whole = false; // the frame before had the whole reflections
        static u32 since = 0;
        const bool before = std::exchange(whole, std::exchange(cube, 0) > 200);
        ++since;
        if (skip && kept == 1 && whole != before && CubeEveryNow() == 2 && since >= 30 && whole != Ab::Side('D')) {
            skip = false;
            since = 0;
#ifdef RYGT_VR_DEV
            static u32 shifts = 0;
            if (++shifts <= 20 || shifts % 50 == 0) Log("PERF-GT7-966: the mirrors' turn shifted, %u times", shifts);
#endif
        }
#ifdef RYGT_VR_DEV
        static std::array<std::array<u32, 2>, 2> met{};
        static u32 seen = 0;
        ++met[!whole][!skip]; // this frame's reflections are the other kind than the frame's before
        if (++seen == 900) {
            Log("PERF-GT7-966: of 900 frames whole reflections with mirrors %u, without %u; others with mirrors %u, without %u", met[1][1], met[1][0], met[0][1], met[0][0]);
            met = {}, seen = 0;
        }
#endif
    }
    return skip;
}

#ifdef RYGT_VR_DEV
void CountCubeDraw(u32 width, u32 height, u64 colour, u32 first, u32 last, bool depth_only) {
    // Command processor's thread only.
    static const bool on = std::getenv("RYGT_TEST_CUBE_LOG") != nullptr;
    if (!on) return;
    struct Kind {
        u64 colour;
        u32 width, first, last, draws;
    };
    static std::vector<Kind> kinds;
    static u32 mirrors = 0, others = 0, told = 0;
    static std::string line;
    static u64 frame = 0;
    if (const u64 now = g_frames_begun.load(std::memory_order_relaxed); now != frame) {
        if (others > 500 && told < 6000) {
            ++told;
            line += std::format(" |{} m{}", now % 1000, mirrors);
            for (const Kind& k : kinds) line += std::format(" {}@{:x}:{}-{}={}", k.width, k.colour >> 16 & 0xffff, k.first, k.last, k.draws);
            if (line.size() > 300) Log("[cube]%s", line.c_str()), line.clear();
        }
        frame = now, mirrors = others = 0, kinds.clear();
    }
    if (width == 1024 && height == 256) {
        ++mirrors;
    } else if (!depth_only && width == height && (width == 256 || width == 512) && last <= 5) {
        for (Kind& k : kinds) {
            if (k.colour == colour && k.first == first && k.last == last && k.width == width) return void(++k.draws);
        }
        kinds.push_back({colour, width, first, last, 1});
    } else {
        ++others;
    }
}
bool SkipGlowDraw(u32 width, u32 height, u64 colour, u64 depth, u32 blend, u32 depth_control, u64 shader, u32 count) {
    // Command processor's thread only.
    if (width != EyePixels() || height != EyePixels()) {
        return false;
    }
    static u64 frame = 0, logged = 0;
    static std::vector<std::pair<std::array<u64, 4>, std::array<u64, 2>>> runs;
    const u64 now = g_frames_begun.load(std::memory_order_relaxed);
    if (now != frame) {
        if (Dev("glowlog") && !runs.empty() && now > logged + 100) {
            logged = now;
            for (const auto& [key, seen] : runs) {
                Log("glow run: %u draws, %u points, colour %llx depth %llx blend %08x depth control %08x shader %llx",
                    u32(seen[0]), u32(seen[1]), key[0], key[1], u32(key[2]), u32(key[2] >> 32), key[3]);
            }
        }
        frame = now;
        runs.clear();
    }
    const std::array<u64, 4> key{colour, depth, u64(depth_control) << 32 | blend, shader};
    auto at = std::ranges::find(runs, key, [](const auto& run) { return run.first; });
    if (at == runs.end()) {
        at = runs.insert(runs.end(), {key, {}});
    }
    ++at->second[0];
    at->second[1] += count;
    return Dev("glowall") || (Dev("glowtwo") && at != runs.begin());
}
#endif

bool TakeEarlyFrameEnd() {
    if (g_late.ready ? Dev("noearly") : !Dev("early")) {
        return false;
    }
    std::scoped_lock lock{g_ends_mutex};
    if (!std::exchange(g_end_may_be_early, false)) {
        return false;
    }
    ++g_ends_early;
    return true;
}

bool DepthReadRuns() {
    return !g_no_runs.load(std::memory_order_relaxed);
}
bool EndsAtDecode() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_END_AT_DECODE");
        return !(env && env[0] == '0');
    }();
    return on && g_late.ready && g_game && g_game[kVrOn] && !g_game[kVrFlat] &&
           g_running.load(std::memory_order_relaxed);
}

void FrameEndRecorded(Rasterizer& rasterizer) {
#ifdef RYGT_VR_DEV
    Ab::g_pictures.fetch_add(1, std::memory_order_relaxed);
#endif
    InPlaceWatch::Recorded();
    // FIX-GT7-763: not before the command thread is here too: it copies the frame's constants, instances and
    // vertices (PERF-GT7-304), and the next build writes over the oldest of them.
    static u64 number = 0;
    ++number;
    const u32 reads = Early::g_reads.exchange(0, std::memory_order_relaxed); // PERF-GT7-769
    const bool held = (reads & Early::Held) != 0;
#ifdef RYGT_VR_DEV
    static std::array<u64, Early::Kinds + 1> frames{};
    for (u32 kind = 0; kind < Early::Kinds; ++kind) frames[kind] += (reads >> kind) & 1;
    frames[Early::Kinds] += held;
    if (number % 600 == 0) {
        std::fprintf(stderr, "[early] of 600 frames %llu held; new mirrors %llu, gathered %llu, not copied %llu, in place by a dispatch %llu, by a draw %llu, listed %llu, copied late %llu; pages due %llu, waited %llu\n",
                     (unsigned long long)frames[Early::Kinds], (unsigned long long)frames[0], (unsigned long long)frames[1], (unsigned long long)frames[2],
                     (unsigned long long)frames[3], (unsigned long long)frames[4], (unsigned long long)frames[5], (unsigned long long)frames[Early::LateCopy], (unsigned long long)Early::g_pages_due, (unsigned long long)Early::g_page_waits);
        for (u32 kind = 0; kind < 4; ++kind)
            for (u32 back = 0; back < 4; ++back)
                if (const auto& stop = Early::g_stops[kind][back]; stop.times)
                    std::fprintf(stderr, "[stops] in 600 frames %s, %u frames back: %u times (%u for compute), %.1f ms, the longest %.1f\n",
                                 std::array{"a page read long ago", "a read over the last draws", "a write over the last draws", "what the card wrote"}[kind], back, stop.times, stop.compute, stop.ms, stop.most);
        std::fprintf(stderr, "[stops] in 600 frames %llu reads with a copy of their own, %.1f MB\n", (unsigned long long)Early::g_own_copies, Early::g_own_bytes / 1048576.0);
        Early::g_own_copies = Early::g_own_bytes = 0;
        Early::g_stops = {};
        frames = {};
        Early::g_pages_due = Early::g_page_waits = 0;
    }
#endif
    if (!held) rasterizer.AfterReplay(&FrameEndReplayed, number); // else when the card is done with it
}

/// Frame `number` may be built over; the count goes on only as far as all before it may too.
void FrameEndReplayed(u64 number) {
    {
        std::scoped_lock lock{g_ends_mutex};
        static std::array<u64, 64> ready{};
        ready[number % ready.size()] = number;
        while (ready[(g_ends_recorded + 1) % ready.size()] == g_ends_recorded + 1) ++g_ends_recorded;
    }
    g_ends_cv.notify_all();
}

void FrameEndOnGpu() {
    InPlaceWatch::Done(BuildsEarly());
    u64 number;
    {
        std::scoped_lock lock{g_ends_mutex};
        number = ++g_ends_done;
    }
    FrameEndReplayed(number); // PERF-GT7-769: at the latest now
}

void RecordFrame(NativeRenderer& native, Scheduler& scheduler, vk::Image display, u32 width,
                 u32 height, vk::Format format, vk::Format view_format) {
    FocusFlip(g_game && g_game[kVrOn] && !g_game[kVrFlat] && g_running.load(std::memory_order_relaxed));
    ThickGrass(); // GFX-GT7-731
#ifdef RYGT_VR_DEV
    RyVr::g_compute_not_held = Dev("nohold");
    if (Dev("timesall") && !RyVr::g_times_file.load()) {
        RyVr::g_times_file = std::fopen((std::string{std::getenv("SHADGT_VR_TEST")} + ".all").c_str(), "w");
    }
    RyVr::TimesFrame(Dev("times") && !Dev("timesall"), std::getenv("SHADGT_VR_TEST"));
#endif
    if (g_cube_from && Fill::Method() == 3) std::atomic_ref{*g_cube_from}.store(CubeEveryNow(), std::memory_order_relaxed); // FEAT-GT7-1195 before the return: a session that ended leaves the half rate
    if (!g_running.load(std::memory_order_relaxed) || Dev("noblit")) {
        return;
    }
    // Each frame draws its eyes into the next of three pictures; the newest one is this frame's.
    static u64 last_version = 0;
    vk::Image source = display;
    u32 layers = 1;
    Views views;
    if (g_game[kVrOn] && !g_game[kVrFlat]) {
        std::optional<NativeRenderer::LayeredPicture> eyes;
        u32 of = 0;
        for (u32 i = 0; i < 3; ++i) {
            u32 base = 0; // the address / 256
            std::memcpy(&base, g_game + kEyePictures + i * 0x40, sizeof(base));
            const auto found = base ? native.FindLayeredPicture(u64{base} << 8)
                                    : std::optional<NativeRenderer::LayeredPicture>{};
            if (found && found->version > last_version &&
                (!eyes || found->version > eyes->version)) {
                eyes = found;
                of = i;
            }
        }
        if (!eyes) {
            static u32 told = 0;
            if (told++ < 5) {
                Log("stereo is on but this frame drew no eye picture");
            }
            return; // the last one stays
        }
        last_version = eyes->version;
        source = eyes->image;
        width = eyes->width;
        height = eyes->height;
        format = eyes->format; // seen as the display is: red and blue change places there too
        layers = 2;
        {
            std::scoped_lock lock{g_views_mutex};
            views = g_drawn_with[of];
        }
        UpdateRates(scheduler, width, height);
    }
    if (width == 0 || height == 0) {
        return;
    }
    // FIX-GT7-382: before the start and in the pause menu there the game is in VR mode but draws one flat
    // picture: 1920x1080, whatever the display's size (3200x1800 as a PS4 Pro), over the corner of an old one.
    // That corner is what both the headset and the desktop window are given, over the whole picture.
    const bool corner = layers == 1 && g_game[kVrOn] && g_game[kVrFlat] && width > 1920 && height > 1080;
    if (static bool told = false; corner && !told) {
        told = true;
        Log("a flat picture in the corner of %ux%u: stretched", width, height);
    }
    static std::array<vk::Format, 2> told_format{};
    if (told_format[layers - 1] != format) {
        told_format[layers - 1] = format;
        Log("%s picture from the game: %ux%u %s, seen as %s", layers == 2 ? "eye" : "flat", width,
            height, vk::to_string(format).c_str(), vk::to_string(view_format).c_str());
    }

    std::scoped_lock lock{g_pictures_mutex};
    g_recorded = nullptr;
    u64 newest = 0;
    for (const Picture& candidate : g_pictures) {
        newest = std::max(newest, candidate.sequence);
    }
    Picture* picture = nullptr;
    for (bool no_memory = false;;) {
        for (Picture& candidate : std::span{g_pictures}.first(Fill::WithNext() ? 8 : Fill::Wanted() ? 6 : 5)) {
            if (!candidate.reading && (candidate.sequence == 0 || candidate.sequence != newest) &&
                (!picture || candidate.sequence < picture->sequence) &&
                (!no_memory || (candidate.image && candidate.tick != 0 && candidate.width == width && candidate.height == height && candidate.layers == layers && candidate.format == CopyFormat(format)))) {
                picture = &candidate;
            }
        }
        if (!picture) break;
        if (Fill::Wanted() && picture->tick != 0 && picture->layers == 2 && picture->sequence > g_shown_sequence) g_never_shown.fetch_add(1, std::memory_order_relaxed);
        if (MakePicture(*picture, width, height, layers, CopyFormat(format))) break;
        // PERF-GT7-1170: it is empty now, so it is chosen again for each picture, and the headset stood still. Then one that has its memory: none is
        // emptied beside it, and none asked for a second time.
        picture = nullptr;
        if (no_memory || !Fill::Wanted()) break;
        no_memory = true;
    }
    static bool left_out = false; // PERF-GT7-1170: the game's motion is from a picture that was not kept
    if (!picture) {
        left_out = true;
        return;
    }
    const Picture* before = nullptr; // PERF-GT7-930: the one recorded last. It lasts until this one's commands are recorded: six places, and three frames under way at most.
    for (const Picture& candidate : g_pictures) {
        if (candidate.sequence == newest && newest != 0 && candidate.layers == 2 && &candidate != picture) before = &candidate;
    }
    if (std::exchange(left_out, false) && Fill::WithNext()) before = nullptr;
    const Picture* earlier = nullptr;
#ifdef RYGT_VR_DEV
    for (const Picture& candidate : g_pictures) { // word "fgshot"
        if (before && Fill::WithNext() && newest > 1 && candidate.sequence == newest - 1 && candidate.layers == 2 && &candidate != picture) earlier = &candidate;
    }
#endif
    picture->sequence = ++g_sequence;
    picture->tick = 0;
    picture->views = views;
#ifdef RYGT_VR_DEV
    picture->views.stage[4] = StageNow();
#endif
#ifdef RYGT_VR_DEV
    static std::FILE* const steps_log = [] {
        const char* const path = std::getenv("SHADGT_VR_CAMLOG");
        return path ? std::fopen((std::string(path) + ".steps").c_str(), "w") : nullptr;
    }();
    if (steps_log && layers == 2) {
        std::fprintf(steps_log, "%llu\n", static_cast<unsigned long long>(views.steps));
    }
#endif
    picture->swapped = Swapped(format, view_format);
#ifdef RYGT_VR_DEV
    if (layers == 2) {
        const s32 bit = g_code_bit.load(std::memory_order_relaxed);
        picture->code_bit = bit;
        g_code_bit = Dev("codes") ? (bit + 1) % 13 : -1;
    }
#endif
    g_recorded = picture;

    scheduler.EndRendering();
    const auto commands = scheduler.CommandBuffer();
    const vk::ImageMemoryBarrier2 target{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{picture->image},
        .subresourceRange = Range(layers),
    };
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                 .pMemoryBarriers = &written,
                                                 .imageMemoryBarrierCount = 1,
                                                 .pImageMemoryBarriers = &target});
    const std::array<vk::Offset3D, 2> corners{
        {{.x = 0, .y = 0, .z = 0}, {.x = s32(width), .y = s32(height), .z = 1}}};
    const std::array<vk::Offset3D, 2> drawn{
        {{.x = 0, .y = 0, .z = 0}, {.x = corner ? 1920 : s32(width), .y = corner ? 1080 : s32(height), .z = 1}}};
    const vk::ImageBlit region{.srcSubresource = Layers(layers),
                               .srcOffsets = drawn,
                               .dstSubresource = Layers(layers),
                               .dstOffsets = corners};
    picture->color = {};
    if (layers == 2 && SmoothingReady(*picture, width, height)) {
        picture->color = ColorWords(picture->swapped);
        commands.Invoke([picture, source, width, height](vk::CommandBuffer list) {
            SmoothedCopy(list, *picture, source, width, height);
        });
    } else {
        commands.blitImage(source, vk::ImageLayout::eGeneral, vk::Image{picture->image},
                           vk::ImageLayout::eGeneral, region, corner ? vk::Filter::eLinear : vk::Filter::eNearest);
        if (corner) {
            const vk::MemoryBarrier2 stretched{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eTransferRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eTransferRead,
            };
            commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &stretched});
            const vk::ImageBlit back{.srcSubresource = Layers(layers), .srcOffsets = corners,
                                     .dstSubresource = Layers(layers), .dstOffsets = corners};
            commands.blitImage(vk::Image{picture->image}, vk::ImageLayout::eGeneral, source,
                               vk::ImageLayout::eGeneral, back, vk::Filter::eNearest);
        }
    }
    picture->shown = {};
    picture->fill.ready = picture->fill.lies = false;
    if (layers == 2) {
        if (const auto aim = AimSharpView()) {
            // GFX-GT7-366: the sub-pixel jitter of the frame recorded next (Halton 2,3 over 8 frames),
            // set where the sharp view is aimed for it, between two frames' draws.
            std::array<float, 2> shift{};
            if (const float jitter = Jitter(); jitter > 0.0f && !Dev("nojit")) {
                static u32 step = 0;
                step = step % 8 + 1;
                // GFX-GT7-705: of the eye picture's own pixels. Over 2048 whatever its size, the 1280 wide view's
                // jitter covered 0.6 of a pixel, and its edges kept their steps. Word "smalljit": so again.
                const float across = Dev("smalljit") ? 2048.0f : float(width), high = Dev("smalljit") ? 2048.0f : float(height);
                shift = {(Halton(step, 2) - 0.5f) * jitter / across, (Halton(step, 3) - 0.5f) * jitter / high};
            }
            commands.Invoke([picture, source, before, earlier, aim = *aim, shift](vk::CommandBuffer list) {
                CopySharpView(list, *picture, source);
#ifdef RYGT_VR_DEV
                picture->views.stage[5] = StageNow(); // read only once the card is done with it
                { // word "fgshot"
                    const Views& v = picture->views;
                    std::string text = "steps " + std::to_string(v.steps);
                    for (u32 eye = 0; eye < 2; ++eye) {
                        const auto& p = v.eye[eye].position;
                        const auto& q = v.eye[eye].orientation;
                        const auto& f = v.fov[eye];
                        char one[300];
                        std::snprintf(one, sizeof(one), " eye %.7f %.7f %.7f %.8f %.8f %.8f %.8f fov %.7f %.7f %.7f %.7f", p.x, p.y, p.z, q.x, q.y, q.z, q.w, f.angleLeft, f.angleRight, f.angleUp, f.angleDown);
                        text += one;
                    }
                    FocusShotNote(text);
                }
#endif
                const float own = Dev("widejit") ? 0.0f : 1.0f;
#ifdef RYGT_VR_DEV
                if (g_no_game_jitter) *g_no_game_jitter = Dev("gamejit") ? 0 : 1;
                if (g_glow_share) *g_glow_share = Dev("glownow") ? 1.0f : Dev("glow15") ? 0.15f : Dev("glow40") ? 0.4f : GlowShare();
                if (g_eye_lod) *g_eye_lod = Dev("eyefine") ? 3.4f : Dev("eyemid") ? 2.27f : 1.0f;
                g_skip_paused = Dev("skippair") && (u64(static_cast<double>(g_run_steps.load()) / std::max(RaceRefreshRate(), 60u) / 0.4) & 1) != 0; // DIAG-GT7-914
                if (g_cube_from) std::atomic_ref{*g_cube_from}.store(Ab::Side('B') ? CubeEveryNow() : 3u, std::memory_order_relaxed);
                if (g_car_cube_range) {
                    *g_car_cube_range = Dev("carcube30") ? 30.0f : Dev("carcube60") ? 60.0f : Dev("carcube100") ? 100.0f : Dev("carcube300") ? 300.0f : CarCubeRangeWanted();
                    // DIAG-GT7-912 "cubepair": every car with the live surroundings, then every car with the fixed picture, 0.4 s each on the race's clock.
                    if (Dev("cubepair")) {
                        const double second = static_cast<double>(g_run_steps.load()) / std::max(RaceRefreshRate(), 60u);
                        *g_car_cube_range = u64(second / 0.4) & 1 ? 1.0f : 300.0f;
                    }
                }
                if (g_car_lod) {
                    // "carlow": only the rougher models' borders; "carmix": those, and the full model somewhat.
                    static const float set = CarDetail(); // the setting, when no word says otherwise
                    g_car_lod[0] = Dev("carfine") ? 3.4f : Dev("carmid") ? 2.27f : Dev("carmix") ? 1.7f : Dev("cargame") ? 1.0f : set;
                    // DIAG-GT7-904 "lodpair": 3.4 and 2.2 in turn, 0.4 s each on the race's clock, for pictures of the same cars with both (SHADGT_VR_SHOOT_AT=8.38,8.78,...).
                    if (Dev("lodpair")) {
                        const double second = static_cast<double>(g_run_steps.load()) / std::max(RaceRefreshRate(), 60u);
                        g_car_lod[0] = u64(second / 0.4) & 1 ? 2.2f : 3.4f;
                    }
                    if (Dev("lodside")) g_car_lod[0] = Ab::g_side.load(std::memory_order_relaxed) ? 2.2f : 3.4f; // for a race by turns with the letter -
                    // DIAG-GT7-808 "carsweep": every model of every car in turn, whatever its distance, to collect shaders.
                    if (Dev("carsweep")) {
                        static constexpr std::array<float, 5> turns{0.1f, 0.6f, 2.0f, 6.0f, 100.0f};
                        g_car_lod[0] = g_car_lod[1] = turns[GetTickCount64() / 800 % turns.size()];
                    } else {
                        g_car_lod[1] = 1.0f;
                    }
                    const float low = Dev("carlow") ? 3.4f : Dev("carmix") ? 2.0f : 1.0f;
                    auto* const borders = reinterpret_cast<volatile float*>(g_late.game + At(0x63c5680));
                    static bool told = false;
                    if (!std::exchange(told, true)) Log("cars' borders %g %g %g", borders[0], borders[1], borders[2]);
                    borders[0] = 3.0f * low, borders[1] = 20.0f * low, borders[2] = 500.0f * low;
                }
#endif
                if (Fill::On() && picture->shown.side != 0) KeepForFill(list, *picture, before, earlier, source);
                FocusAim(aim.x, aim.y, aim.zoom_x, aim.zoom_y, shift[0] * own, shift[1] * own, aim.dense);
                if (Dev("latejit")) g_frame_jitter_x = shift[0], g_frame_jitter_y = shift[1];
            });
            // GFX-GT7-434: the draws take it on this thread, which is ahead of the one that runs the commands. Set
            // there, the next frame's first draws could still have the last frame's, and the TAA then took back one they had
            // not. (The headset's picture shook for another reason: NoGameJitter, GFX-GT7-440.) Word "latejit": as before.
            if (!Dev("latejit")) g_frame_jitter_x = shift[0], g_frame_jitter_y = shift[1];
        }
    }
    const vk::MemoryBarrier2 copied{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer | vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderStorageWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    commands.pipelineBarrier2(
        vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
}

void FrameSubmitted(Scheduler& scheduler, u64 tick) {
    std::scoped_lock lock{g_pictures_mutex};
    if (g_recorded) {
        g_timeline = scheduler.GetWorkSemaphore()->Handle();
        g_recorded->tick = tick;
        if (Pace::On() && g_recorded->layers == 2 && g_recorded->views.steps != 0) g_finish_watch.Submitted({g_timeline, tick, g_recorded->views.steps});
        g_recorded = nullptr;
    }
}

} // namespace Vulkan::RytyVr

#endif // RYGT_OPENXR
