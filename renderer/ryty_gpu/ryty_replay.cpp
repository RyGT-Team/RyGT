// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: what ryty-replay.exe (ryty_gpu/tools/replay.cpp) asks of the renderer. It plays work for the renderer without the
// game, so that one recorder and several can be compared. Built only with the CMake option RYGT_REPLAY; no package has it.

#include <algorithm>
#include <utility>
#include <set>
#include <string>
#include <iterator>
#include <fmt/format.h>
#include <cstdio>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <xmmintrin.h>

#include "common/thread_waits.h"
#include "common/logging/log.h"
#include "common/perf_monitor.h"
#include "core/guest_hash.h"
#include "core/memory.h"
#include "ryty_gpu/gt7_late_frames.h"
#include "ryty_gpu/ryty_replay_format.h"
#include "ryty_gpu/ryty_replay_record.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Libraries::GnmDriver {
void ReplaySetQueue(u32 gnm_vqid, u32 next); // gnmdriver.cpp
}
namespace Core::RytyMemory {
void SetReplayImage(VAddr base, u64 size); // ryty_core_shims.cpp
}

namespace Vulkan {

void RytyReplaySetSignals(bool in_race, bool running, bool on_track, bool idle_demo); // ryty_game_patch.cpp

/// The recorder's: what waits to go back to the game's memory goes now, small pictures included. Then the card finishes.
std::vector<std::pair<VAddr, VAddr>> NativeRenderer::ReplayRegions() {
    std::scoped_lock lock{mutex};
    std::vector<std::pair<VAddr, VAddr>> all;
    for (const auto& [begin, region] : regions) {
        if (region.buffer) all.emplace_back(region.begin, region.end);
    }
    return all;
}
std::vector<std::pair<VAddr, VAddr>> NativeRenderer::ReplayDrawn() {
    std::scoped_lock lock{mutex};
    std::vector<std::pair<VAddr, VAddr>> all;
    registry->ForEachImage([&](Native::ImageEntry& entry) {
        if (entry.from_cpu || !entry.image || entry.reused.load() || entry.write_version.load() == 0 || entry.info.guest_size == 0) return;
        all.emplace_back(entry.info.guest_address, entry.info.guest_address + entry.info.guest_size);
    });
    std::ranges::sort(all);
    size_t last = 0;
    for (size_t i = 1; i < all.size(); ++i) {
        if (all[i].first <= all[last].second) all[last].second = std::max(all[last].second, all[i].second);
        else all[++last] = all[i];
    }
    if (!all.empty()) all.resize(last + 1);
    return all;
}
void NativeRenderer::ReplayMakeRegion(VAddr begin, VAddr end) {
    std::scoped_lock lock{mutex};
    if (!RegionOver(begin, end - begin)) MakeRegion(begin, end - begin, false);
}
void NativeRenderer::ReplayHandIn() {
    SubmitAsync(); // the compute lanes
    r.scheduler.Flush();
}

void NativeRenderer::ReplayDrain() {
    {
        std::scoped_lock lock{mutex};
        for (auto* const entry : frame_writebacks) {
            if (std::ranges::find(writebacks, entry) == writebacks.end()) writebacks.push_back(entry);
        }
        frame_writebacks.clear();
        // What GT7's culling jobs wrote is held until another kind of job comes (PERF-GT7-833): here none may, and who looks into the
        // game's memory for the card's results took them for the processor's.
        CloseHeldWritebacks();
        if (!writebacks.empty()) {
            Begin();
            GlobalBarrier();
        }
    }
    SubmitAsync(); // the last compute jobs may be in a list that is still open: nobody waited for those
    r.scheduler.Finish();
    if (Semaphore* const lanes = r.scheduler.lanes_timeline.load(std::memory_order_acquire)) {
        lanes->Wait(lanes->CurrentTick() - 1);
    }
}

void NativeRenderer::ReplayDisturb(VAddr address, u64 size, u32 kind) {
    if (kind >= 3) {
        // As a pass that is not in the picture leaves it: a target of twice the height, in place of the one there. 3: of another
        // format of 32 bits.
        const auto* const old = registry->FindExisting(address, [&](const Native::ImageEntry& entry) {
            return !entry.from_cpu && entry.info.guest_size == size && entry.info.num_bits == 32 && !entry.info.props.is_depth;
        });
        if (!old) {
            LOG_ERROR(Render, "DIAG-SGT-522: no target of {:#x} bytes at {:#x}", size, address);
            return;
        }
        auto info = old->info;
        info.size.height *= 2;
        if (kind == 3) info.pixel_format = vk::Format::eA2B10G10R10UnormPack32;
        info.UpdateSize();
        registry->Invalidate(address, size, Native::ImageRegistry::Stale::Unmap);
        std::scoped_lock lock{mutex};
        auto* const made = registry->Find(info, true, frame);
        LOG_WARNING(Render, "DIAG-SGT-522: a target of {}x{} over the one of {}x{}: {}", info.size.width, info.size.height, old->info.size.width,
                    old->info.size.height, made != nullptr);
    } else if (kind == 1) {
        registry->CpuWrite(address, size, size);
    } else {
        registry->Invalidate(address, size, Native::ImageRegistry::Stale::Unmap);
    }
}

/// RYTY_REPLAY_READS=<file>: what each program has bound, by picture of the game, in the order of the first time: memory, and pictures.
namespace {
std::FILE* NoteReads() {
    static std::FILE* const file = [] {
        const char* const env = std::getenv("RYTY_REPLAY_READS");
        return env ? std::fopen(env, "wb") : nullptr;
    }();
    return file;
}
bool FirstNote(u64 frame, const std::array<u64, 4>& what) {
    static const auto at = [] { // RYTY_REPLAY_READS_AT=<from>-<to>[,<from>-<to>]: only these frames, as of a careful run and its flight
        std::array<unsigned long long, 4> places{0, ~0ull, 1, 0};
        if (const char* const env = std::getenv("RYTY_REPLAY_READS_AT")) std::sscanf(env, "%llu-%llu,%llu-%llu", &places[0], &places[1], &places[2], &places[3]);
        return places;
    }();
    if ((frame < at[0] || frame > at[1]) && (frame < at[2] || frame > at[3])) return false;
    static std::mutex mutex;
    static std::set<std::array<u64, 4>> told;
    static u64 of = ~u64{0};
    std::scoped_lock lock{mutex};
    if (std::exchange(of, frame) != frame) told.clear();
    return told.insert(what).second;
}
} // namespace

/// What the card or the decoder has ever been given of the game's heaps, by 64 KB. GT7 writes there all the time, and next to none of it
/// is for the card: 139 of 159 MB a picture that a recording kept were never read.
namespace {
constexpr u64 kHeaps = 0x8000000000, kHeapsEnd = 0xfc00000000;
std::array<std::atomic<u64>, ((kHeapsEnd - kHeaps) >> 22)> g_reads{};
} // namespace

void NativeRenderer::ReplayMarkRead(VAddr address, u64 size, bool card) noexcept {
    if (card) ReplayRecord::Flight::Used(address, size);
    if (address < kHeaps || address >= kHeapsEnd || size == 0 || size > 64_MB) return;
    for (u64 block = (address - kHeaps) >> 16, last = (std::min(address + size, kHeapsEnd) - 1 - kHeaps) >> 16; block <= last; ++block) {
        auto& word = g_reads[block >> 6];
        const u64 bit = u64{1} << (block & 63);
        if (!(word.load(std::memory_order_relaxed) & bit)) word.fetch_or(bit, std::memory_order_relaxed);
    }
}

/// Below the heaps: always.
bool NativeRenderer::ReplayCardReads(VAddr page) noexcept {
    if (page < kHeaps || page >= kHeapsEnd) return true;
    const u64 block = (page - kHeaps) >> 16;
    return g_reads[block >> 6].load(std::memory_order_relaxed) >> (block & 63) & 1;
}

/// RYTY_REPLAY_PRINTS=<file>: a fingerprint of each small range a job has bound, as it is when the job is recorded, by its place in its
/// lane: what a flight's job reads can be held against the careful run's. Records of 176 bytes.
static void NotePrint(VAddr address, u64 size, u32 write, u64 program) {
    static std::FILE* const file = [] {
        const char* const env = std::getenv("RYTY_REPLAY_PRINTS");
        std::FILE* const opened = env ? std::fopen(env, "wb") : nullptr;
        if (opened) std::setvbuf(opened, nullptr, _IOFBF, 1 << 24);
        return opened;
    }();
    if (!file || size == 0 || size > 64_KB || !Core::RytyMemory::IsGuestReadable(address, size)) return;
    thread_local ReplayRecord::Flight::Place at;
    thread_local std::set<std::array<u64, 3>> told;
    const auto here = ReplayRecord::Flight::Here();
    if (std::exchange(at, here) != here) told.clear();
    if (!told.insert({program | u64{write >= 16 ? 2u : write == 2 ? 1u : 0u} << 60, address, size}).second) return;
    struct {
        u32 run, lane, labels, write;
        u64 program, address, size, hash;
        std::array<u32, 32> first; ///< words
    } print{here.run, here.lane, here.labels, write, program, address, size, Core::RytyMemory::HashGuestMemory(address, size), {}};
    std::memcpy(print.first.data(), reinterpret_cast<const void*>(address), std::min<u64>(size, sizeof(print.first)));
    static std::mutex mutex;
    std::scoped_lock lock{mutex};
    std::fwrite(&print, sizeof(print), 1, file);
}
void NativeRenderer::ReplayNoteSourceIn(VAddr address, u64 size, u32 bound, u64 program) {
    NotePrint(address, size, 16 + bound, program);
}
[[maybe_unused]] static const bool g_prints_too = (ReplayRecord::Flight::g_print = &NotePrint, true);

void NativeRenderer::ReplayNoteRead(VAddr address, u64 size, bool write, u64 program, u64 frame) noexcept {
    if (!ReplayQuiet()) ReplayNoteReadIn(address, size, write, program, frame);
}
void NativeRenderer::ReplayNoteBound(VAddr base, u64 size, u32 records, u64 program, u64 frame) noexcept {
    ReplayNoteRead(base, records == UINT32_MAX ? std::min<u64>(size, ReplayOpenRead) : size, false, program, frame);
}
void NativeRenderer::ReplayNoteBuffer(bool bindable, VAddr base, u64 size, u32 records, bool written, const Shader::Info& stage, u64 frame) noexcept {
    if (ReplayQuiet()) return;
    if (bindable) ReplayNoteReadIn(base, !written && records == UINT32_MAX ? std::min<u64>(size, ReplayOpenRead) : size, written, stage.pgm_hash, frame);
    for (const u64 from : stage.flattened_ud_src) {
        if (from > 0x100000000) ReplayNoteReadIn(from & ~u64{4095}, 4096, false, stage.pgm_hash, frame);
    }
}
void NativeRenderer::ReplayNoteCards(const std::pair<VAddr, u64>* writes, size_t count) noexcept {
    for (size_t i = 0; i < count; ++i) ReplayNoteCard(writes[i].first, writes[i].second, false);
}
void NativeRenderer::ReplayNoteSource(VAddr address, u64 size, u32 bound, u64 program) noexcept {
    if (!ReplayQuiet()) ReplayNoteSourceIn(address, size, bound, program);
}
void NativeRenderer::ReplayNotePicture(const Native::ImageEntry& entry, bool write, u64 program, u64 frame) noexcept {
    if (!ReplayQuiet()) ReplayNotePictureIn(entry, write, program, frame);
}
void NativeRenderer::ReplayNoteQuick(VAddr address, u64 size, u64 frame) noexcept {
    ReplayNoteRead(address, size, false, ReplayAnyRead, frame);
}
void NativeRenderer::ReplayNotePlanned(u32 mode, VAddr base, u64 size, u32 kind, u64 program, u64 frame) noexcept {
    if (mode == 0 || base == 0) return;
    const bool open = kind >= BufferArea::OpenView && kind != BufferArea::NoKind;
    ReplayNoteRead(base, open ? std::min<u64>(size, ReplayOpenRead) : size, false, program, frame);
}
void NativeRenderer::ReplayNoteReadIn(VAddr address, u64 size, bool write, u64 program, u64 frame) {
    ReplayMarkRead(address, size);
    NotePrint(address, size, write, program);
    ReplayRecord::Flight::NoteBound(address, size, write, program);
    ReplayRecord::Flight::TellWords("bound", address, size, write, program);
    if (write) ReplayRecord::Flight::CardWrites(address, size); // (a job that is repeated as it was is noted nowhere else)
    if (!NoteReads() || !FirstNote(frame, {program, address, size, write})) return;
    // What a small one holds now: for a program's constants that is what it gets.
    std::string holds;
    if (!write && size <= 8192) {
        std::vector<u32> words(size / 4);
        Core::Memory::Instance()->CopySparseMemory(address, reinterpret_cast<u8*>(words.data()), words.size() * 4);
        for (const u32 word : words) fmt::format_to(std::back_inserter(holds), "{:x}.", word);
    }
    std::fprintf(NoteReads(), "%llu %llx %llx %llx %d%s%s\n", (unsigned long long)frame, (unsigned long long)program, (unsigned long long)address, (unsigned long long)size, int(write),
                 holds.empty() ? "" : " holds ", holds.c_str());
}

void NativeRenderer::ReplayNotePictureIn(const Native::ImageEntry& entry, bool write, u64 program, u64 frame) {
    const u64 version = entry.write_version.load();
    ReplayMarkRead(entry.info.guest_address, entry.info.guest_size);
    if (!NoteReads() || !FirstNote(frame, {program, u64(uintptr_t(&entry)), version, 2 + u64(write)})) return;
    const auto& info = entry.info;
    std::fprintf(NoteReads(), "%llu %llx %llx %llx %d picture %ux%ux%u layers %u format %u version %llu %s\n", (unsigned long long)frame, (unsigned long long)program,
                 (unsigned long long)info.guest_address, (unsigned long long)info.guest_size, int(write), info.size.width, info.size.height, info.size.depth, info.resources.layers,
                 u32(info.pixel_format), (unsigned long long)version, entry.from_cpu ? "texture" : "target");
}

/// In a replay a buffer outside of the game's own memory: garbage, where the game has used the memory of a job's arguments again before
/// it was saved. There lies this process' heap (0x80... and up); the job would write over it.
bool NativeRenderer::ReplayForeign(VAddr address, u64 size, bool write, u64 program) {
    static const bool replays = std::getenv("RYTY_REPLAY_WINDOW") != nullptr; // (set for each run)
    const bool foreign = address < 0x100000000 || address + size > 0xfc00000000 || (address < 0x9000000000 && address + size > 0x8000000000);
    if (!replays || !foreign) return false;
    static std::atomic<u32> count{};
    if (const u32 n = ++count; n <= 40 || n % 1000 == 0) {
        LOG_ERROR(Render, "DIAG-SGT-522: left out, not the game's memory: {:#x}+{:#x}, {} by program {:#x} ({} so far)", address, size,
                  write ? "written" : "read", program, n);
    }
    return true;
}

namespace ReplayTest {

namespace {
const std::pair<char, double>& SlowAsked() {
    static const std::pair<char, double> asked = [] {
        const char* const env = std::getenv("RYTY_REPLAY_SLOW");
        return env && *env && env[1] == ',' ? std::pair{*env, std::atof(env + 2)} : std::pair{' ', 0.0};
    }();
    return asked;
}
std::atomic<u64> g_slowed_ns{};
} // namespace
double SlowBy(Stage stage) noexcept {
    return SlowAsked().first == char(stage) ? SlowAsked().second : 0.0;
}
void Slow(Stage stage) noexcept {
    const double us = SlowBy(stage);
    if (us <= 0) return;
    const auto from = std::chrono::steady_clock::now();
    const auto until = from + std::chrono::nanoseconds{s64(us * 1000)};
    auto now = from;
    while (now < until) _mm_pause(), now = std::chrono::steady_clock::now();
    g_slowed_ns.fetch_add(u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - from).count()), std::memory_order_relaxed);
}
double SlowedMs() noexcept {
    return double(g_slowed_ns.load()) / 1e6;
}
bool LosesDraw() noexcept {
    static const u32 every = [] {
        const char* const env = std::getenv("RYTY_REPLAY_LOSE");
        return env ? u32(std::strtoul(env, nullptr, 10)) : 0;
    }();
    static std::atomic<u32> count{};
    return every != 0 && t_recorder_slot != 0 && (count.fetch_add(1, std::memory_order_relaxed) + 1) % every == 0;
}

void Delay(u32 place) noexcept {
    static const u64 seed = [] {
        const char* const env = std::getenv("RYTY_REPLAY_DELAY");
        return env ? std::strtoull(env, nullptr, 10) : 0;
    }();
    if (seed == 0) return;
    static std::atomic<u64> count{};
    u64 mix = (seed * 0x9e3779b97f4a7c15 + place) ^ count.fetch_add(1, std::memory_order_relaxed) * 0xbf58476d1ce4e5b9;
    mix ^= mix >> 31, mix *= 0x94d049bb133111eb, mix ^= mix >> 29;
    if (mix % 4 != 0) return;
    const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds{(mix >> 8) % 200};
    while (std::chrono::steady_clock::now() < end) _mm_pause();
}

} // namespace ReplayTest

/// Programs that would run for ever on what a recording does not hold (what the card made in the pictures before).
namespace {
std::FILE* UsesFile() noexcept {
    static std::FILE* const file = [] {
        const char* const env = std::getenv("RYTY_REPLAY_USES");
        return env ? std::fopen(env, "wb") : nullptr;
    }();
    return file;
}
} // namespace

bool NativeRenderer::ReplayListsUses() noexcept {
    return UsesFile() != nullptr;
}

/// Each pipeline once a frame and target: which ones are not used while a race is paused.
void NativeRenderer::ReplayNoteUse(u64 frame, char kind, u64 pipeline, u64 program, const Native::ImageEntry* target) {
    static std::mutex mutex;
    static std::set<std::pair<u64, u64>> told;
    static u64 of = ~u64{0};
    std::scoped_lock lock{mutex};
    if (std::exchange(of, frame) != frame) told.clear();
    if (!told.insert({pipeline, target ? target->info.guest_address : 0}).second) return;
    std::fprintf(UsesFile(), "%llu %c %llx %llx %llx %ux%u f%u %llu\n", (unsigned long long)frame, kind, (unsigned long long)pipeline, (unsigned long long)program,
                 (unsigned long long)(target ? target->info.guest_address : 0), target ? target->info.size.width : 0, target ? target->info.size.height : 0,
                 target ? u32(target->info.pixel_format) : 0, (unsigned long long)(target ? target->info.guest_size : 0));
}

bool NativeRenderer::ReplayLeavesOut(u64 program) {
    static const std::vector<u64> programs = [] {
        std::vector<u64> list;
        const char* const env = std::getenv("RYTY_REPLAY_LEAVE_OUT");
        for (const char* at = env ? env : ""; *at;) {
            char* end = nullptr;
            const u64 value = std::strtoull(at, &end, 16);
            if (end == at) break;
            list.push_back(value);
            at = *end == ',' ? end + 1 : "";
        }
        return list;
    }();
    if (programs.empty() || std::ranges::find(programs, program) == programs.end()) return false;
    // RYTY_REPLAY_LEAVE_OUT_AT=<from>-<to>: only in these of the renderer's frames, as while the game builds them.
    static const auto at = [] {
        unsigned long long from = 0, to = ~0ull;
        if (const char* const env = std::getenv("RYTY_REPLAY_LEAVE_OUT_AT")) std::sscanf(env, "%llu-%llu", &from, &to);
        return std::pair{from, to};
    }();
    if (frame < at.first || frame > at.second) return false;
    std::fprintf(stderr, "[replay] frame %llu: a job of %llx left out\n", (unsigned long long)frame, (unsigned long long)program);
    return true;
}

} // namespace Vulkan

namespace {

template <typename Condition>
bool WaitUntil(std::chrono::steady_clock::time_point end, Condition&& condition) {
    while (!condition()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(std::chrono::microseconds{50});
    }
    return true;
}

} // namespace

extern "C" {

__declspec(dllexport) int RytyReplayVersion() {
    return 1;
}

/// Where the game's own image would lie. Before the first other call into the renderer.
__declspec(dllexport) void RytyReplaySetImage(u64 base, u64 size) {
    Core::RytyMemory::SetReplayImage(base, size);
}

/// What only the game's patched code tells, before each picture. Without it the renderer takes the ways of the menus.
__declspec(dllexport) void RytyReplaySetState(int in_race, int running, int on_track, int ahead) {
    Vulkan::RytyReplaySetSignals(in_race != 0, running != 0, on_track != 0, false);
    Vulkan::Gt7LateFrames::ReplayNext(ahead != 0);
}

/// Until everything handed in is decoded, recorded and done on the card, and is back in memory. 0, or what is not done in time.
__declspec(dllexport) int RytyReplayDrain(u32 limit_ms) {
    std::fflush(nullptr); // the files of fingerprints: ryty-replay ends without closing them
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds{limit_ms};
    if (!liverpool) return 1;
    if (!WaitUntil(end, [] { return liverpool->IsGpuIdle(); })) {
        LOG_ERROR(Render, "DIAG-SGT-522: the command thread is not through: {}", liverpool->ReplayWhatStands());
        return 2;
    }
    auto* const rasterizer = liverpool->GetRasterizer();
    if (!rasterizer || !rasterizer->Native()) return 3;
    liverpool->SendCommand<true>([rasterizer] { rasterizer->Native()->ReplayDrain(); });
    if (!WaitUntil(end, [rasterizer] { return !rasterizer->DeferredFencesPending(); })) {
        LOG_ERROR(Render, "DIAG-SGT-522: labels are not written");
        return 4;
    }
    return 0;
}

/// Of the game's memory, also where the renderer has closed pages.
__declspec(dllexport) u64 RytyReplayHashMemory(u64 address, u64 size) {
    return Core::RytyMemory::HashGuestMemory(address, size);
}


/// The command processor's registers of a recording (File::Kind::Registers). Only after RytyReplayDrain. 1: they are of another
/// build of the renderer.
__declspec(dllexport) int RytyReplaySetRegisters(const u8* data, u64 size) {
    if (!liverpool) return 1;
    u64 bytes = 0;
    liverpool->ReplayState([&](void*, u64 part) { bytes += part; });
    if (bytes != size) return 1;
    liverpool->ReplayState([&](void* to, u64 part) {
        std::memcpy(to, data, part);
        data += part;
    });
    liverpool->ReplayStateChanged();
    return 0;
}

/// The word of a mapped compute queue's ring the next sceGnmDingDong begins at.
__declspec(dllexport) void RytyReplaySetQueue(u32 queue, u32 next) {
    Libraries::GnmDriver::ReplaySetQueue(queue, next);
}

/// Each picture the card holds. After RytyReplayDrain. Not 0: not all could be read.
__declspec(dllexport) int RytyReplayPictures(RytyReplay::PictureSink sink, void* context, int small) {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    if (!rasterizer || !rasterizer->Native()) return 1;
    int result = 1;
    liverpool->SendCommand<true>([&] { result = rasterizer->Native()->ReplayPictures(sink, context, small != 0); });
    return result;
}

/// All the renderer holds of this memory goes, as if the game had unmapped it and mapped it anew. After RytyReplayDrain.
__declspec(dllexport) void RytyReplayForget(u64 address, u64 size) {
    if (auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr) {
        rasterizer->UnmapMemory(address, size);
        rasterizer->MapMemory(address, size);
    }
}

/// Draws recorded so far.
__declspec(dllexport) u64 RytyReplayDraws() {
    return Common::GetWorkCounters().draws.load();
}
/// The card has this memory already.
__declspec(dllexport) int RytyReplayIsImported(u64 address, u64 size) {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    auto* const direct = rasterizer ? rasterizer->GetBufferCache().GetDirectMemory() : nullptr;
    return direct && direct->ReplayIsImported(address, size) ? 1 : 0;
}
/// It gets it now: a game's memory has long been with the card when it races.
/// The card's own areas: how many there are, and the first `most` of them (begin, end). After RytyReplayDrain.
__declspec(dllexport) u32 RytyReplayRegions(u64* areas, u32 most) {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    if (!rasterizer || !rasterizer->Native()) return 0;
    std::vector<std::pair<VAddr, VAddr>> all;
    liverpool->SendCommand<true>([&] { all = rasterizer->Native()->ReplayRegions(); });
    for (u32 i = 0; i < std::min<size_t>(all.size(), most); ++i) areas[i * 2] = all[i].first, areas[i * 2 + 1] = all[i].second;
    return u32(all.size());
}
__declspec(dllexport) u32 RytyReplayDrawn(u64* ranges, u32 most) {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    if (!rasterizer || !rasterizer->Native()) return 0;
    std::vector<std::pair<VAddr, VAddr>> all;
    liverpool->SendCommand<true>([&] { all = rasterizer->Native()->ReplayDrawn(); });
    for (u32 i = 0; i < std::min<size_t>(all.size(), most); ++i) ranges[i * 2] = all[i].first, ranges[i * 2 + 1] = all[i].second;
    return u32(std::min<size_t>(all.size(), most));
}
__declspec(dllexport) void RytyReplayMakeRegion(u64 begin, u64 end) {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    if (rasterizer && rasterizer->Native()) liverpool->SendCommand<true>([&] { rasterizer->Native()->ReplayMakeRegion(begin, end); });
}
__declspec(dllexport) void RytyReplayImport(u64 address, u64 size) {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    auto* const direct = rasterizer ? rasterizer->GetBufferCache().GetDirectMemory() : nullptr;
    if (direct) liverpool->SendCommand<true>([&] { direct->EnsureImported(address, size); });
}

/// One level of a picture the card had when a series began (File: card-pictures.bin). After RytyReplayDrain, before the first submission.
__declspec(dllexport) int RytyReplayRestore(const RytyReplay::CardPicture* head, const void* info, const u8* bytes) {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    if (!rasterizer || !rasterizer->Native()) return 1;
    int result = 1;
    liverpool->SendCommand<true>([&] { result = rasterizer->Native()->ReplayRestore(*head, info, bytes); });
    return result;
}

/// How many passes were recorded as shared ones so far.
__declspec(dllexport) u64 RytyReplaySections() {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    return rasterizer && rasterizer->Native() ? rasterizer->Native()->ReplaySections() : 0;
}

/// What a write or an unmapping of the game's does to the pictures there (kind 1: written, 2: unmapped), from any thread, at any time.
__declspec(dllexport) void RytyReplayDisturb(u64 address, u64 size, u32 kind) {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    if (rasterizer && rasterizer->Native()) rasterizer->Native()->ReplayDisturb(address, size, kind);
}

/// Until the card is through with all that was recorded so far.
__declspec(dllexport) void RytyReplayCardDone() {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    if (rasterizer && rasterizer->Native()) liverpool->SendCommand<true>([rasterizer] { rasterizer->Native()->ReplayDrain(); });
}

/// How far the decoder is with a queue since the last RytyReplayResetProgress (see ryty_replay_record.h).
__declspec(dllexport) u64 RytyReplayProgress(u32 queue) {
    return Vulkan::ReplayRecord::Progress(queue);
}
__declspec(dllexport) void RytyReplayResetProgress() {
    Vulkan::ReplayRecord::ResetProgress();
}

__declspec(dllexport) void RytyReplayNote(int on) {
    Vulkan::ReplayRecord::Flight::Note(on != 0);
    // What is asked for by a switch is noted in the flight, too.
    bool asked = false;
    for (const char* const name : {"RYTY_REPLAY_PRINTS", "RYTY_REPLAY_DONE", "RYTY_REPLAY_KEPT", "RYTY_REPLAY_WORDS", "RYTY_REPLAY_READS", "RYTY_REPLAY_SPY", "RYTY_REPLAY_DUMP", "RYTY_REPLAY_EVENTS", "RYTY_REPLAY_LOUD"}) asked |= std::getenv(name) != nullptr;
    Vulkan::NativeRenderer::replay_quiet.store(!on && !asked, std::memory_order_relaxed);
    Shader::g_replay_tables = !on && !asked ? nullptr : Shader::g_replay_tables;
}
/// Whether the card has written in that page since the game did.
__declspec(dllexport) int RytyReplayCardWrote(u64 page) {
    return Vulkan::NativeRenderer::ReplayCardWrote(page) ? 1 : 0;
}
__declspec(dllexport) int RytyReplayCardWroteLately(u64 address) {
    return Vulkan::ReplayRecord::Flight::CardWroteLately(address) ? 1 : 0;
}
__declspec(dllexport) int RytyReplayCardWroteNow(u64 address) {
    return Vulkan::ReplayRecord::Flight::CardWroteNow(address) ? 1 : 0;
}
/// The card's times since `anew` was asked for last, for each of its two queues: ms at work, ms from first to last, lists, ms of gaps under 0.1,
/// ms of longer ones; then the threads' waits for one another in ms (Common::ThreadWaits, in its order).
__declspec(dllexport) void RytyReplayTimes(double* out, int anew) {
    using namespace Vulkan::ReplayRecord;
    static const double ticks_a_ms = [] {
        const auto from = std::chrono::steady_clock::now();
        const u64 ticks = __rdtsc();
        while (std::chrono::steady_clock::now() - from < std::chrono::milliseconds{20}) _mm_pause();
        return double(__rdtsc() - ticks) / std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
    }();
    const auto& w = Common::thread_waits;
    const std::array<const std::atomic<u64>*, 8> waits{&w.recorder_dry, &w.recorder_chunk, &w.recorder_ends, &w.recorder_alone, &w.recorder_ring, &w.commands_dry, &w.commands_chunk, &w.decoder_drain};
    static std::array<u64, 8> before{};
    std::scoped_lock lock{g_card_time_mutex};
    if (anew) {
        g_card_time = {};
        for (size_t i = 0; i < waits.size(); ++i) before[i] = waits[i]->load(std::memory_order_relaxed);
        return;
    }
    for (const CardTime& its : g_card_time) {
        double small = 0, large = 0;
        for (const float gap : its.gaps) (gap < 0.1f ? small : large) += gap;
        *out++ = its.busy_ms, *out++ = its.window_ms, *out++ = double(its.lists), *out++ = small, *out++ = large;
    }
    for (size_t i = 0; i < waits.size(); ++i) *out++ = double(waits[i]->load(std::memory_order_relaxed) - before[i]) / ticks_a_ms;
}
#ifdef RYGT_REPLAY_TRAIN
/// The speed profile (pgo/renderer.profdata), of a flight alone: 0 all counters at nought, 1 written.
extern "C" int __llvm_profile_write_file();
extern "C" void __llvm_profile_reset_counters();
__declspec(dllexport) int RytyReplayProfile(u32 what) {
    if (what != 0) return __llvm_profile_write_file();
    __llvm_profile_reset_counters();
    return 0;
}
#endif
__declspec(dllexport) u64 RytyReplayUses(const void** uses) {
    return Vulkan::ReplayRecord::Flight::UsesSeen(reinterpret_cast<const Vulkan::ReplayRecord::Flight::UseSeen**>(uses));
}
__declspec(dllexport) void RytyReplayHanded(u32 queue) {
    Vulkan::ReplayRecord::Flight::Handed(queue);
}
__declspec(dllexport) void RytyReplayWent(double pictures) {
    Vulkan::ReplayRecord::Flight::TellWent(pictures);
    std::fflush(stdout);
}
__declspec(dllexport) void RytyReplayAnswers(double* out, int anew) {
    Vulkan::ReplayRecord::Flight::AnswerTimes(out, anew != 0);
}
__declspec(dllexport) double RytyReplaySlowed() {
    return Vulkan::ReplayTest::SlowedMs();
}
__declspec(dllexport) u64 RytyReplayLeft(const u64** words) {
    return Vulkan::ReplayRecord::Flight::Left(words);
}
__declspec(dllexport) void RytyReplayNextPicture() {
    Vulkan::ReplayRecord::Flight::NextPicture();
}
__declspec(dllexport) void RytyReplaySubmission(u32 number) {
    Vulkan::ReplayRecord::Flight::Submission(number);
}
__declspec(dllexport) int RytyReplayLastUse(u64 address, u64 size, u32* labels) {
    return Vulkan::ReplayRecord::Flight::LastUse(address, size, labels) ? 1 : 0;
}
__declspec(dllexport) u32 RytyReplayLabelsCome(u32 queue) {
    return Vulkan::ReplayRecord::Flight::LabelsCome(queue);
}
__declspec(dllexport) void RytyReplayWaitsFor(u32 submission, u32* labels) {
    Vulkan::ReplayRecord::Flight::WaitsFor(submission, labels);
}
__declspec(dllexport) void RytyReplayLabelsAnew() {
    Vulkan::ReplayRecord::Flight::Reset();
}
__declspec(dllexport) u32 RytyReplayMade() {
    return Vulkan::ReplayRecord::Flight::Made();
}
__declspec(dllexport) void RytyReplayExpect(u32 submission, const u64* progress) {
    Vulkan::ReplayRecord::Flight::Expect(submission, progress);
}
__declspec(dllexport) u32 RytyReplayThrough() {
    return Vulkan::ReplayRecord::Flight::Through();
}
/// What is recorded goes to the card now: nothing else would hand it in when the game waits for it.
__declspec(dllexport) void RytyReplayHandIn() {
    auto* const rasterizer = liverpool ? liverpool->GetRasterizer() : nullptr;
    if (rasterizer) liverpool->SendCommand<false>([rasterizer] { if (rasterizer->Native()) rasterizer->Native()->ReplayHandIn(); });
}

/// Until the recorder has made what was decoded so far. Not for the card.
__declspec(dllexport) void RytyReplayRecorded() {
    if (liverpool) liverpool->SendCommand<true>([] {});
}

__declspec(dllexport) int RytyReplayQueueIdle(u32 queue) {
    return liverpool && liverpool->ReplayQueueIdle(queue) ? 1 : 0;
}

/// As Ctrl+F9 in the game. 1: a picture will be recorded.
__declspec(dllexport) int RytyReplayAsk(u32 most) {
    return Vulkan::ReplayRecord::Ask(most) ? 1 : 0;
}

} // extern "C"