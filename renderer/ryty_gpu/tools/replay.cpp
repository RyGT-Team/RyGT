// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: ryty-replay plays work for the renderer (libs\libSceVideoOut.prx) without the game and compares two runs, for
// example one recorder with three. Each run is a process of its own: the renderer reads its switches once.
//
//   ryty-replay selftest <folder> [--loops n] [--plant loop] [--hold-b] [--window]
//
// The self-test's picture is made here, word by word: the graphics queue and a compute queue wait for each other, a label tells
// the end, the display's colour changes. It has no draws, so it says nothing about several recorders yet: it proves the program,
// the game's memory at its addresses, both queues, labels, flips and the comparison.
//   --plant loop   the second run finds one word changed in that loop: the comparison must name it (ends with 1)
//   --hold-b       the compute queue's work is left out: the program must say what the graphics wait for (ends with 3)

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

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

int Child(const Options& options) {
    const auto libs = options.root / "libs";
    Load(libs / "libc.prx"); // first: it takes the addresses of the game's memory
    const HMODULE kernel = Load(libs / "libkernel.prx");
    const HMODULE gpu = Load(libs / "libSceVideoOut.prx");

    const auto version = Find<int (*)()>(gpu, "RytyReplayVersion");
    const auto set_image = Find<void (*)(u64, u64)>(gpu, "RytyReplaySetImage");
    const auto set_state = Find<void (*)(int, int, int, int)>(gpu, "RytyReplaySetState");
    const auto drain = Find<int (*)(u32)>(gpu, "RytyReplayDrain");
    const auto hash = Find<u64 (*)(u64, u64)>(gpu, "RytyReplayHashMemory");
    if (version() != 1) Fail("the renderer is of another version");

    const auto allocate = Find<int(GUEST*)(s64, s64, size_t, size_t, int, s64*)>(kernel, "rTXw65xmLIA");
    const auto map = Find<int(GUEST*)(void**, size_t, int, int, s64, size_t)>(kernel, "L-Q3LEjIbgA");
    const auto open = Find<s32(GUEST*)(s32, s32, s32, const void*)>(gpu, "Up36PTk687E");
    const auto register_buffers = Find<s32(GUEST*)(s32, s32, void* const*, s32, const BufferAttribute*)>(gpu, "w3BY+tAEiQY");
    const auto flip = Find<s32(GUEST*)(s32, s32, s32, s64)>(gpu, "U46NwOiJpys");
    const auto map_queue = Find<int(GUEST*)(u32, u32, u64, u32, u32*)>(gpu, "29oKvKXzEZo");
    const auto submit = Find<s32(GUEST*)(u32, const u32**, u32*, const u32**, u32*)>(gpu, "zwY0YV91TTI");
    const auto ding_dong = Find<void(GUEST*)(u32, u32)>(gpu, "bX5IbRvECXk");
    const auto submit_done = Find<s32(GUEST*)()>(gpu, "yvZ73uQUqrk");

    Say("the game's program gets its place");
    if (!VirtualAlloc(reinterpret_cast<void*>(kImage), kImageSize, MEM_RESERVE, PAGE_NOACCESS)) Fail("0x140000000 is taken");
    set_image(kImage, kImageSize);
    set_state(0, 0, 0, 0);

    Say("starting the renderer");
    const s32 handle = open(0xff, 0, 0, nullptr);
    if (handle < 0) Fail("sceVideoOutOpen");

    Say("mapping memory");
    s64 place = -1;
    constexpr int kWriteCombined = 3, kAll = 0x33, kFixed = 0x10;
    if (allocate(0, kMemorySize, kMemorySize, 0, kWriteCombined, &place) != 0 || place != 0) Fail("sceKernelAllocateDirectMemory");
    void* at = reinterpret_cast<void*>(kMemory);
    if (map(&at, kMemorySize, kAll, kFixed, place, 0) != 0 || at != reinterpret_cast<void*>(kMemory)) Fail("sceKernelMapDirectMemory");
    std::memset(at, 0, kMemorySize);

    Say("registering the display's buffers");
    std::array<void*, kBuffers> buffers;
    for (u32 i = 0; i < kBuffers; ++i) buffers[i] = reinterpret_cast<void*>(kMemory + i * kBufferSize);
    const BufferAttribute attribute{.pixel_format = 0x80000000, .tiling = 1, .aspect = 0, .width = kWidth, .height = kHeight, .pitch = kWidth};
    if (const s32 result = register_buffers(handle, 0, buffers.data(), kBuffers, &attribute); result < 0) Fail("sceVideoOutRegisterBuffers");

    Say("mapping a compute queue");
    const int queue = map_queue(0, 0, kRing, kRingWords, reinterpret_cast<u32*>(kReadPointer));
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

        set_state(0, 0, 0, 0);
        if (submit(1, &list, &bytes, nullptr, nullptr) != 0) Fail("sceGnmSubmitCommandBuffers");
        if (!options.hold_b) ding_dong(u32(queue), (ring_at + kWordsALoop) % kRingWords);
        submit_done();
        flip(handle, s32(buffer), 1, loop);
        if (const int left = drain(10000); left != 0) {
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
            result << loop << ' ' << std::hex << kMemory + part << ' ' << hash(kMemory + part, 64 << 10) << std::dec << '\n';
        }
        if (loop == options.plant) Word(kPlant) = 0;
    }
    result.close();
    std::printf("%u loops, labels right in %u\n", options.loops, right);
    End(right == options.loops ? Equal : Failed);
}

/// Runs this program again as a child, with the switches of `extra` set.
int Run(const Options& options, const std::vector<std::pair<std::wstring, std::wstring>>& extra, bool second, const std::filesystem::path& result) {
    const std::vector<std::pair<std::wstring, std::wstring>> common{
        {L"SHADGT_GAME", L"gt7"}, {L"RYGT_NEO", L"1"}, {L"SHADGT_NEO_TV", L"1080"}, {L"RYTY_INTEROP_BASE", L"8000000000"}};
    for (const auto* const list : {&common, &extra}) {
        for (const auto& [name, value] : *list) SetEnvironmentVariableW(name.c_str(), value.c_str());
    }
    SetEnvironmentVariableW(L"RYTY_REPLAY_WINDOW", options.window ? L"1" : L"0");
    std::array<wchar_t, 32768> self{};
    GetModuleFileNameW(nullptr, self.data(), DWORD(self.size()));
    std::wstring line = L"\"" + std::wstring{self.data()} + L"\" child \"" + options.root.wstring() + L"\" --loops " + std::to_wstring(options.loops) +
                        L" --result \"" + result.wstring() + L"\"";
    if (second && options.plant != ~0u) line += L" --plant " + std::to_wstring(options.plant);
    if (options.hold_b) line += L" --hold-b";
    STARTUPINFOW start{.cb = sizeof(start)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, 0, nullptr, options.root.c_str(), &start, &process)) Fail("cannot start a run");
    if (WaitForSingleObject(process.hProcess, 180000) == WAIT_TIMEOUT) {
        TerminateProcess(process.hProcess, Hangs);
        WaitForSingleObject(process.hProcess, 5000);
        std::printf("the run took longer than three minutes and was ended\n");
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
        std::printf("ryty-replay selftest <folder> [--loops n] [--plant loop] [--hold-b] [--window]\n");
        return Failed;
    }
    const std::wstring what = arguments[1];
    Options options{.root = std::filesystem::absolute(arguments[2])};
    for (int i = 3; i < count; ++i) {
        const std::wstring name = arguments[i];
        const bool more = i + 1 < count;
        if (name == L"--window") {
            options.window = true;
        } else if (name == L"--hold-b") {
            options.hold_b = true;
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
    std::printf("not known: %ls\n", what.c_str());
    return Failed;
}
