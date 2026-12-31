// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: ryty-replay plays work for the renderer (libs\libSceVideoOut.prx) without the game and compares two runs, for
// example one recorder with three. Each run is a process of its own: the renderer reads its switches once.
//
//   ryty-replay selftest <folder> [--loops n] [--plant loop] [--hold-b] [--window]
//   ryty-replay record <folder> [--once]              waits beside the game and saves its memory when Ctrl+F9 records a picture
//   ryty-replay study <folder> --recording <picture>  plays a recorded picture: one recorder four times (--base), then three
//       --lose n       with three recorders every n-th draw of a helper is left out: the comparison must find it
//       --delay seed   with three recorders their threads wait now and then, differently with each seed
//   ryty-replay recordtest <folder> [--die] [--mb n] [--recording <picture>] [--keep]
//                                                     a recorded picture is recorded again while it is played: the new one has to
//                                                     come to the same pictures; without --recording the same with the self-test's picture, recorded from a run of its own
//
// The self-test's picture is made here, word by word: the graphics queue and a compute queue wait for each other, a label tells
// the end, the display's colour changes. It has no draws, so it says nothing about several recorders yet: it proves the program,
// the game's memory at its addresses, both queues, labels, flips and the comparison.
//   --plant loop   the second run finds one word changed in that loop: the comparison must name it (ends with 1)
//   --die          the helper ends while the recorded run is stopped: that run must go on to its end
//   --hold-b       the compute queue's work is left out: the program must say what the graphics wait for (ends with 3)

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <unordered_map>
#include <utility>
#include <vector>

#include <windows.h>
#include <tlhelp32.h> // (after it)
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")

#define XXH_INLINE_ALL
#include <xxhash.h>
#include "ryty_gpu/ryty_replay_format.h"
#include "ryty_gpu/ryty_replay_share.h"

namespace {

using u32 = std::uint32_t;
using s32 = std::int32_t;
using u64 = std::uint64_t;
using s64 = std::int64_t;

#define GUEST __attribute__((sysv_abi))

constexpr u64 kImage = 0x140000000, kImageSize = 0x8165000; // where the game's program lies
constexpr u64 kMemory = 0x1000000000, kMemorySize = 32 << 20;
constexpr u32 kWidth = 1920, kHeight = 1080, kBuffers = 3;

/// What of the 32 MB is where.
constexpr u64 kBufferSize = 8 << 20;             // display buffers 0 to 2
constexpr u64 kWork = kMemory + 24 * (1 << 20);  // behind them
constexpr u64 kLabelA = kWork, kLabelB = kWork + 0x100, kLabelC = kWork + 0x200, kReadPointer = kWork + 0x300, kPlant = kWork + 0x400;
constexpr u64 kGraphics = kWork + 0x10000, kRing = kWork + 0x20000;
constexpr u32 kRingWords = 4096, kWordsALoop = 16;

enum Result : int { Equal = 0, Different = 1, Failed = 2, Hangs = 3 };

struct Options {
    std::filesystem::path root;
    u32 loops = 100;
    u32 plant = ~0u;
    bool hold_b = false;
    bool window = false;
    bool once = false;
    bool die = false;
    bool keep = false; ///< recordtest: the recording it makes stays
    u32 card_kinds = 0b1110; ///< --card: which kinds of card-memory.bin are laid over the memory (1 << RytyReplay::CardMemoryKind)
    bool no_card = false; ///< without what the card held when it was recorded
    u32 mb = 0; ///< more memory for the self-test's run, in many small mappings as the game has them
    bool ask = false;     ///< the self-test's run asks to be recorded
    u32 skip = 2;         ///< loops of a recording that are not compared: the first ones find other states than the later
    u32 limit_ms = 60000; ///< for a loop of a recording: the first builds its pipelines
    std::filesystem::path recording;
    std::filesystem::path look; ///< a folder: the last loop's pictures are written there
    u32 base = 4; ///< runs of one recorder: what differs among them is noise
    std::wstring lose, delay; ///< only for the run with several recorders: see ryty_replay_record.h
    u64 dump = 0; ///< 64 KB of the game's memory from here on are kept after each loop, for each run
    std::wstring without; ///< compute programs left out in every run, in hex
    /// --warm: of a series so many pictures are played first, for the renderer to have learned what it does only later (that a fill clears
    /// a depth picture, say, once that has been drawn: some are drawn every third picture only); then all begins anew.
    u32 warm = 8;
    u32 flight = 0; ///< --flight n: a series at full speed after it was played carefully; so many pictures at once at most (replay_flight.inl)
    bool loose = false;   ///< --loose: memory is written over while the card may still read it
    u32 turns = 65536;    ///< --turns: a shader's loops end after so many; 0: as the game has them (some hang the card on a recording's data)
    std::wstring recorders = L"1"; ///< long
    std::wstring disturb;          ///< <hex address>,<hex size>,<kind>,<first loop>,<last loop>: once in each of them, at another moment
    u32 gap = 0, gap_after = 0;    ///< so many pictures with nothing in them after that loop, as in a menu
    u32 pictures = 1;      ///< --pictures: of a series so many are played, each once after the loops of the first
    bool small = false; ///< of each picture only what a series keeps of it: much faster
    bool heap = false; ///< the heap is looked at after each step
    bool memory_too = false; ///< of a series the memory is compared, too: 0.2 s more a picture
    u32 series = 0;        ///< recordtest: so many pictures are recorded
    std::filesystem::path result; ///< of a child
};

void Say(const char* step) {
    std::printf("%s\n", step);
    std::fflush(stdout);
}

[[noreturn]] void End(int code) {
    std::fflush(stdout);
    std::fflush(stderr);
    TerminateProcess(GetCurrentProcess(), UINT(code)); // (the renderer's threads never end by themselves)
    std::abort();
}

[[noreturn]] void Fail(const std::string& why) {
    std::printf("FAILED: %s (Windows says %lu)\n", why.c_str(), GetLastError());
    End(Failed);
}

template <typename Function>
Function Find(HMODULE module, const char* name) {
    const auto found = GetProcAddress(module, name);
    if (!found) Fail(std::string{"no export "} + name);
    return reinterpret_cast<Function>(found);
}

HMODULE Load(const std::filesystem::path& path) {
    Say(("loading " + path.filename().string()).c_str());
    const HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) Fail("cannot load " + path.string());
    return module;
}

/// As the renderer's BufferAttribute.
struct BufferAttribute {
    u32 pixel_format, tiling;
    s32 aspect;
    u32 width, height, pitch, option, reserved0;
    u64 reserved1;
};
static_assert(sizeof(BufferAttribute) == 40);

constexpr u32 Header(u32 opcode, u32 body, bool compute) {
    return 3u << 30 | (body - 1) << 16 | opcode << 8 | (compute ? 2u : 0u);
}
u32* Put(u32* at, std::initializer_list<u32> words) {
    for (const u32 word : words) *at++ = word;
    return at;
}
constexpr u32 Low(u64 address) {
    return u32(address);
}
constexpr u32 High(u64 address) {
    return u32(address >> 32);
}
u32* WaitEqual(u32* at, u64 address, u32 value, bool compute) {
    return Put(at, {Header(0x3c, 6, compute), 3u | 1u << 4, Low(address), High(address), value, ~0u, 10});
}
u32* EndOfPipe(u32* at, u64 address, u32 value) {
    return Put(at, {Header(0x47, 5, false), 0x14u | 5u << 8, Low(address), High(address) | 1u << 29, value, 0});
}
u32* ReleaseMem(u32* at, u64 address, u32 value) {
    return Put(at, {Header(0x49, 6, true), 0x14u | 5u << 8, 1u << 29, Low(address), High(address), value, 0});
}
u32* Nothing(u32* at, bool compute) {
    return Put(at, {Header(0x10, 1, compute), 0});
}

u32& Word(u64 address) {
    return *reinterpret_cast<u32*>(address);
}

/// What the renderer and the kernel library offer, found and started.
struct Guest {
    s32 handle{};
    void (*set_state)(int, int, int, int){};
    int (*drain)(u32){};
    u64 (*hash)(u64, u64){};
    int (*set_registers)(const std::uint8_t*, u64){};
    void (*set_queue)(u32, u32){};
    int (*ask)(u32){};
    int (*queue_idle)(u32){};
    void (*recorded)(){};
    void (*card_done)(){};
    void (*note)(int){}; ///< (these: ReplayRecord::Flight)
    int (*last_use)(u64, u64, u32*){};
    int (*card_wrote)(u64){};
    int (*card_wrote_now)(u64){};
    int (*card_wrote_lately)(u64){};
    void (*waits_for)(u32, u32*){};
    u32 (*regions)(u64*, u32){};
    u32 (*drawn)(u64*, u32){};
    u64 (*left)(const u64**){};
    void (*times)(double*, int){};
    double (*slowed)(){};
    void (*handed)(u32){};
    u64 (*uses)(const void**){};
    int (*profile)(u32){}; ///< only in a build that records the speed profile (RYGT_REPLAY_TRAIN)
    void (*went)(double){};
    void (*answers)(double*, int){};
    void (*make_region)(u64, u64){};
    void (*next_picture)(){};
    void (*submission)(u32){};
    u32 (*labels_come)(u32){};
    void (*labels_anew)(){};
    u32 (*made)(){};
    void (*expect)(u32, const u64*){};
    u32 (*through)(){};
    void (*hand_in)(){};
    u64 (*progress)(u32){};
    void (*reset_progress)(){};
    void (*disturb)(u64, u64, u32){};
    int(GUEST* labels)(s32, u64*){};
    int (*pictures)(RytyReplay::PictureSink, void*, int){};
    int (*restore)(const RytyReplay::CardPicture*, const void*, const std::uint8_t*){};
    void (*forget)(u64, u64){};
    int (*is_imported)(u64, u64){};
    u64 (*draws)(){};
    void (*import)(u64, u64){};
    u64 (*sections)(){};
    int(GUEST* allocate)(s64, s64, size_t, size_t, int, s64*){};
    int(GUEST* map)(void**, size_t, int, int, s64, size_t){};
    s32(GUEST* register_buffers)(s32, s32, void* const*, s32, const BufferAttribute*){};
    s32(GUEST* flip)(s32, s32, s32, s64){};
    int(GUEST* map_queue)(u32, u32, u64, u32, u32*){};
    int(GUEST* unmap_queue)(u32){};
    s32(GUEST* submit)(u32, const u32**, u32*, const u32**, u32*){};
    void(GUEST* ding_dong)(u32, u32){};
    s32(GUEST* submit_done)(){};
};

Guest Start(const Options& options) {
    const auto libs = options.root / "libs";
    Load(libs / "libc.prx"); // first: it takes the addresses of the game's memory
    const HMODULE kernel = Load(libs / "libkernel.prx");
    const HMODULE gpu = Load(libs / "libSceVideoOut.prx");
    if (Find<int (*)()>(gpu, "RytyReplayVersion")() != 1) Fail("the renderer is of another version");
    Guest guest;
    const auto find = [](HMODULE module, const char* name, auto& function) { function = Find<std::remove_reference_t<decltype(function)>>(module, name); };
    find(gpu, "RytyReplaySetState", guest.set_state);
    find(gpu, "RytyReplayDrain", guest.drain);
    find(gpu, "RytyReplayHashMemory", guest.hash);
    find(gpu, "RytyReplaySetRegisters", guest.set_registers);
    find(gpu, "RytyReplaySetQueue", guest.set_queue);
    find(gpu, "RytyReplayAsk", guest.ask);
    find(gpu, "RytyReplayQueueIdle", guest.queue_idle);
    find(gpu, "RytyReplayRecorded", guest.recorded);
    find(gpu, "RytyReplayCardDone", guest.card_done);
    find(gpu, "RytyReplayNote", guest.note);
    find(gpu, "RytyReplayLastUse", guest.last_use);
    find(gpu, "RytyReplayCardWrote", guest.card_wrote);
    find(gpu, "RytyReplayCardWroteNow", guest.card_wrote_now);
    find(gpu, "RytyReplayCardWroteLately", guest.card_wrote_lately);
    find(gpu, "RytyReplayWaitsFor", guest.waits_for);
    find(gpu, "RytyReplayRegions", guest.regions);
    find(gpu, "RytyReplayDrawn", guest.drawn);
    find(gpu, "RytyReplayLeft", guest.left);
    find(gpu, "RytyReplayTimes", guest.times);
    find(gpu, "RytyReplaySlowed", guest.slowed);
    find(gpu, "RytyReplayHanded", guest.handed);
    find(gpu, "RytyReplayUses", guest.uses);
    guest.profile = reinterpret_cast<int (*)(u32)>(GetProcAddress(gpu, "RytyReplayProfile"));
    find(gpu, "RytyReplayWent", guest.went);
    find(gpu, "RytyReplayAnswers", guest.answers);
    find(gpu, "RytyReplayMakeRegion", guest.make_region);
    find(gpu, "RytyReplayNextPicture", guest.next_picture);
    find(gpu, "RytyReplaySubmission", guest.submission);
    find(gpu, "RytyReplayLabelsCome", guest.labels_come);
    find(gpu, "RytyReplayLabelsAnew", guest.labels_anew);
    find(gpu, "RytyReplayMade", guest.made);
    find(gpu, "RytyReplayExpect", guest.expect);
    find(gpu, "RytyReplayThrough", guest.through);
    find(gpu, "RytyReplayHandIn", guest.hand_in);
    find(gpu, "RytyReplayProgress", guest.progress);
    find(gpu, "RytyReplayResetProgress", guest.reset_progress);
    find(gpu, "RytyReplayDisturb", guest.disturb);
    find(gpu, "OcQybQejHEY", guest.labels);
    find(gpu, "RytyReplayPictures", guest.pictures);
    find(gpu, "RytyReplayRestore", guest.restore);
    find(gpu, "RytyReplayForget", guest.forget);
    find(gpu, "RytyReplayIsImported", guest.is_imported);
    find(gpu, "RytyReplayDraws", guest.draws);
    find(gpu, "RytyReplayImport", guest.import);
    find(gpu, "RytyReplaySections", guest.sections);
    find(kernel, "rTXw65xmLIA", guest.allocate);
    find(kernel, "L-Q3LEjIbgA", guest.map);
    find(gpu, "w3BY+tAEiQY", guest.register_buffers);
    find(gpu, "U46NwOiJpys", guest.flip);
    find(gpu, "29oKvKXzEZo", guest.map_queue);
    find(gpu, "ArSg-TGinhk", guest.unmap_queue);
    find(gpu, "zwY0YV91TTI", guest.submit);
    find(gpu, "bX5IbRvECXk", guest.ding_dong);
    find(gpu, "yvZ73uQUqrk", guest.submit_done);

    Say("the game's program gets its place");
    if (!VirtualAlloc(reinterpret_cast<void*>(kImage), kImageSize, MEM_RESERVE, PAGE_NOACCESS)) Fail("0x140000000 is taken");
    Find<void (*)(u64, u64)>(gpu, "RytyReplaySetImage")(kImage, kImageSize);
    guest.set_state(0, 0, 0, 0);

    Say("starting the renderer");
    guest.handle = Find<s32(GUEST*)(s32, s32, s32, const void*)>(gpu, "Up36PTk687E")(0xff, 0, 0, nullptr);
    if (guest.handle < 0) Fail("sceVideoOutOpen");
    return guest;
}

int Child(const Options& options) {
    const Guest guest = Start(options);

    Say("mapping memory");
    s64 place = -1;
    constexpr int kWriteCombined = 3, kAll = 0x33, kFixed = 0x10;
    if (guest.allocate(0, kMemorySize, kMemorySize, 0, kWriteCombined, &place) != 0 || place != 0) Fail("sceKernelAllocateDirectMemory");
    void* at = reinterpret_cast<void*>(kMemory);
    if (guest.map(&at, kMemorySize, kAll, kFixed, place, 0) != 0 || at != reinterpret_cast<void*>(kMemory)) Fail("sceKernelMapDirectMemory");
    std::memset(at, 0, kMemorySize);
    u64 noise = 88172645463325252;
    for (u64 more = 0; more < u64{options.mb} << 20; more += 256 << 10) { // no two pages alike, a hole after each mapping
        s64 where = -1;
        void* to = reinterpret_cast<void*>(0x1100000000 + more * 2);
        if (guest.allocate(0, s64{13824} << 20, 256 << 10, 0, kWriteCombined, &where) != 0 || guest.map(&to, 256 << 10, kAll, kFixed, where, 0) != 0) Fail("more memory");
        for (u64* word = static_cast<u64*>(to); word < static_cast<u64*>(to) + (32 << 10); ++word) {
            noise ^= noise << 13, noise ^= noise >> 7, noise ^= noise << 17;
            *word = noise;
        }
    }

    Say("registering the display's buffers");
    std::array<void*, kBuffers> buffers;
    for (u32 i = 0; i < kBuffers; ++i) buffers[i] = reinterpret_cast<void*>(kMemory + i * kBufferSize);
    const BufferAttribute attribute{.pixel_format = 0x80000000, .tiling = 1, .aspect = 0, .width = kWidth, .height = kHeight, .pitch = kWidth};
    if (const s32 result = guest.register_buffers(guest.handle, 0, buffers.data(), kBuffers, &attribute); result < 0) Fail("sceVideoOutRegisterBuffers");

    Say("mapping a compute queue");
    const int queue = guest.map_queue(0, 0, kRing, kRingWords, reinterpret_cast<u32*>(kReadPointer));
    if (queue <= 0) Fail("sceGnmMapComputeQueue");

    std::ofstream result{options.result};
    if (!result) Fail("cannot write " + options.result.string());
    Say("playing");
    u32 right = 0;
    for (u32 loop = 0; loop < options.loops; ++loop) {
        const u32 value = loop + 1, buffer = loop % kBuffers;
        auto* const pixels = static_cast<u32*>(buffers[buffer]);
        const u32 colour = 0xff000000u | (loop * 5 & 0xff) << 16 | (255 - (loop * 5 & 0xff)) << 8 | 0x40;
        for (u32 i = 0; i < kWidth * kHeight; ++i) pixels[i] = colour;

        // The compute queue waits for A and writes B, the graphics write A and wait for B: both have to run in turn.
        const u32 ring_at = loop * kWordsALoop % kRingWords;
        u32* ring = reinterpret_cast<u32*>(kRing) + ring_at;
        ring = WaitEqual(ring, kLabelA, value, true);
        ring = ReleaseMem(ring, kLabelB, value);
        Nothing(ring, true);
        auto* const first = reinterpret_cast<u32*>(kGraphics);
        u32* words = EndOfPipe(first, kLabelA, value); // (a WRITE_DATA goes to the card only with the next one of these)
        words = WaitEqual(words, kLabelB, value, false);
        words = EndOfPipe(words, kLabelC, value);
        const u32* list = first;
        u32 bytes = u32(words - first) * 4;

        guest.set_state(0, 0, 0, 0);
        if (options.ask && loop == 3 && guest.ask(1) == 0) Fail("nothing will be recorded");
        if (guest.submit(1, &list, &bytes, nullptr, nullptr) != 0) Fail("sceGnmSubmitCommandBuffers");
        if (!options.hold_b) guest.ding_dong(u32(queue), (ring_at + kWordsALoop) % kRingWords);
        guest.submit_done();
        guest.flip(guest.handle, s32(buffer), 1, loop);
        if (const int left = guest.drain(10000); left != 0) {
            std::printf("HANGS in loop %u (drain says %d): A is %u, B is %u, C is %u, each should be %u. ", loop, left, Word(kLabelA), Word(kLabelB),
                        Word(kLabelC), value);
            std::printf(Word(kLabelB) != value ? "The graphics queue waits for label B at %#llx, which the compute queue writes.\n"
                                               : "Label C at %#llx is still to come.\n",
                        static_cast<unsigned long long>(Word(kLabelB) != value ? kLabelB : kLabelC));
            End(Hangs);
        }
        right += Word(kLabelA) == value && Word(kLabelB) == value && Word(kLabelC) == value;
        if (loop == options.plant) Word(kPlant) = 1;
        // In pieces, so that a difference has an address.
        for (u64 part = 0; part < kMemorySize; part += 64 << 10) {
            result << loop << ' ' << std::hex << kMemory + part << ' ' << guest.hash(kMemory + part, 64 << 10) << std::dec << '\n';
        }
        if (loop == options.plant) Word(kPlant) = 0;
    }
    result.close();
    std::printf("%u loops, labels right in %u\n", options.loops, right);
    End(right == options.loops ? Equal : Failed);
}

#include "ryty_gpu/tools/replay_recording.inl"

/// Runs this program again as a child, with the switches of `extra` set.
int Run(const Options& options, const std::vector<std::pair<std::wstring, std::wstring>>& extra, bool second, const std::filesystem::path& result) {
    const std::vector<std::pair<std::wstring, std::wstring>> common{
        {L"SHADGT_GAME", L"gt7"}, {L"RYGT_NEO", L"1"}, {L"SHADGT_NEO_TV", L"1080"}, {L"RYTY_INTEROP_BASE", L"8000000000"}};
    const bool play = !options.recording.empty();
    if (play) { // as the game had them, but for where it runs
        std::ifstream recorded{options.recording / "environment.txt"};
        for (std::string line; std::getline(recorded, line);) {
            const size_t equal = line.find('=');
            if (equal == std::string::npos || line.starts_with("VK_") || line.contains("_LOG") || line.contains("FOLDER") || line.contains("DIRECTORY")) continue;
            SetEnvironmentVariableA(line.substr(0, equal).c_str(), line.substr(equal + 1).c_str());
        }
        // The player's limit of 60 pictures a second was recorded, too, and a flight stood still at it: whatever was made faster or slower,
        // 16.6 ms a picture. RYTY_REPLAY_LOCK=1: it is kept.
        if (options.flight && !_wgetenv(L"RYTY_REPLAY_LOCK")) SetEnvironmentVariableW(L"SHADGT_FPS_LOCK", L"0");
        // Its own store: the game's is never touched. And no draw is left out for a pipeline that is still to be built.
        for (const auto& [name, value] : {std::pair{L"SHADGT_STORE_KEEP", L"0"}, std::pair{L"SHADGT_ASYNC_PIPELINES", L"0"}}) SetEnvironmentVariableW(name, value);
        if (std::ifstream settings{options.recording / "settings.json"}; settings) {
            std::string text{std::istreambuf_iterator<char>{settings}, {}};
            for (const std::string_view key : {"\"full_screen\":"}) {
                if (const size_t at = text.find(key); at != std::string::npos) {
                    if (const size_t value = text.find("true", at); value != std::string::npos && value - at < key.size() + 4) text.replace(value, 4, "false");
                }
            }
            std::ofstream{options.root / "user" / "custom_configs" / "CUSA24769.json"} << text;
        }
    }
    if (options.flight) { // the tape takes memory: with little left the careful run's pipelines would go, and be built again in the flight
        for (const wchar_t* const name : {L"SHADGT_PIPELINE_IDLE_S", L"SHADGT_PIPELINE_IDLE_RAM_S"}) SetEnvironmentVariableW(name, L"100000");
    }
    SetEnvironmentVariableW(L"SHADGT_OFFLINE_RECORDER", options.ask ? (options.root / "recordings-test").c_str() : nullptr);
    for (const auto* const list : {&common, &extra}) {
        for (const auto& [name, value] : *list) SetEnvironmentVariableW(name.c_str(), value.c_str());
    }
    SetEnvironmentVariableW(L"RYTY_REPLAY_LOOPS", play && options.turns ? std::to_wstring(options.turns).c_str() : nullptr);
    SetEnvironmentVariableW(L"RYTY_REPLAY_WINDOW", options.window ? L"1" : L"0");
    SetEnvironmentVariableW(L"RYTY_REPLAY_LEAVE_OUT", options.without.empty() ? nullptr : options.without.c_str());
    std::array<wchar_t, 32768> self{};
    GetModuleFileNameW(nullptr, self.data(), DWORD(self.size()));
    std::wstring line = L"\"" + std::wstring{self.data()} + (play ? L"\" play \"" : L"\" child \"") + options.root.wstring() + L"\" --loops " + std::to_wstring(options.loops) +
                        L" --result \"" + result.wstring() + L"\"";
    if (second && options.plant != ~0u) line += L" --plant " + std::to_wstring(options.plant);
    if (options.hold_b) line += L" --hold-b";
    if (options.ask) line += L" --ask";
    if (options.no_card) line += L" --no-card";
    if (play) line += L" --card " + std::to_wstring(options.card_kinds);
    if (options.mb && !play) line += L" --mb " + std::to_wstring(options.mb);
    if (play) line += L" --recording \"" + options.recording.wstring() + L"\" --skip " + std::to_wstring(options.skip) + L" --limit " + std::to_wstring(options.limit_ms / 1000);
    if (play && options.dump) line += L" --dump " + [&] { std::array<wchar_t, 24> hex{}; std::swprintf(hex.data(), hex.size(), L"%llx", options.dump); return std::wstring{hex.data()}; }();
    if (play && !options.disturb.empty()) line += L" --disturb " + options.disturb;
    if (play && options.pictures > 1) line += L" --pictures " + std::to_wstring(options.pictures) + (options.memory_too ? L" --memory-too" : L"");
    if (play && options.small) line += L" --small";
    if (play && options.loose) line += L" --loose";
    if (play && options.flight) line += L" --flight " + std::to_wstring(options.flight);
    if (play) line += L" --warm " + std::to_wstring(options.warm);
    if (play && options.heap) line += L" --heap";
    if (options.series) line += L" --series " + std::to_wstring(options.series);
    if (play && options.gap) line += L" --gap " + std::to_wstring(options.gap) + L" --gap-after " + std::to_wstring(options.gap_after);
    if (play && !options.look.empty()) line += L" --look \"" + (options.look / result.stem()).wstring() + L"\"";
    STARTUPINFOW start{.cb = sizeof(start)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, 0, nullptr, options.root.c_str(), &start, &process)) Fail("cannot start a run");
    const DWORD minutes = options.pictures > 1 ? 10 : 3;
    if (WaitForSingleObject(process.hProcess, minutes * 60000) == WAIT_TIMEOUT) {
        TerminateProcess(process.hProcess, Hangs);
        WaitForSingleObject(process.hProcess, 5000);
        std::printf("the run took longer than %lu minutes and was ended\n", minutes);
    }
    DWORD code = Failed;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return int(code);
}

int Compare(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::ifstream first{a}, second{b};
    std::string x, y;
    u64 lines = 0, different = 0;
    while (true) {
        const bool more_x = bool(std::getline(first, x)), more_y = bool(std::getline(second, y));
        if (!more_x && !more_y) break;
        ++lines;
        if (more_x == more_y && x == y) continue;
        if (++different == 1) {
            std::printf("FIRST DIFFERENCE (loop, address, hash):\n  first run  %s\n  second run %s\n", more_x ? x.c_str() : "(nothing)",
                        more_y ? y.c_str() : "(nothing)");
        }
    }
    if (lines == 0) {
        std::printf("nothing to compare\n");
        return Failed;
    }
    std::printf(different ? "DIFFERENT: %llu of %llu pieces\n" : "equal: %llu of %llu pieces differ\n", static_cast<unsigned long long>(different),
                static_cast<unsigned long long>(lines));
    return different ? Different : Equal;
}

/// What differs between two runs of one recorder says nothing; what is different beyond that with three does.
int Study(const Options& options) {
    // Some pieces differ between two of four runs of one recorder only: with two runs alone they would count against three.
    std::vector<std::pair<const wchar_t*, std::filesystem::path>> runs;
    for (u32 i = 0; i < options.base; ++i) runs.emplace_back(L"1", options.root / ("study-1" + std::string(1, char('a' + i)) + ".txt"));
    runs.emplace_back(L"3", options.root / "study-3.txt");
    std::vector<std::vector<std::pair<std::string, std::string>>> found; ///< loop and address, hash
    for (const auto& [recorders, file] : runs) {
        std::printf("--- %ls recorder(s)\n", recorders);
        std::fflush(stdout);
        std::error_code gone;
        std::filesystem::remove(file, gone);
        const bool several = recorders[0] != L'1';
        SetEnvironmentVariableW(L"RYTY_REPLAY_LOSE", several && !options.lose.empty() ? options.lose.c_str() : nullptr);
        SetEnvironmentVariableW(L"RYTY_REPLAY_DELAY", several && !options.delay.empty() ? options.delay.c_str() : nullptr);
        if (const int code = Run(options, {{L"SHADGT_RECORDERS", recorders}}, false, file); code != 0) {
            std::printf("this run ended with %d\n", code);
            return code == Hangs ? Hangs : Failed;
        }
        auto& lines = found.emplace_back();
        std::ifstream in{file};
        for (std::string line; std::getline(in, line);) {
            const size_t cut = line.rfind(' ');
            lines.emplace_back(line.substr(0, cut), line.substr(cut + 1));
        }
    }
    const auto place = [](const std::string& key) { return key.substr(key.find(' ') + 1); };
    /// The places at which two runs differ in any loop, or that only one of them has.
    const auto differ = [&](const auto& a, const auto& b) {
        const std::map<std::string, std::string> first(a.begin(), a.end()), second(b.begin(), b.end());
        std::set<std::string> places;
        for (const auto& [key, hash] : first) {
            const auto it = second.find(key);
            if (it == second.end() || it->second != hash) places.insert(place(key));
        }
        for (const auto& [key, hash] : second) {
            if (!first.contains(key)) places.insert(place(key));
        }
        return places;
    };
    std::set<std::string> noise;
    for (u32 i = 1; i < options.base; ++i) noise.merge(differ(found[0], found[i]));
    const auto& several = found.back();
    std::set<std::string> all, beyond;
    for (const auto& [key, hash] : found[0]) all.insert(place(key));
    for (const auto& at : differ(found[0], several)) {
        if (!noise.contains(at)) beyond.insert(at);
    }
    // Against the game's own pictures of that moment. The last loop: the ones before it have built up what the recording lacks.
    if (std::ifstream list{options.recording / "game.txt"}; list) {
        std::map<std::string, std::string> game, mine;
        for (std::string key, hash; list >> key >> hash;) game[key] = hash;
        const std::string last = std::to_string(options.loops - 1) + " card";
        for (const auto& [key, hash] : found[0]) {
            if (key.starts_with(last)) mine[place(key)] = hash;
        }
        u32 same = 0, other = 0, missing = 0, unread = 0;
        std::ofstream out{options.root / "against-game.txt"};
        for (const auto& [key, hash] : game) {
            const auto it = mine.find(key);
            const char* const what = hash == "0" ? "unread" : it == mine.end() ? "missing" : it->second == hash ? "same" : "OTHER";
            ++(hash == "0" ? unread : it == mine.end() ? missing : it->second == hash ? same : other);
            out << what << ' ' << key << '\n';
        }
        std::printf("against the game's own %zu pictures: %u the same, %u other, %u not made here, %u not read\n", game.size(), same, other, missing, unread);
    }
    const auto pictures = [](const std::set<std::string>& places) { return size_t(std::ranges::count_if(places, [](const auto& at) { return at.starts_with("card"); })); };
    if (pictures(all) == 0 && !options.recording.empty()) std::printf("no pictures of the card were read: this says little\n");
    std::printf("compared in each of %u loops: %zu pieces of memory, %zu pictures\n", options.loops - options.skip + options.pictures - 1, all.size() - pictures(all), pictures(all));
    std::printf("one recorder against itself, %u runs: %zu pieces and %zu pictures differ\n", options.base, noise.size() - pictures(noise), pictures(noise));
    std::printf("three against one, beyond that: %zu pieces and %zu pictures\n", beyond.size() - pictures(beyond), pictures(beyond));
    for (const auto& [name, places] : {std::pair{"noise", &std::as_const(noise)}, std::pair{"DIFFERENT", &std::as_const(beyond)}}) {
        std::ofstream list{options.root / (std::string{name} + ".txt")};
        u32 told = 0;
        for (const auto& at : *places) {
            list << at << '\n';
            if (places == &beyond && told++ < 30) std::printf("  %s\n", at.c_str());
        }
    }
    return beyond.empty() ? Equal : Different;
}

int RecordTest(Options options) {
    const auto recordings = options.root / "recordings-test";
    std::filesystem::create_directories(recordings);
    std::set<std::filesystem::path> before;
    for (const auto& entry : std::filesystem::directory_iterator{recordings}) before.insert(entry.path());
    std::array<wchar_t, 32768> self{};
    GetModuleFileNameW(nullptr, self.data(), DWORD(self.size()));
    std::wstring line = L"\"" + std::wstring{self.data()} + L"\" record \"" + options.root.wstring() + L"\" --once" + (options.series ? L" --series 1" : L"");
    STARTUPINFOW start{.cb = sizeof(start)};
    PROCESS_INFORMATION helper{};
    SetEnvironmentVariableW(L"RYTY_REPLAY_DIE", options.die ? L"1" : nullptr);
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, 0, nullptr, options.root.c_str(), &start, &helper)) Fail("cannot start the helper");
    Sleep(500);
    const bool of_series = options.pictures > 1; // recorded while a series is played: what it writes comes at the moments the game wrote it
    options.ask = true;
    if (!of_series) options.loops = (options.recording.empty() ? 12 : 8) + options.series;
    Say("--- a run that is recorded");
    const int code = Run(options, {{L"SHADGT_RECORDERS", options.recorders}}, false, options.root / "run-1.txt");
    if (WaitForSingleObject(helper.hProcess, 3000) == WAIT_TIMEOUT) TerminateProcess(helper.hProcess, 1);
    CloseHandle(helper.hThread), CloseHandle(helper.hProcess);
    std::filesystem::path made;
    for (const auto& entry : std::filesystem::directory_iterator{recordings}) {
        if (!before.contains(entry.path())) made = entry.path();
    }
    if (options.die) {
        const bool cut_off = made.empty(); // nothing half done is left
        std::printf("%s\n", code == 0 && cut_off ? "the run went on without its helper" : "NOT as it should be");
        return code == 0 && cut_off ? Equal : Failed;
    }
    if (code != 0 || made.empty() || !std::filesystem::exists(made / "memory.idx")) {
        std::printf("the run ended with %d and %s\n", code, made.empty() ? "recorded nothing" : "its memory is not saved");
        return Failed;
    }
    {
        std::ifstream check{made / "check.txt"};
        std::printf("%s", std::string{std::istreambuf_iterator<char>{check}, {}}.c_str());
    }
    options.ask = false, options.loops = 6, options.recording = made;
    if (std::filesystem::exists(made / "start.txt")) options.loops = options.skip = 0, options.pictures = 1000; // (as many as there are)
    const int result = Study(options);
    if (options.keep) return result;
    std::error_code gone;
    std::filesystem::remove_all(made, gone); // (made here, a moment ago)
    return result;
}

int SelfTest(const Options& options) {
    const auto a = options.root / "run-1.txt", b = options.root / "run-3.txt";
    std::error_code gone;
    std::filesystem::remove(a, gone);
    std::filesystem::remove(b, gone);
    Say("--- one recorder");
    if (const int code = Run(options, {{L"SHADGT_RECORDERS", L"1"}}, false, a); code != 0) {
        std::printf("the first run ended with %d\n", code);
        return code == Hangs ? Hangs : Failed;
    }
    Say("--- three recorders");
    if (const int code = Run(options, {{L"SHADGT_RECORDERS", L"3"}}, true, b); code != 0) {
        std::printf("the second run ended with %d\n", code);
        return code == Hangs ? Hangs : Failed;
    }
    return Compare(a, b);
}

} // namespace

int wmain(int count, wchar_t** arguments) {
    if (count < 3) {
        std::printf("ryty-replay selftest|record|study|recordtest <folder> ...: see the head of tools/replay.cpp\n");
        return Failed;
    }
    const std::wstring what = arguments[1];
    Options options{.root = std::filesystem::absolute(arguments[2])};
    for (int i = 3; i < count; ++i) {
        const std::wstring name = arguments[i];
        const bool more = i + 1 < count;
        if (name == L"--window") {
            options.window = true;
        } else if (name == L"--once") {
            options.once = true;
        } else if (name == L"--mb" && more) {
            options.mb = u32(_wtoi(arguments[++i]));
        } else if (name == L"--card" && more) {
            options.card_kinds = u32(_wtoi(arguments[++i]));
        } else if (name == L"--keep") {
            options.keep = true;
        } else if (name == L"--no-card") {
            options.no_card = true;
        } else if (name == L"--die") {
            options.die = true;
        } else if (name == L"--ask") {
            options.ask = true;
        } else if (name == L"--recording" && more) {
            options.recording = std::filesystem::absolute(arguments[++i]);
        } else if (name == L"--lose" && more) {
            options.lose = arguments[++i];
        } else if (name == L"--delay" && more) {
            options.delay = arguments[++i];
        } else if (name == L"--disturb" && more) {
            options.disturb = arguments[++i];
        } else if (name == L"--gap" && more) {
            options.gap = u32(_wtoi(arguments[++i]));
        } else if (name == L"--gap-after" && more) {
            options.gap_after = u32(_wtoi(arguments[++i]));
        } else if (name == L"--pictures" && more) {
            options.pictures = std::max(u32(_wtoi(arguments[++i])), 1u);
        } else if (name == L"--small") {
            options.small = true;
        } else if (name == L"--heap") {
            options.heap = true;
        } else if (name == L"--memory-too") {
            options.memory_too = true;
        } else if (name == L"--series" && more) {
            options.series = u32(_wtoi(arguments[++i]));
        } else if (name == L"--turns" && more) {
            options.turns = u32(_wtoi(arguments[++i]));
        } else if (name == L"--recorders" && more) {
            options.recorders = arguments[++i];
        } else if (name == L"--base" && more) {
            options.base = std::clamp(u32(_wtoi(arguments[++i])), 2u, 20u);
        } else if (name == L"--dump" && more) {
            options.dump = std::wcstoull(arguments[++i], nullptr, 16);
        } else if (name == L"--look" && more) {
            options.look = std::filesystem::absolute(arguments[++i]);
        } else if (name == L"--limit" && more) {
            options.limit_ms = u32(_wtoi(arguments[++i])) * 1000;
        } else if (name == L"--without" && more) {
            options.without = arguments[++i];
        } else if (name == L"--skip" && more) {
            options.skip = u32(_wtoi(arguments[++i]));
        } else if (name == L"--hold-b") {
            options.hold_b = true;
        } else if (name == L"--warm" && more) {
            options.warm = u32(_wtoi(arguments[++i]));
        } else if (name == L"--flight" && more) {
            options.flight = u32(_wtoi(arguments[++i]));
        } else if (name == L"--loose") {
            options.loose = true;
        } else if (name == L"--loops" && more) {
            options.loops = u32(_wtoi(arguments[++i]));
        } else if (name == L"--plant" && more) {
            options.plant = u32(_wtoi(arguments[++i]));
        } else if (name == L"--result" && more) {
            options.result = arguments[++i];
        } else {
            std::printf("not known: %ls\n", name.c_str());
            return Failed;
        }
    }
    if (what == L"child") return Child(options);
    if (what == L"selftest") return SelfTest(options);
    if (what == L"record") return Record(options.once, options.series != 0);
    if (what == L"play") return Play(options);
    if (what == L"study") return Study(options);
    if (what == L"long") return Run(options, {{L"SHADGT_RECORDERS", options.recorders}}, false, options.root / "long.txt"); // many loops, one run
    if (what == L"recordtest") return RecordTest(options);
    std::printf("not known: %ls\n", what.c_str());
    return Failed;
}
