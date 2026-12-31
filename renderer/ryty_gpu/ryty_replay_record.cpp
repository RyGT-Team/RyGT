// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: the journal of one picture (ryty_replay_format.h). A picture lies between two sceGnmSubmitDone. At both of them
// the game's submit thread is held with gnmdriver's lock, so nothing new comes, until everything handed in is decoded, recorded,
// done on the card and told to the game. Where that does not come in time the lock is let go and the next picture is tried: a
// decoded wait may be for work another thread has yet to hand in. Nothing here waits without a limit.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>
#include <xxhash.h>

#include "common/game_title.h"
#include "common/guest_clock.h"
#include "common/logging/log.h"
#include "common/perf_monitor.h"
#include "common/ryty_config.h"
#include "common/scm_rev.h"
#include "common/scope_exit.h"
#include "core/guest_hash.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/videoout/driver.h"
#include "core/memory.h"
#include "ryty_gpu/gt7_late_frames.h"
#include "ryty_gpu/gt7_race_rate.h"
#include "ryty_gpu/ryty_replay_format.h"
#include "ryty_gpu/ryty_replay_record.h"
#include "ryty_gpu/ryty_replay_share.h"
#include "ryty_gpu/ryty_vr.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#include "shader_recompiler/info.h"
#include "video_core/amdgpu/guest_dispatch.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"

#include <windows.h>
#include <intrin.h>
#include <tlhelp32.h>

extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Libraries::VideoOut {
VideoOutPort* ReplayPort(); // video_out.cpp
}

namespace Vulkan {
// ryty_game_patch.cpp
bool RytyGtsInRace();
bool RytyRaceRunning();
bool RytyRaceStartSignal();
bool RytyIdleDemo();
bool RytyGt7RaceOnTrack();
bool RytyGt7RacePaused();
bool RytyGt7ReplayReady();
bool RytyGt7MenuActive();
u64 RytyGt7ScreenExtent();
} // namespace Vulkan

namespace Vulkan::ReplayRecord {
namespace {

namespace File = RytyReplay;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr u64 kRoomForOne = 16 << 20, kRoomInSeries = 1024 << 20; ///< taken when the key is pressed: the hooks never allocate
u64 kRoom = kRoomForOne;
constexpr u32 kTries = 25;      ///< pictures; one that does not come to rest holds the game for 0.2 s
constexpr auto kPatience = std::chrono::seconds{20};
constexpr u32 kKept = 5; ///< recordings (some 5 GB each, a series more)

enum class State : u32 { Off, Asked, Running };
std::atomic<State> g_state{State::Off};
std::atomic<bool> g_on{false}; ///< the hooks write

std::mutex g_mutex; ///< of these: flips come from a thread of their own, the decoder's events from the command thread
std::unique_ptr<u8[]> g_data;
u64 g_used{}, g_events{};
const char* g_refused{};
File::SignalState g_signals{};

// Only the submit thread's from the key on.
Clock::time_point g_asked_at{};
u32 g_tries{};

// A series: pictures one after the other, each with what of the memory differs from the one before.
constexpr u32 kAfterPause = 100;
/// A series is played from the end of this picture on. By then the pages GT7 uses in turns are known: of the first pictures what it wrote
/// there for one job and wrote over for the next is not in the recording, and what they leave behind is carried on for good.
constexpr u32 kLearned = 8;
constexpr u32 kWhole = 12; ///< of so many after it the large pictures are kept, too: to see where one differs, not only that it does
constexpr u32 kTogether = 10; ///< pictures at whose end the game did not come to rest are recorded as one with the next
u32 g_most{1};
std::atomic<bool> g_enough{}; ///< asked again
std::filesystem::path g_folder;
u32 g_number{}, g_last{}, g_together{};
/// Pages looked at before each submission, by address, with the hash of what was there at the last look: all of GT7's memory for the
/// data of a frame (43 MB of it are used, in turns: what is new there is just what the next jobs read), and 64 KB around each page that
/// was ever seen to change. Only the submit thread's.
constexpr u64 kFrameMemory = 0x200000000, kFrameMemoryEnd = 0x208000000;
struct Hot {
    u64 page, hash;
};
std::vector<Hot> g_hot;
u64 g_look_ns{}, g_look_pages{};
bool g_paused{};

std::filesystem::path Root() {
    static const std::filesystem::path root = [] {
        const char* const env = std::getenv("SHADGT_OFFLINE_RECORDER");
        if (!env || !*env || (env[0] == '0' && !env[1])) return std::filesystem::path{};
        if (env[0] == '1' && !env[1]) return std::filesystem::path{Common::RytyExeDirW()} / "offline-recordings";
        return std::filesystem::path{env};
    }();
    return root;
}

u8* Take(File::Kind kind, u32 queue, u64 bytes) { // (g_mutex is held)
    if (!g_on.load(std::memory_order_relaxed)) return nullptr;
    const u64 room = File::Padded(bytes);
    if (kRoom - g_used < sizeof(File::Event) + room) {
        if (!g_refused) g_refused = "the journal is full";
        return nullptr;
    }
    const File::Event event{.kind = u32(kind), .bytes = u32(bytes), .number = g_events++, .tsc = __rdtsc(),
                            .thread = GetCurrentThreadId(), .queue = queue};
    u8* const to = g_data.get() + g_used;
    std::memcpy(to, &event, sizeof(event));
    std::memset(to + sizeof(event), 0, room);
    g_used += sizeof(event) + room;
    return to + sizeof(event);
}

template <typename Body>
void Put(File::Kind kind, u32 queue, const Body& body) {
    std::scoped_lock lock{g_mutex};
    if (u8* const to = Take(kind, queue, sizeof(body))) std::memcpy(to, &body, sizeof(body));
}

/// Also where the renderer has closed the page: no fault, which would make the command thread wait for the recorder.
void Read(VAddr address, void* to, u64 size) {
    Core::Memory::Instance()->CopySparseMemory(address, static_cast<u8*>(to), size);
}

void NoteSignals(bool always) {
    u32 bits = 0;
    const auto add = [&](File::Signal signal, bool set) { bits |= set ? u32(signal) : 0; };
    add(File::InRace, RytyGtsInRace());
    add(File::RaceRunning, RytyRaceRunning());
    add(File::StartSignal, RytyRaceStartSignal());
    add(File::OnTrack, RytyGt7RaceOnTrack());
    add(File::Paused, RytyGt7RacePaused());
    add(File::ReplayReady, RytyGt7ReplayReady());
    add(File::IdleDemo, RytyIdleDemo());
    add(File::MenuActive, RytyGt7MenuActive());
    add(File::SceneRuns, RytyVr::SceneRuns());
    add(File::Ahead, Gt7LateFrames::EndsAtDecode());
    const File::SignalState now{.bits = bits, .refreshes = Gt7RaceRate::Refreshes(), .screen = RytyGt7ScreenExtent()};
    std::scoped_lock lock{g_mutex};
    if (!always && now == g_signals) return;
    if (u8* const to = Take(File::Kind::Signals, 0, sizeof(now))) {
        std::memcpy(to, &now, sizeof(now));
        g_signals = now;
    }
}

/// Before a submission is noted: what the game has written for it. `quiet`: only looked at.
void LookAtHot(bool quiet) {
    if (g_hot.empty()) return;
    const auto from = Clock::now();
    constexpr u32 kThreads = 4;
    struct Found {
        u64 page;
        std::unique_ptr<std::array<u8, 4096>> bytes;
        bool cards = false; ///< the card has written it, too
    };
    std::array<std::vector<Found>, kThreads> found;
    const auto look = [quiet](std::span<Hot> pages, std::vector<Found>& to) {
        alignas(64) std::array<u8, 64 << 10> copy;
        for (size_t first = 0; first < pages.size();) {
            size_t behind = first + 1;
            while (behind < pages.size() && behind - first < copy.size() / 4096 && pages[behind].page == pages[behind - 1].page + 4096) ++behind;
            Read(pages[first].page, copy.data(), (behind - first) * 4096);
            for (size_t i = first; i < behind; ++i) {
                const u8* const bytes = copy.data() + (i - first) * 4096;
                const u64 hash = XXH3_64bits(bytes, 4096);
                if (std::exchange(pages[i].hash, hash) == hash || quiet) continue;
                auto& one = to.emplace_back(Found{pages[i].page, std::make_unique_for_overwrite<std::array<u8, 4096>>()});
                std::memcpy(one.bytes->data(), bytes, 4096);
            }
            first = behind;
        }
    };
    {
        const std::span<Hot> all{g_hot};
        const size_t part = (all.size() + kThreads - 1) / kThreads;
        std::vector<std::jthread> threads;
        for (u32 i = 1; i < kThreads; ++i) {
            const size_t first = std::min(all.size(), part * i);
            threads.emplace_back(look, all.subspan(first, std::min(part, all.size() - first)), std::ref(found[i]));
        }
        look(all.first(std::min(part, all.size())), found[0]);
    }
    for (auto& pages : found) {
        for (Found& one : pages) one.cards = NativeRenderer::ReplayCardWrote(one.page);
        for (size_t first = 0; first < pages.size();) {
            size_t behind = first + 1;
            while (behind < pages.size() && pages[behind].page == pages[behind - 1].page + 4096 && pages[behind].cards == pages[first].cards) ++behind;
            const File::MemoryWrite write{.address = pages[first].page, .bytes = (behind - first) * 4096};
            std::scoped_lock lock{g_mutex};
            if (u8* to = Take(File::Kind::Memory, pages[first].cards, sizeof(write) + write.bytes)) {
                std::memcpy(to, &write, sizeof(write));
                to += sizeof(write);
                for (; first < behind; ++first, to += 4096) std::memcpy(to, pages[first].bytes->data(), 4096);
                g_look_pages += write.bytes / 4096;
            }
            first = behind;
        }
    }
    g_look_ns += u64(std::chrono::nanoseconds(Clock::now() - from).count());
}

void WriteFile(const std::filesystem::path& path, const std::string& text);

/// Which pages were looked at in this picture: a change none of its submissions saw came after them.
void WriteLooked(const std::filesystem::path& path) {
    std::string text;
    for (size_t first = 0; first < g_hot.size();) {
        size_t behind = first + 1;
        while (behind < g_hot.size() && g_hot[behind].page == g_hot[behind - 1].page + 4096) ++behind;
        fmt::format_to(std::back_inserter(text), "{:x} {:x}\n", g_hot[first].page, (behind - first) * 4096);
        first = behind;
    }
    WriteFile(path, text);
}

/// Also the pages that differed at the end of this picture, from the next one on.
void LearnHot(const std::filesystem::path& changes) {
    std::set<u64> pages;
    for (const Hot& hot : g_hot) pages.insert(hot.page);
    const auto add = [&](u64 begin, u64 end) {
        for (u64 page = begin; page < end; page += 4096) {
            if (!pages.contains(page) && NativeRenderer::ReplayCardReads(page) && Core::RytyMemory::IsGuestReadable(page, 4096)) pages.insert(page);
        }
    };
    add(kFrameMemory, kFrameMemoryEnd);
    std::ifstream index{changes};
    std::string kind;
    while (index >> kind >> std::hex) {
        u64 address = 0, size = 0, from = 0, of = 0;
        index >> address >> size >> from >> of;
        if (kind == "d" && address >= kFrameMemory) add(address & ~u64{0xffff}, (address + size + 0xffff) & ~u64{0xffff});
    }
    std::vector<Hot> now;
    now.reserve(pages.size());
    for (const u64 page : pages) now.push_back({.page = page, .hash = 0});
    g_hot = std::move(now); // (hashed at the next picture's beginning)
}

template <typename Condition>
bool WaitUntil(milliseconds limit, Condition&& condition) {
    const auto end = Clock::now() + limit;
    while (!condition()) {
        if (Clock::now() > end) return false;
        std::this_thread::sleep_for(std::chrono::microseconds{50});
    }
    return true;
}

/// As RytyReplayDrain, but every wait has its limit: the game goes on.
bool Drain(std::string& why) {
    if (!WaitUntil(milliseconds{200}, [] { return liverpool->ReplayIdle(); })) {
        why = "not decoded and recorded after 200 ms: " + liverpool->ReplayWhatStands();
        return false;
    }
    auto* const rasterizer = liverpool->GetRasterizer();
    if (!rasterizer || !rasterizer->Native()) {
        why = "the native renderer is off";
        return false;
    }
    // Shared: the recorder may come to it after we have given up.
    const auto done = std::make_shared<std::atomic<bool>>(false);
    liverpool->SendCommand([rasterizer, done] {
        rasterizer->Native()->ReplayDrain();
        done->store(true, std::memory_order_release);
    });
    if (!WaitUntil(milliseconds{800}, [&] { return done->load(std::memory_order_acquire); })) {
        why = "the card is not done after 800 ms";
        return false;
    }
    if (!WaitUntil(milliseconds{200}, [&] { return !rasterizer->DeferredFencesPending(); })) {
        why = "labels are not written 200 ms after the card was done";
        return false;
    }
    return true;
}

/// How long the game's pictures took just before a recording: so far the race goes on with each picture of a series. With a fixed time a
/// replay at the game's own speed showed the race in slow motion, and less was new in each picture than in the game.
class Pace {
public:
    /// The game's submit thread, once a picture, while nothing is recorded.
    void Picture() {
        const auto now = Clock::now();
        const double took = std::chrono::duration<double>(now - std::exchange(last, now)).count();
        if (took < 0.1) took_last[next++ % took_last.size()].store(took, std::memory_order_relaxed); // (longer: a load, or a pause of its own)
    }
    /// From now on it is the middle one of the last ones.
    void Settle() {
        std::vector<double> known;
        for (const auto& one : took_last) {
            if (const double took = one.load(std::memory_order_relaxed); took > 0) known.push_back(took);
        }
        if (known.empty()) return;
        std::ranges::nth_element(known, known.begin() + known.size() / 2);
        settled.store(std::clamp(known[known.size() / 2], 1.0 / 240, 1.0 / 30), std::memory_order_relaxed); // what GT7's race takes
    }
    double Seconds() const { return settled.load(std::memory_order_relaxed); }

private:
    std::array<std::atomic<double>, 121> took_last{};
    size_t next{};
    Clock::time_point last{};
    std::atomic<double> settled{1.0 / 90};
} g_pace;

/// The game's clock stands but for a picture's time with each picture of a series. Its refreshes come with that clock, and a queue may
/// wait for a flip, which waits for a refresh: where nothing goes on the clock does, a little at a time.
class SlowClock {
public:
    void Begin() {
        if (worker.joinable()) return;
        pictures = 0;
        worker = std::jthread{[this](std::stop_token stop) { Run(stop); }};
    }
    void Picture() { pictures.fetch_add(1, std::memory_order_release); }
    void End() {
        if (!worker.joinable()) return;
        worker.request_stop(), worker.join();
        worker = {};
    }
    u64 GivenBeyond() const { return beyond.load(std::memory_order_relaxed); } ///< us

private:
    void Run(std::stop_token stop) {
        using namespace std::chrono_literals;
        const auto let_go = [](std::chrono::microseconds time) {
            Common::GuestClock::ReleaseHold();
            const auto until = Clock::now() + time;
            while (Clock::now() < until) std::this_thread::sleep_for(500us);
            Common::GuestClock::TakeHold();
        };
        Common::GuestClock::TakeHold();
        u64 seen = 0, work = 0;
        auto moved = Clock::now();
        while (!stop.stop_requested()) {
            if (const u64 now = pictures.load(std::memory_order_acquire); now != seen) {
                seen = now;
                let_go(std::chrono::microseconds{u64(g_pace.Seconds() * 1e6)});
                moved = Clock::now();
                continue;
            }
            u64 done = 0;
            for (u32 queue = 0; queue < 64; ++queue) done += Progress(queue);
            if (std::exchange(work, done) != done) moved = Clock::now();
            if (Clock::now() - moved > 100ms) {
                let_go(1000us), beyond.fetch_add(1000, std::memory_order_relaxed);
                std::this_thread::sleep_for(3ms);
            } else {
                std::this_thread::sleep_for(1ms);
            }
        }
        Common::GuestClock::ReleaseHold();
    }
    std::jthread worker;
    std::atomic<u64> pictures{}, beyond{};
};
SlowClock g_slow_clock;

void Close(State state) {
    if (state == State::Off) g_slow_clock.End();

    std::scoped_lock lock{g_mutex};
    g_on.store(false, std::memory_order_relaxed);
    if (state == State::Off) g_data.reset(); // the game leaves little to commit
    g_state.store(state, std::memory_order_release);
}

/// This picture was not to be had.
void Again(const std::string& why) {
    ++g_tries;
    const bool enough = g_tries >= kTries || Clock::now() - g_asked_at > kPatience;
    Close(enough ? State::Off : State::Asked);
    if (enough) {
        LOG_ERROR(Render, "DIAG-SGT-522: NO picture was recorded, given up after {} tries. The last reason: {}. The game goes on",
                  g_tries, why);
        std::thread{[] { Beep(300, 400); }}.detach();
    } else {
        LOG_WARNING(Render, "DIAG-SGT-522: not this picture: {}", why);
    }
}

/// Everything is done, nothing is on its way: the state the picture begins with.
bool Begin(const u32* next_offsets, std::string& why) {
    auto& queues = liverpool->asc_queues;
    for (u32 i = 0; i < AmdGpu::Liverpool::NumComputeRings; ++i) {
        if (queues.IsAllocated({i}) && queues[{i}].tmp_dwords != 0) {
            why = fmt::format("compute queue {} has half a packet", i + 1);
            return false;
        }
    }
    {
        std::scoped_lock lock{g_mutex};
        g_used = g_events = 0;
        g_refused = nullptr;
        g_on.store(true, std::memory_order_relaxed); // from here on, so that a queue mapped meanwhile is noticed
    }
    for (u32 i = 0; i < AmdGpu::Liverpool::NumComputeRings; ++i) {
        if (!queues.IsAllocated({i})) continue;
        const auto& queue = queues[{i}];
        File::QueueState state{.ring = queue.map_addr, .read_pointer = reinterpret_cast<u64>(queue.read_addr),
                               .ring_words = queue.ring_size_dw, .pipe = queue.pipe_id, .next = next_offsets[i], .read_value = 0};
        Read(state.read_pointer, &state.read_value, sizeof(u32));
        Put(File::Kind::Queue, i + 1, state);
    }
    if (const auto* const port = Libraries::VideoOut::ReplayPort()) {
        Put(File::Kind::Display, 0,
            File::DisplayState{.labels = reinterpret_cast<u64>(port->buffer_labels.data()), .flip_rate = port->flip_rate.load(),
                               .shown = port->prev_index, .hdr = port->is_hdr, .reserved = 0});
        for (u32 i = 0; i < port->buffer_slots.size(); ++i) {
            const auto& slot = port->buffer_slots[i];
            if (slot.group_index < 0) continue;
            File::DisplaySlot state{.slot = s32(i), .group = slot.group_index, .address = slot.address_left, .attribute = {}};
            const auto& attribute = port->groups[slot.group_index].attrib;
            static_assert(sizeof(attribute) == sizeof(state.attribute));
            std::memcpy(state.attribute, &attribute, sizeof(attribute));
            Put(File::Kind::Slot, 0, state);
        }
    }
    {
        u64 bytes = 0;
        liverpool->ReplayState([&](void*, u64 size) { bytes += size; });
        std::scoped_lock lock{g_mutex};
        if (u8* to = Take(File::Kind::Registers, 0, bytes)) {
            liverpool->ReplayState([&](void* from, u64 size) {
                std::memcpy(to, from, size);
                to += size;
            });
        }
    }
    if (g_most > 1 && g_number == 0) LearnHot({});
    LookAtHot(true);
    g_look_ns = g_look_pages = 0;
    NoteSignals(true);
    if (g_most > 1) g_slow_clock.Begin(), g_slow_clock.Picture();
    g_state.store(State::Running, std::memory_order_release);
    return true;
}

/// While the game still stands: is what was decoded still in memory, and will a replay's waits be answered?
std::string Examine() {
    struct Written {
        File::LabelWrite label;
        const u8* now;
        const u8* before;
    };
    struct Piece {
        File::Commands commands;
        bool rewind;
    };
    std::array<u32, 32> counts{};
    std::vector<Written> labels;
    std::vector<std::pair<u32, File::WaitPacket>> waits;
    std::vector<Piece> pieces;
    std::vector<u64> rewinds;
    const auto as = [](auto& to, const u8* body) { std::memcpy(&to, body, sizeof(to)); };
    File::ForEachEvent(g_data.get(), g_used, [&](const File::Event& event, const u8* body) {
        ++counts[event.kind & 31];
        switch (File::Kind(event.kind)) {
        case File::Kind::Label: {
            Written written{};
            as(written.label, body);
            written.now = body + sizeof(File::LabelWrite);
            written.before = written.now + written.label.bytes;
            labels.push_back(written);
            break;
        }
        case File::Kind::Wait: {
            File::WaitPacket wait;
            as(wait, body);
            waits.emplace_back(event.queue, wait);
            break;
        }
        case File::Kind::CommandBuffer:
        case File::Kind::Rewind: {
            Piece piece{.commands = {}, .rewind = File::Kind(event.kind) == File::Kind::Rewind};
            as(piece.commands, body);
            if (piece.rewind) rewinds.push_back(piece.commands.address);
            if ((piece.commands.flags & (File::NotTheGames | File::Held)) == 0 && piece.commands.words != 0) pieces.push_back(piece);
            break;
        }
        default:
            break;
        }
    });

    std::string text = fmt::format(
        "{} submissions of graphics, {} of compute, {} flips, {} labels, {} command buffers, {} waits, {} rewinds, {} events in {} KB\n",
        counts[u32(File::Kind::Submit)], counts[u32(File::Kind::DingDong)], counts[u32(File::Kind::Flip)], labels.size(),
        counts[u32(File::Kind::CommandBuffer)], waits.size(), rewinds.size(), g_events, g_used / 1024);
    const auto say = [&]<typename... Args>(fmt::format_string<Args...> format, Args&&... args) {
        fmt::format_to(std::back_inserter(text), format, std::forward<Args>(args)...);
    };

    {
        static double raced_before = 0;
        const double raced = Gt7RaceRate::Raced();
        say("the race went on by {:.1f} ms since the picture before; the clock ran {} ms beyond the pictures' own\n", (raced - std::exchange(raced_before, raced)) * 1000,
            g_slow_clock.GivenBeyond() / 1000);
    }
    // The game writes what follows a REWIND after the buffer was entered: that part has a hash of its own.
    u32 changed = 0, compared = 0;
    std::vector<u8> words;
    std::string which;
    for (const auto& [commands, rewind] : pieces) {
        const u64 begin = commands.address, bytes = u64{commands.words} * 4;
        if (std::ranges::any_of(rewinds, [&](u64 at) { return (rewind ? at > begin : at >= begin) && at < begin + bytes; })) continue;
        ++compared;
        words.resize(bytes);
        Read(begin, words.data(), bytes); // (HashGuestMemory would open pages the renderer has closed)
        if (XXH3_64bits(words.data(), bytes) == commands.hash) continue;
        if (++changed <= 20) which += fmt::format("  changed: {:#x}, {} words, flags {}\n", begin, commands.words, commands.flags);
    }
    say("{} of {} command buffers changed since they were decoded\n{}", changed, compared, which);

    u32 open = 0;
    which.clear();
    for (const auto& [queue, wait] : waits) {
        if (wait.memory != 1) continue;
        bool written = false, answered = false;
        for (const auto& [label, now, before] : labels) {
            const u64 size = std::max(label.bytes, label.before_bytes);
            if (label.address >= wait.address + 4 || wait.address >= label.address + size) continue;
            u32 value = 0;
            const u64 at = wait.address - label.address;
            const bool whole = wait.address >= label.address && at + 4 <= size;
            if (!written && whole && at + 4 <= label.before_bytes) { // the replay begins with this one
                std::memcpy(&value, before + at, 4);
                answered = File::Answers(wait, value);
            }
            written = true;
            if (label.bytes == 0) {
                answered = true; // a clock: not known, but it comes
            } else if (whole) {
                std::memcpy(&value, now + at, 4);
                answered |= File::Answers(wait, value);
            }
            if (answered) break;
        }
        if (!answered) { // also where a label lies: the game or a copy may have written the word after it
            u32 value = 0;
            Read(wait.address, &value, 4);
            answered = File::Answers(wait, value);
        }
        if (answered) continue;
        if (++open <= 20) {
            which += fmt::format("  open: queue {} at {:#x}, function {}, reference {:#x}, mask {:#x}, seen {:#x}{}\n", queue, wait.address,
                                 wait.function, wait.reference, wait.mask, wait.seen, written ? ", labels are written there" : "");
        }
    }
    say("{} of {} waits have no answer in the recording{}\n{}", open, waits.size(), open ? " (a replay will stand there)" : "", which);
    say("{} waits for a word outside the game's memory (flips' labels)\n",
        std::ranges::count_if(waits, [](const auto& wait) { return wait.second.memory == 2; }));
    return text;
}

std::string Narrow(std::wstring_view wide) {
    const int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), int(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string text(size_t(std::max(size, 0)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), int(wide.size()), text.data(), size, nullptr, nullptr);
    return text;
}

/// The switches only: the rest of the environment says things about the PC's user that no replay needs.
std::string Environment() {
    std::string text;
    wchar_t* const block = GetEnvironmentStringsW();
    if (!block) return text;
    for (const wchar_t* at = block; *at; at += wcslen(at) + 1) {
        const std::wstring_view line{at};
        for (const std::wstring_view first : {L"SHADGT_", L"SHARED_", L"RYGT_", L"RYTY_", L"VK_"}) {
            if (line.starts_with(first)) {
                text += Narrow(line) + '\n';
                break;
            }
        }
    }
    FreeEnvironmentStringsW(block);
    return text;
}

void WriteFile(const std::filesystem::path& path, std::initializer_list<std::pair<const void*, u64>> parts) {
    std::ofstream file{path, std::ios::binary};
    for (const auto& [data, size] : parts) file.write(static_cast<const char*>(data), std::streamsize(size));
    file.close();
    if (!file) throw std::filesystem::filesystem_error{"cannot be written", path, std::make_error_code(std::errc::io_error)};
}
void WriteFile(const std::filesystem::path& path, const std::string& text) {
    WriteFile(path, {{text.data(), text.size()}});
}

/// The recorder's work, waited for with a limit: the game goes on whatever becomes of it.
template <typename Work>
bool OnRecorder(milliseconds limit, Work&& work) {
    struct Shared {
        std::mutex mutex;
        bool begun{}, over{}, done{};
    };
    const auto shared = std::make_shared<Shared>();
    liverpool->SendCommand([shared, &work] {
        {
            std::scoped_lock lock{shared->mutex};
            if (shared->over) return; // nobody waits any more, and `work` is gone
            shared->begun = true;
        }
        work();
        std::scoped_lock lock{shared->mutex};
        shared->done = true;
    });
    const auto done = [&] { std::scoped_lock lock{shared->mutex}; return shared->done; };
    if (WaitUntil(limit, done)) return true;
    {
        std::scoped_lock lock{shared->mutex};
        if (!shared->begun) {
            shared->over = true;
            return false;
        }
    }
    while (!done()) std::this_thread::sleep_for(milliseconds{1}); // (it has begun, and its waits are the card's own)
    return true;
}

/// The pictures as the game's own run made them, for a replay to be held against, and what only the card has.
std::string SaveCard(const std::filesystem::path& folder) {
    auto* const native = liverpool->GetRasterizer()->Native();
    std::filesystem::create_directories(folder / "game");
    struct Pictures {
        std::ofstream list;
        std::filesystem::path folder;
        std::map<std::string, u32> met;
        u32 count{};
    } pictures{.list = std::ofstream{folder / "game.txt", std::ios::binary}, .folder = folder / "game", .met = {}, .count = 0};
    struct Memory {
        std::ofstream file;
        u64 bytes{};
    } memory{.file = std::ofstream{folder / "card-memory.bin", std::ios::binary}, .bytes = 0};
    std::ofstream whole{folder / "card-pictures.bin", std::ios::binary};
    int read = 1, held = 1, kept = 1;
    u32 left_out = 0;
    const bool ran = OnRecorder(milliseconds{5000}, [&] {
        read = native->ReplayPictures(
            [](void* context, const File::Picture* picture, const u8* bytes) {
                auto& to = *static_cast<Pictures*>(context);
                const std::string name = File::PictureName(*picture), key = name + "-" + std::to_string(to.met[name]++);
                to.list << key << ' ' << fmt::format("{:x}", bytes ? picture->hash : 0) << '\n';
                ++to.count;
                if (bytes && picture->mip == 0 && picture->width >= 256) {
                    std::ofstream{to.folder / (key + ".raw"), std::ios::binary}.write(reinterpret_cast<const char*>(bytes), std::streamsize(picture->bytes));
                }
            },
            &pictures);
        kept = native->ReplayPictures(nullptr, &whole, false, [](void* context, const File::CardPicture* head, const void* info, const u8* bytes) {
            auto& to = *static_cast<std::ofstream*>(context);
            to.write(reinterpret_cast<const char*>(head), sizeof(*head));
            to.write(static_cast<const char*>(info), head->info_bytes);
            to.write(reinterpret_cast<const char*>(bytes), std::streamsize(head->picture.bytes));
        });
        held = native->ReplayCardMemory(
            [](void* context, u64 address, const u8* bytes, u64 size, u64 kind) {
                auto& to = *static_cast<Memory*>(context);
                const File::CardMemory head{.address = address, .bytes = size, .kind = kind};
                to.file.write(reinterpret_cast<const char*>(&head), sizeof(head));
                to.file.write(reinterpret_cast<const char*>(bytes), std::streamsize(size));
                to.bytes += size;
            },
            &memory, left_out);
    });
    memory.file.close();
    pictures.list.close();
    whole.close();
    if (!ran || read != 0 || held != 0 || kept != 0 || !whole || !memory.file || !pictures.list) return "the card's pictures and buffers are NOT saved whole\n";
    return fmt::format("{} pictures of the card noted, {} MB of it kept, {} pictures or buffers left out\n", pictures.count, memory.bytes >> 20, left_out);
}

void WriteJournal(const std::filesystem::path& path) {
    File::Head head{.name = {}, .version = File::kVersion, .head_bytes = sizeof(File::Head), .events = g_events, .bytes = g_used};
    std::memcpy(head.name, File::kName, sizeof(head.name));
    WriteFile(path, {{&head, sizeof(head)}, {g_data.get(), g_used}});
}

/// A later picture of a series.
void SaveNext() {
    if (!save_memory(g_folder, g_number)) throw std::runtime_error{"what changed in the memory could not be saved"};
    const std::string number = fmt::format("-{:03}", g_number);
    struct Pictures {
        std::ofstream list;
        std::filesystem::path folder;
        std::string number;
        std::map<std::string, u32> met;
    } pictures{.list = std::ofstream{g_folder / ("game" + number + ".txt"), std::ios::binary}, .folder = g_folder / "game", .number = number.substr(1) + "-", .met = {}};
    auto* const native = liverpool->GetRasterizer()->Native();
    int read = 1;
    const bool ran = OnRecorder(milliseconds{5000}, [&] {
        read = native->ReplayPictures(
            [](void* context, const File::Picture* picture, const u8* bytes) {
                auto& to = *static_cast<Pictures*>(context);
                const std::string name = File::PictureName(*picture), key = name + "-" + std::to_string(to.met[name]++);
                to.list << key << ' ' << fmt::format("{:x}", bytes ? picture->hash : 0) << '\n';
                if (!bytes) return;
                if (g_number <= kLearned + kWhole && picture->mip == 0 && picture->width >= 256) WriteFile(to.folder / (to.number + key + ".raw"), {{bytes, picture->bytes}});
                if (File::IsLight(*picture)) WriteFile(to.folder / (to.number + key + ".raw"), {{bytes, picture->bytes}});
                if (File::IsDisplay(*picture)) WriteFile(to.folder / (to.number + key + "-small.raw"), File::Shrunk(*picture, bytes));
            },
            &pictures, false);
    });
    if (!ran || read != 0) throw std::runtime_error{"the card's small pictures could not be read"};
    std::ofstream{g_folder / "check.txt", std::ios::app | std::ios::binary}
        << "picture " << g_number << ": " << Examine()
        << fmt::format("{} pages looked at before each submission, {} noted, {:.1f} ms\n", g_hot.size(), g_look_pages, double(g_look_ns) / 1e6);
    if (g_number == kLearned) {
        std::ofstream{g_folder / "check.txt", std::ios::app | std::ios::binary} << SaveCard(g_folder);
        WriteFile(g_folder / "start.txt", fmt::format("{}\n", kLearned));
    }
    WriteLooked(g_folder / ("looked" + number + ".idx"));
    WriteJournal(g_folder / ("picture" + number + ".bin")); // last: a picture without it is not there
    LearnHot(g_folder / ("changes" + number + ".idx"));
}

void Save() {
    std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    std::array<char, 32> name{};
    std::strftime(name.data(), name.size(), "picture-%Y%m%d-%H%M%S", &local);
    const auto folder = Root() / name.data();
    std::filesystem::create_directories(folder);

    if (!save_memory || !save_memory(folder, 0)) { // first: the game's other threads go on writing
        std::error_code gone;
        std::filesystem::remove_all(folder, gone); // (made a moment ago)
        throw std::runtime_error{"its memory could not be saved"};
    }
    const std::string found = Examine() + SaveCard(folder);
    LOG_WARNING(Render, "DIAG-SGT-522: {}", found);
    WriteFile(folder / "check.txt", found);
    WriteJournal(folder / "picture.bin");
    g_folder = folder;
    WriteFile(folder / "environment.txt", Environment());
    WriteFile(folder / "settings.json", Common::RytyReadGameConfig());
    WriteFile(folder / "info.txt", fmt::format("format {}\ncommit {}\nserial {}\nneo {}\nstep {:.3f}\n", File::kVersion, Common::g_scm_rev,
                                               Common::CurrentGameSerial(), Libraries::Kernel::sceKernelIsNeoMode(), g_pace.Seconds() * 1e3));
    LOG_WARNING(Render, "DIAG-SGT-522: the picture is recorded in {}", Narrow(folder.wstring()));
}

void Finish(bool saved) {
    const bool broke_off = !saved && g_most > 1 && g_number > 1;
    if (g_most > 1 && g_number > 1) {
        saved = true; // what there is can be played
        LOG_WARNING(Render, "DIAG-SGT-522: a series of {} pictures is recorded", g_number);
    }
    if (g_most > 1 && save_memory) save_memory(g_folder, File::kNoMore);
    Close(State::Off);
    std::thread{[saved, broke_off] { // two high: done; one low: nothing; three low: it broke off before its end
        const bool high = saved && !broke_off;
        for (int i = 0; i < (broke_off ? 3 : saved ? 2 : 1); ++i) Beep(high ? 1500 : 300, high ? 100 : 400);
    }}.detach();
}

/// sceGnmSubmitDone of the recorded picture. True: whatever became of it, everything handed in is done.
bool End() {
    std::string why;
    const bool drained = Drain(why);
    if (!drained && g_number != 0 && !g_refused && ++g_together < kTogether) return false; // it goes on into the next one
    {
        std::scoped_lock lock{g_mutex};
        g_on.store(false, std::memory_order_relaxed);
        if (g_refused) why = g_refused; // (says more than what may have come of it)
    }
    if (!why.empty() && g_number == 0) {
        Again(why);
        return drained;
    }
    bool saved = false;
    // The race does not jump by the time it stands here. (Not before: the thread of the flips stops with the clock, and the
    // recorder may wait for it.)
    Common::GuestClock::TakeHold();
    SCOPE_EXIT { Common::GuestClock::ReleaseHold(); };
    std::thread{[&] { // not on the game's stack
        try {
            if (!why.empty()) throw std::runtime_error{why};
            g_number == 0 ? Save() : SaveNext();
            saved = true;
        } catch (const std::exception& error) {
            LOG_ERROR(Render, "DIAG-SGT-522: the picture is not saved: {}", error.what());
        }
    }}.join();
    if (saved && g_most > 1) {
        if (g_number == 0) std::thread{[] { Beep(1500, 100); }}.detach();
        const bool paused = RytyGt7RacePaused();
        if (g_paused && !paused) g_last = std::min(g_last, g_number + kAfterPause);
        g_paused = paused;
        g_together = 0;
        if (++g_number <= g_last && !g_enough.load() && Clock::now() - g_asked_at < std::chrono::minutes{6}) {
            g_state.store(State::Asked, std::memory_order_release); // (g_on is off)
            return true;
        }
    }
    Finish(saved);
    return true;
}

std::array<std::atomic<u64>, 64> g_progress{};

// (Flight)
constexpr u64 kUsedEnd = 0xfc00000000, kLine = 2; ///< words: GT7 lays its jobs' buffers end to end, and its two copies of the rain
std::atomic<bool> g_noting{};
/// The last use, one of the graphics queue's and one of a compute queue's: bit 31: by the decoder, 5 bits: its queue, or else the lane the
/// recorder was at; the rest: the label that comes next there.
struct LastUses {
    std::atomic<u32>* pages{}; ///< by 4 KB: uses of more than kFine
    std::atomic<u32>* fine{};  ///< by words: GT7 lays the constants of its jobs side by side. Committed by 1 MB of the game's memory
    std::array<std::atomic<bool>, (kUsedEnd >> 20)> there{};
};
std::array<LastUses, 2> g_uses{};
std::array<LastUses, 2> g_used_in{};     ///< of the same uses the submission they were in
std::atomic<u32> g_submission_now{};
LastUses g_writer{};     ///< by which compute lane it was written last, as g_uses
std::atomic<u32>* g_writer_near{}; ///< the same by 4 KB, for what reads much
std::mutex g_waits_mutex;
std::map<u32, std::set<u32>> g_waits_for; ///< by submission: such places
LastUses g_card_wrote{};                ///< not a use but the picture in which the card wrote there last
std::atomic<u32> g_picture_now{1};
constexpr u64 kFine = 8_KB, kLargest = 1_MB;
struct LaneLabels {
    std::atomic<u32> count{};
    std::vector<std::pair<u32, u32>> labels; ///< queue, number
};
std::mutex g_labels_mutex;
std::array<LaneLabels, 32> g_lanes{};
std::array<std::atomic<u32>, 64> g_labels_decoded{}, g_labels_come{}; ///< come: all up to there
std::array<std::set<u32>, 64> g_labels_ahead{};
thread_local Flight::Ticket t_label;
thread_local bool t_put_off = false;
thread_local Flight::Ticket t_now;
struct Expected {
    u32 submission;
    std::array<u64, 64> progress;
};
std::mutex g_expected_mutex;
std::deque<Expected> g_expected;
std::atomic<bool> g_expects{false};
std::atomic<u32> g_through{}, g_made{};

void CameTo() {
    std::scoped_lock lock{g_expected_mutex};
    while (!g_expected.empty()) {
        const Expected& first = g_expected.front();
        for (u32 of = 0; of < first.progress.size(); ++of) {
            if (g_progress[of].load(std::memory_order_acquire) < first.progress[of]) return;
        }
        liverpool->SendCommand<false>([number = first.submission, rasterizer = liverpool->GetRasterizer()] {
            g_made.store(number, std::memory_order_release);
            rasterizer->WhenGpuDone([number] { g_through.store(number, std::memory_order_release); });
        });
        g_expected.pop_front();
    }
    g_expects.store(false, std::memory_order_release);
}

std::array<VAddr, 64> g_waits_at{}; ///< by queue, the decoder's alone: it has looked at this label until its next event

thread_local u32 t_decodes = ~0u; ///< the decoder's thread alone: the queue it is at

/// The decoder reads a program's tables of descriptors itself. These are uses as any: the game writes over them once the label of the
/// drawing has come, and only the decoder can say that they were read.
void NoteTables(const u64* sources, size_t count) {
    if (t_decodes == ~0u) return;
    for (size_t first = 0; first < count;) {
        size_t behind = first + 1;
        if (sources[first] > 0x10000) {
            while (behind < count && sources[behind] == sources[behind - 1] + 4) ++behind;
            Flight::UsedBy(t_decodes, sources[first], (behind - first) * 4);
            Flight::Print(sources[first], (behind - first) * 4, 2, 0xdec0de);
        }
        first = behind;
    }
}

void Count(u32 queue) {
    t_decodes = queue;
    g_progress[queue & 63].fetch_add(1, std::memory_order_release);
    if (const VAddr label = std::exchange(g_waits_at[queue & 63], 0)) [[unlikely]] Flight::UsedBy(queue, label, 8);
    if (g_expects.load(std::memory_order_acquire)) [[unlikely]] CameTo();
}

} // namespace

std::array<CardTime, 2> g_card_time;
std::mutex g_card_time_mutex;

namespace Flight {
void Note(bool on) noexcept {
    static const bool tables = [] { const char* const env = std::getenv("RYTY_REPLAY_TABLES"); return !env || *env != '0'; }();
    if (tables) Shader::g_replay_tables = &NoteTables;
    if (on && !g_writer_near) g_writer_near = static_cast<std::atomic<u32>*>(VirtualAlloc(nullptr, (kUsedEnd >> 12) * 4, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    for (auto* const one : {&g_uses[0], &g_uses[1], &g_used_in[0], &g_used_in[1], &g_card_wrote, &g_writer}) {
        auto& uses = *one;
        if (!on || uses.pages) continue;
        uses.fine = static_cast<std::atomic<u32>*>(VirtualAlloc(nullptr, (kUsedEnd >> kLine) * 4, MEM_RESERVE, PAGE_NOACCESS));
        uses.pages = static_cast<std::atomic<u32>*>(VirtualAlloc(nullptr, (kUsedEnd >> 12) * 4, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    g_noting.store(on && g_uses[1].pages && g_uses[1].fine && g_uses[0].fine && g_uses[0].pages && g_card_wrote.fine && g_card_wrote.pages && g_writer.fine && g_writer.pages && g_writer_near, std::memory_order_seq_cst);
}

/// A larger range than kLargest is what a shader could reach, not what it reads: the game writes elsewhere in it all the time. What
/// it does read there is safe by the distance the pictures keep.
static void NoteUse(LastUses& uses, VAddr address, u64 size, u32 now, u64 largest = kLargest) noexcept {
    if (size == 0 || size > largest || address >= kUsedEnd || size > kUsedEnd - address) return;
    if (size > kFine) { // its whole pages; the ends to the word: GT7's two copies of its rain meet in a page, and one was waited for because of the other
        const VAddr end = address + size, first = Common::AlignUp(address, 4096), last = Common::AlignDown(end, 4096);
        for (u64 page = first >> 12; page < last >> 12; ++page) uses.pages[page].store(now, std::memory_order_relaxed);
        NoteUse(uses, address, first - address, now);
        NoteUse(uses, last, end - last, now);
        return;
    }
    for (u64 part = address >> 20; part <= (address + size - 1) >> 20; ++part) {
        if (uses.there[part].load(std::memory_order_acquire)) continue;
        if (!VirtualAlloc(uses.fine + (part << (20 - kLine)), 4_MB >> kLine, MEM_COMMIT, PAGE_READWRITE)) return; // (twice at once does no harm)
        uses.there[part].store(true, std::memory_order_release);
    }
    for (u64 at = address >> kLine; at <= (address + size - 1) >> kLine; ++at) uses.fine[at].store(now, std::memory_order_relaxed);
}

/// Whose results lie there: other compute lanes' are to be waited for before this job is handed in. The game waits for them on the
/// processor, or a wait in the job's commands does; the first of the two leaves no trace in a recording.
static void NoteNeeds(VAddr address, u64 size, u32 lane) noexcept {
    if (size == 0 || address >= kUsedEnd || size > kUsedEnd - address || size > 64_MB) return;
    u32 before = 0;
    const auto look = [&](u32 writer) {
        if (writer == 0 || writer == before || (writer >> 26) == lane) return;
        before = writer;
        std::scoped_lock lock{g_waits_mutex};
        g_waits_for[g_submission_now.load(std::memory_order_relaxed)].insert(writer);
    };
    if (size > kFine) {
        for (u64 page = address >> 12; page <= (address + size - 1) >> 12; ++page) look(g_writer_near[page].load(std::memory_order_relaxed));
        return;
    }
    for (u64 page = address >> 12; page <= (address + size - 1) >> 12; ++page) look(g_writer.pages[page].load(std::memory_order_relaxed));
    for (u64 at = address >> kLine; at <= (address + size - 1) >> kLine; ++at) {
        if (g_writer.there[at >> (20 - kLine)].load(std::memory_order_acquire)) look(g_writer.fine[at].load(std::memory_order_relaxed));
    }
}

/// What a picture reads in the memory for a frame's data and the card wrote there last, but for an earlier picture: two pictures never share
/// that memory, so the game has written these words since. A recording has only what changed. Where the card had left what the game then
/// wrote (1.0 mostly) nothing did, and what the card leaves is not the same each time: another camera in one picture of six.
std::mutex g_left_mutex;
std::vector<std::array<u64, 3>> g_left; ///< submission, address, what is there
static void NoteLeft(VAddr address, u64 size) noexcept {
    constexpr VAddr kFrom = 0x200000000, kTo = 0x208000000;
    if (address < kFrom || address >= kTo || size == 0 || size > kLargest) return;
    static u32* const told = static_cast<u32*>(VirtualAlloc(nullptr, (kTo - kFrom) >> 2 << 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)); // by words: in which picture
    const u32 now = g_picture_now.load(std::memory_order_relaxed);
    if (!told || !g_card_wrote.pages || now < 3) return;
    std::scoped_lock lock{g_left_mutex};
    const VAddr end = std::min<VAddr>(address + size, kTo) & ~u64{3};
    for (VAddr at = (address + 3) & ~u64{3}; at < end; at += 4) {
        const u32 page = g_card_wrote.pages[at >> 12].load(std::memory_order_relaxed);
        const bool fine = g_card_wrote.there[at >> 20].load(std::memory_order_acquire);
        if (page == 0 && !fine) {
            at = (at | 4095) - 3; // (nothing in all of the page)
            continue;
        }
        const u32 wrote = std::max(page, fine ? g_card_wrote.fine[at >> kLine].load(std::memory_order_relaxed) : 0u);
        // (The jobs handed in behind a picture's drawing are the next one's already.)
        if (wrote == 0 || wrote + 1 >= now || std::exchange(told[(at - kFrom) >> 2], now) == now) continue;
        g_left.push_back({g_submission_now.load(std::memory_order_relaxed), at, *reinterpret_cast<const volatile u32*>(at)});
    }
}
u64 Left(const u64** words) noexcept {
    std::scoped_lock lock{g_left_mutex};
    *words = g_left.empty() ? nullptr : g_left.front().data();
    return g_left.size();
}

namespace {
std::mutex g_seen_mutex;
std::vector<UseSeen> g_seen;
void See(u32 lane, VAddr address, u64 size, u64 largest) noexcept {
    static const bool on = std::getenv("RYTY_REPLAY_PLAYERS") != nullptr;
    if (!on || size == 0 || size > largest || address >= kUsedEnd) return;
    const u32 now = g_submission_now.load(std::memory_order_relaxed);
    thread_local u32 at = ~0u;
    thread_local std::set<std::array<u64, 3>> told;
    if (std::exchange(at, now) != now) told.clear();
    if (!told.insert({lane, address, size}).second) return;
    std::scoped_lock lock{g_seen_mutex};
    g_seen.push_back({now, lane, address, size});
}
} // namespace
u64 UsesSeen(const UseSeen** uses) noexcept {
    std::scoped_lock lock{g_seen_mutex};
    *uses = g_seen.data();
    return g_seen.size();
}
void Used(VAddr address, u64 size) noexcept {
    if (!g_noting.load(std::memory_order_relaxed)) return;
    See(std::min<u32>(AmdGpu::t_guest_queue, 31), address, size, kLargest);
    NoteLeft(address, size);
    const u32 lane = std::min<u32>(AmdGpu::t_guest_queue, 31);
    if (lane != 0) NoteNeeds(address, size, lane);
    NoteUse(g_uses[lane != 0], address, size, lane << 26 | (g_lanes[lane].count.load(std::memory_order_acquire) + 1));
    NoteUse(g_used_in[lane != 0], address, size, g_submission_now.load(std::memory_order_relaxed));
}
namespace {
/// RYTY_REPLAY_SPY=<address>,..: each change of these words with its time, how far the decoder and the recorder were, and who has them
/// bound for writing. A thread looks at them all the time.
const std::vector<u64>& SpiedOn() {
    static const std::vector<u64> words = [] {
        std::vector<u64> list;
        const char* const env = std::getenv("RYTY_REPLAY_SPY");
        for (const char* at = env ? env : ""; *at;) {
            char* end = nullptr;
            list.push_back(std::strtoull(at, &end, 16));
            if (end == at) break;
            at = *end == ',' ? end + 1 : "";
        }
        return list;
    }();
    return words;
}
double SpyTime() {
    static const auto begun = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begun).count();
}
void Spy() {
    std::vector<u32> held(SpiedOn().size(), 0xdeadbeef);
    for (;;) {
        for (size_t of = 0; of < held.size(); ++of) {
            const VAddr at = SpiedOn()[of];
            if (!Core::RytyMemory::IsGuestReadable(at, 4)) continue;
            const u32 now = *reinterpret_cast<const volatile u32*>(at);
            if (now == held[of]) continue;
            std::fprintf(stderr, "[spy] %.3f %llx: %08x becomes %08x (%g), submission %u, drawings' labels come %u, decoded %u, jobs' lane 4 at %u\n", SpyTime(), (unsigned long long)at, held[of], now, std::bit_cast<float>(now),
                         g_submission_now.load(), g_labels_come[0].load(), g_labels_decoded[0].load(), g_lanes[4].count.load());
            held[of] = now;
        }
        _mm_pause();
    }
}
void SpyOn(VAddr address, u64 size) {
    for (const u64 word : SpiedOn()) {
        if (word < address || word >= address + size) continue;
        const u32 lane = std::min<u32>(AmdGpu::t_guest_queue, 31);
        std::fprintf(stderr, "[spy] %.3f %llx: bound for writing as %llx+%llx, lane %u, label %u, submission %u\n", SpyTime(), (unsigned long long)word, (unsigned long long)address, (unsigned long long)size, lane, g_lanes[lane].count.load(), g_submission_now.load());
    }
}
} // namespace

void CardWrites(VAddr address, u64 size) noexcept {
    if (!SpiedOn().empty()) SpyOn(address, size);
    if (!g_noting.load(std::memory_order_relaxed)) return;
    // What a job has bound for writing counts however large it is: what is laid there after it would be under its results otherwise.
    constexpr u64 kLargestOutput = 64_MB;
    NoteUse(g_card_wrote, address, size, g_picture_now.load(std::memory_order_relaxed), kLargestOutput);
    const u32 lane = std::min<u32>(AmdGpu::t_guest_queue, 31);
    if (lane != 0 && size != 0 && size <= kLargestOutput && address < kUsedEnd && size <= kUsedEnd - address) {
        const u32 now = lane << 26 | (g_lanes[lane].count.load(std::memory_order_acquire) + 1);
        NoteUse(g_writer, address, size, now, kLargestOutput);
        for (u64 page = address >> 12; page <= (address + size - 1) >> 12; ++page) g_writer_near[page].store(now, std::memory_order_relaxed);
    }
    if (size <= kLargest) return; // (Used has it)
    See(lane, address, size, kLargestOutput);
    NoteUse(g_uses[lane != 0], address, size, lane << 26 | (g_lanes[lane].count.load(std::memory_order_acquire) + 1), kLargestOutput);
    NoteUse(g_used_in[lane != 0], address, size, g_submission_now.load(std::memory_order_relaxed), kLargestOutput);
}
void NextPicture() noexcept {
    g_picture_now.fetch_add(1);
}
/// In this picture or the one before: jobs handed in behind a picture's drawing are the next one's already.
bool CardWroteLately(VAddr address) noexcept {
    if (!g_card_wrote.pages || address >= kUsedEnd) return false;
    const u32 now = g_picture_now.load(std::memory_order_relaxed);
    const u32 page = g_card_wrote.pages[address >> 12].load(std::memory_order_relaxed);
    const u32 fine = g_card_wrote.there[address >> 20].load(std::memory_order_acquire) ? g_card_wrote.fine[address >> kLine].load(std::memory_order_relaxed) : 0;
    const u32 wrote = std::max(page, fine);
    return wrote != 0 && wrote + 1 >= now;
}
bool CardWroteNow(VAddr address) noexcept {
    if (!g_card_wrote.pages || address >= kUsedEnd) return false;
    const u32 now = g_picture_now.load(std::memory_order_relaxed);
    return g_card_wrote.pages[address >> 12].load(std::memory_order_relaxed) == now ||
           (g_card_wrote.there[address >> 20].load(std::memory_order_acquire) && g_card_wrote.fine[address >> kLine].load(std::memory_order_relaxed) == now);
}
void UsedBy(u32 queue, VAddr address, u64 size) noexcept {
    if (!g_noting.load(std::memory_order_relaxed)) return;
    See(queue, address, size, kLargest);
    NoteLeft(address, size);
    NoteUse(g_uses[queue != 0], address, size, 1u << 31 | (queue & 31) << 26 | (g_labels_decoded[queue & 63].load(std::memory_order_relaxed) + 1));
    NoteUse(g_used_in[queue != 0], address, size, g_submission_now.load(std::memory_order_relaxed));
}

bool LastUse(VAddr address, u64 size, u32* labels) noexcept {
    std::fill_n(labels, 66, 0);
    if (!g_uses[0].pages || size == 0 || address >= kUsedEnd || size > kUsedEnd - address) return true;
    bool followed = true;
    u32 before = 0;
    const auto note = [&](u32 use) {
        if (use == 0 || use == before) return;
        before = use;
        const u32 id = use >> 26 & 31, number = use & 0x3ffffff;
        if (use >> 31) {
            followed &= number <= g_labels_decoded[id].load(std::memory_order_acquire);
            labels[id] = std::max(labels[id], number);
            return;
        }
        std::scoped_lock lock{g_labels_mutex};
        if (number > g_lanes[id].labels.size()) {
            followed = false;
            labels[id == 0 ? 0 : 63] = ~0u;
            return;
        }
        const auto [queue, of_queue] = g_lanes[id].labels[number - 1];
        labels[queue] = std::max(labels[queue], of_queue);
    };
    for (const auto& uses : g_uses) {
        for (u64 page = address >> 12; page <= (address + size - 1) >> 12; ++page) note(uses.pages[page].load(std::memory_order_relaxed));
        for (u64 at = address >> kLine; at <= (address + size - 1) >> kLine; ++at) {
            if (uses.there[at >> (20 - kLine)].load(std::memory_order_acquire)) note(uses.fine[at].load(std::memory_order_relaxed));
        }
    }
    for (size_t of = 0; of < g_used_in.size(); ++of) {
        const auto& uses = g_used_in[of];
        u32& newest = labels[64 + of];
        for (u64 page = address >> 12; page <= (address + size - 1) >> 12; ++page) newest = std::max(newest, uses.pages[page].load(std::memory_order_relaxed));
        for (u64 at = address >> kLine; at <= (address + size - 1) >> kLine; ++at) {
            if (uses.there[at >> (20 - kLine)].load(std::memory_order_acquire)) newest = std::max(newest, uses.fine[at].load(std::memory_order_relaxed));
        }
    }
    return followed;
}
void Submission(u32 number) noexcept {
    g_submission_now.store(number);
}

namespace {
void AnswerAt(const Ticket& ticket, u32 stage);
}
Ticket NewLabel(u32 queue, u32 lane) noexcept {
    const Ticket ticket{.queue = queue & 63, .number = g_labels_decoded[queue & 63].fetch_add(1, std::memory_order_acq_rel) + 1, .lane = std::min(lane, 31u)};
    AnswerAt(ticket, 0);
    return ticket;
}
namespace {
std::mutex g_bound_mutex;
std::atomic<u32> g_runs{};
/// RYTY_REPLAY_KEPT=1: whether what a drawing has bound is still what it was when the card is through with it. It reads the game's memory
/// itself, and long after a draw was recorded.
bool KeptOn() {
    static const bool on = std::getenv("RYTY_REPLAY_KEPT") != nullptr;
    return on;
}
struct Read {
    VAddr address;
    u64 size, program, hash;
    std::array<u32, 16> first;
};
std::vector<Read> g_read;                                      ///< (g_bound_mutex) by the drawing, since its last label
std::set<std::pair<VAddr, u64>> g_read_known;
std::map<std::pair<u32, u32>, std::vector<Read>> g_read_by_label;
void LookAtKept(const Ticket& ticket) {
    std::vector<Read> its;
    {
        std::scoped_lock lock{g_bound_mutex};
        const auto at = g_read_by_label.find({ticket.queue, ticket.number});
        if (at == g_read_by_label.end()) return;
        its = std::move(at->second), g_read_by_label.erase(at);
    }
    for (const Read& one : its) {
        if (Core::RytyMemory::HashGuestMemory(one.address, one.size) == one.hash) continue;
        u32 word = 0;
        const auto* const now = reinterpret_cast<const u32*>(one.address);
        while (word < std::min<u64>(one.size / 4, one.first.size()) && now[word] == one.first[word]) ++word;
        const bool seen = word < std::min<u64>(one.size / 4, one.first.size());
        std::fprintf(stderr, "[kept] run %u queue %u label %u: program %llx at %llx+%llx is other when the card is through; word %d %x became %x\n", g_runs.load(), ticket.queue, ticket.number, (unsigned long long)one.program,
                     (unsigned long long)one.address, (unsigned long long)one.size, seen ? int(word) : -1, seen ? one.first[word] : 0, seen ? now[word] : 0);
    }
}
struct Bound {
    VAddr address;
    u64 size, program;
    bool write;
    auto operator<=>(const Bound&) const = default;
};
std::array<std::vector<Bound>, 32> g_bound{};                       ///< by lane: since its last label
std::map<std::pair<u32, u32>, std::vector<Bound>> g_bound_by_label; ///< by queue and number
std::FILE* DoneFile() {
    static std::FILE* const file = [] {
        const char* const env = std::getenv("RYTY_REPLAY_DONE");
        std::FILE* const opened = env ? std::fopen(env, "wb") : nullptr;
        if (opened) std::setvbuf(opened, nullptr, _IOFBF, 1 << 24);
        return opened;
    }();
    return file;
}
void LabelMade(const Ticket& ticket) {
    if (KeptOn() && ticket.lane == 0) {
        std::scoped_lock lock{g_bound_mutex};
        if (!g_read.empty()) g_read_by_label[{ticket.queue, ticket.number}] = std::exchange(g_read, {});
        g_read_known.clear();
    }
    if (!DoneFile()) return;
    std::scoped_lock lock{g_bound_mutex};
    if (auto& its = g_bound[ticket.lane]; !its.empty()) g_bound_by_label[{ticket.queue, ticket.number}] = std::exchange(its, {});
}
std::atomic<u32> g_done_run{};
void LookAtDone(const Ticket& ticket) {
    if (!DoneFile()) return;
    std::vector<Bound> its;
    {
        std::scoped_lock lock{g_bound_mutex};
        const auto at = g_bound_by_label.find({ticket.queue, ticket.number});
        if (at == g_bound_by_label.end()) return;
        its = std::move(at->second), g_bound_by_label.erase(at);
    }
    static std::atomic<u32> order{};
    for (u32 of = 0; const Bound& one : its) {
        TellWords("done", one.address, one.size, one.write, one.program);
        struct {
            u32 run, queue, number, of, write, order;
            u64 program, address, size, hash;
            std::array<u32, 32> first;
            u32 lane, reserved, more[4];
        } print{g_done_run.load(), ticket.queue, ticket.number, of++, one.write, order.fetch_add(1), one.program, one.address, one.size, Core::RytyMemory::HashGuestMemory(one.address, one.size), {}, ticket.lane, 0, {}};
        std::memcpy(print.first.data(), reinterpret_cast<const void*>(one.address), std::min<u64>(one.size, sizeof(print.first)));
        static_assert(sizeof(print) == 208);
        static std::mutex mutex;
        std::scoped_lock lock{mutex};
        std::fwrite(&print, sizeof(print), 1, DoneFile());
    }
}
} // namespace
void TellWords(const char* when, VAddr address, u64 size, bool write, u64 program) noexcept {
    static const std::vector<u64> wanted = [] {
        std::vector<u64> list;
        const char* const env = std::getenv("RYTY_REPLAY_WORDS");
        for (const char* at = env ? env : ""; *at;) {
            char* end = nullptr;
            list.push_back(std::strtoull(at, &end, 16));
            if (end == at) break;
            at = *end == ',' ? end + 1 : "";
        }
        return list;
    }();
    if (wanted.empty() || size > 4096 || !std::ranges::contains(wanted, address) || !Core::RytyMemory::IsGuestReadable(address, size)) return;
    const auto here = Here();
    std::string words;
    for (u64 of = 0; of + 4 <= size; of += 4) fmt::format_to(std::back_inserter(words), " {:x}", *reinterpret_cast<const u32*>(address + of));
    std::fprintf(stderr, "[words] run %u %s lane %u labels %u %s %llx at %llx:%s\n", here.run, when, here.lane, here.labels, write ? "W" : "r", (unsigned long long)program, (unsigned long long)address, words.c_str());
}

void (*g_print)(VAddr, u64, u32, u64) = nullptr;
void Print(VAddr address, u64 size, u32 what, u64 program) noexcept {
    if (g_print) g_print(address, size, what, program);
}

/// RYTY_REPLAY_DUMP=<label>: the game's memory for its pictures (128 MB) as it is when the drawing first binds something at that label or
/// behind it, in each run: dump-<run>.bin.
static void DumpAt(u32 label) {
    static const u32 wanted = [] { const char* const env = std::getenv("RYTY_REPLAY_DUMP"); return env ? u32(std::atoi(env)) : 0u; }();
    static std::atomic<u32> done{~0u};
    const u32 run = g_runs.load(std::memory_order_relaxed);
    if (wanted == 0 || label < wanted || run == 0 || done.exchange(run) == run) return;
    constexpr u64 kFrom = 0x200000000, kBytes = 0x8000000;
    static std::vector<u8> kept(kBytes);
    for (u64 at = 0; at < kBytes; at += 2_MB) {
        if (Core::RytyMemory::IsGuestReadable(kFrom + at, 2_MB)) std::memcpy(kept.data() + at, reinterpret_cast<const void*>(kFrom + at), 2_MB);
    }
    std::thread{[run] {
        if (std::FILE* const file = std::fopen(fmt::format("dump-{}.bin", run).c_str(), "wb")) std::fwrite(kept.data(), 1, kept.size(), file), std::fclose(file);
    }}.detach();
}

void NoteBound(VAddr address, u64 size, bool write, u64 program) noexcept {
    if (AmdGpu::t_guest_queue == 0) DumpAt(g_lanes[0].count.load(std::memory_order_acquire));
    if (KeptOn() && !write && size != 0 && size <= 64_KB && std::min<u32>(AmdGpu::t_guest_queue, 31) == 0 && Core::RytyMemory::IsGuestReadable(address, size)) {
        std::scoped_lock lock{g_bound_mutex};
        if (g_read_known.emplace(address, size).second) {
            auto& one = g_read.emplace_back(Read{address, size, program, Core::RytyMemory::HashGuestMemory(address, size), {}});
            std::memcpy(one.first.data(), reinterpret_cast<const void*>(address), std::min<u64>(size, sizeof(one.first)));
        }
    }
    if (!DoneFile() || size == 0 || size > 1_MB || !Core::RytyMemory::IsGuestReadable(address, size)) return;
    const u32 lane = std::min<u32>(AmdGpu::t_guest_queue, 31);
    if (lane == 0) return; // (the drawing's are many)
    const Bound one{address, size, program, write};
    std::scoped_lock lock{g_bound_mutex};
    if (auto& its = g_bound[lane]; std::ranges::find(its, one) == its.end()) its.push_back(one);
}

namespace {
/// How long the answer to a job of a compute queue takes, by queue: from the hand-in to the decoder, from there to the recorder, from there
/// until its label has come.
struct Answers {
    std::atomic<s64> handed{};              ///< ns: the last hand-in that is not decoded yet
    std::array<std::pair<u32, std::array<s64, 3>>, 1024> labels{}; ///< by number
    u64 count = 0;
    std::array<double, 3> ms{};
};
std::array<Answers, 64> g_answers;
std::mutex g_answers_mutex;
s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void AnswerAt(const Ticket& ticket, u32 stage) {
    if (ticket.queue == 0) return;
    auto& its = g_answers[ticket.queue];
    const s64 now = NowNs();
    std::scoped_lock lock{g_answers_mutex};
    auto& [number, at] = its.labels[ticket.number % its.labels.size()];
    if (stage == 0) {
        number = ticket.number, at = {its.handed.load(std::memory_order_relaxed), now, 0};
    } else if (number == ticket.number) {
        if (stage == 1) {
            at[2] = now;
        } else if (at[0] != 0 && at[2] != 0) {
            ++its.count;
            its.ms[0] += double(at[1] - at[0]) / 1e6, its.ms[1] += double(at[2] - at[1]) / 1e6, its.ms[2] += double(now - at[2]) / 1e6;
        }
    }
}
} // namespace
static std::map<std::tuple<u32, std::string, u64>, u32> g_went; ///< (g_answers_mutex)
void WentWhere(u32 queue, u64 program, const char* how) noexcept {
    std::scoped_lock lock{g_answers_mutex};
    ++g_went[{queue, how, program}];
}
namespace {
struct JobSum {
    u32 count, repeated, parts;
    double ms, bind_ms, repeat_ms;
    std::array<std::array<double, 3>, 6> in{}; ///< by JobPart: ms, times, count
};
thread_local JobTime* t_job{};
thread_local std::array<std::array<double, 3>, 6> t_parts{};
std::map<std::pair<u64, u32>, JobSum> g_job_times; ///< (g_answers_mutex) by program and queue
} // namespace
void FirstPlace(u64 address, u64 size) noexcept {
    static const bool tell = std::getenv("RYTY_REPLAY_EVENTS") != nullptr;
    if (tell) std::fprintf(stderr, "[first] queue %u %llx +%llx\n", AmdGpu::t_guest_queue, (unsigned long long)address, (unsigned long long)size);
}
namespace {
struct DrawSum {
    u32 count;
    double ms;
};
std::map<std::pair<std::array<u64, 3>, u32>, DrawSum> g_draw_times; ///< (g_answers_mutex)
} // namespace
namespace {
using DrawnKey = std::array<u64, 5>;
struct DrawnHash {
    size_t operator()(const DrawnKey& key) const noexcept { return XXH3_64bits(key.data(), sizeof(key)); }
};
u64 g_left_out = 0, g_looked_at = 0;
} // namespace
bool ShowsNothing(u64 colour, u64 depth, u64 indices, u32 count, u32 instances, u32 offset, u64 picture) noexcept {
    static const char* const file = std::getenv("RYTY_REPLAY_SKIP");
    if (!file || !NativeRenderer::replay_quiet.load(std::memory_order_relaxed)) return false;
    static const auto pictures = [] { // by picture: each draw, and whether all like it were empty
        std::map<u64, std::unordered_map<DrawnKey, bool, DrawnHash>> all;
        if (std::FILE* const in = std::fopen(file, "r")) {
            unsigned long long frame, c, z, p, i, pixels, there;
            unsigned w, h, n, inst, off, flags;
            while (std::fscanf(in, "%llu,%llx,%llx,%llx,%llx,%u,%u,%u,%u,%u,%u,%llu,%llu\n", &frame, &c, &z, &p, &i, &w, &h, &n, &inst, &off, &flags, &pixels, &there) == 13) {
                auto& empty = all[frame].try_emplace(DrawnKey{c, z, i, u64{n} << 32 | inst, off}, true).first->second;
                empty = empty && there && pixels == 0;
            }
            std::fclose(in);
        }
        return all;
    }();
    const DrawnKey key{colour, depth, indices, u64{count} << 32 | instances, offset};
    // Which of the file's pictures this one is: the one that has the most of its draws, tried on the first few.
    static s64 by = 0;
    static bool known = false;
    static u64 first = picture;
    static std::map<s64, u32> alike;
    if (!known) {
        for (const auto& [number, draws] : pictures) if (number < pictures.begin()->first + 12 && draws.contains(key)) ++alike[s64(number) - s64(picture)];
        if (picture < first + 6) return false;
        by = std::ranges::max_element(alike, {}, [](const auto& one) { return one.second; })->first, known = true;
        std::vector<std::pair<u32, s64>> best;
        for (const auto& [offset_, times] : alike) best.push_back({times, offset_});
        std::ranges::sort(best, std::greater{});
        for (size_t k = 0; k < std::min<size_t>(3, best.size()); ++k) std::printf("skipping: picture %+lld fits %u draws\n", (long long)best[k].second, best[k].first);
    }
    const auto at = pictures.find(u64(s64(picture) + by));
    ++g_looked_at;
    if (at == pictures.end()) return false;
    const auto it = at->second.find(key);
    const bool nothing = it != at->second.end() && it->second;
    g_left_out += nothing;
    return nothing;
}
namespace {
std::map<std::pair<u32, u32>, u32> g_passes_begun; ///< (g_answers_mutex)
} // namespace
void CountPass(u32 width, u32 height) noexcept {
    std::scoped_lock lock{g_answers_mutex};
    ++g_passes_begun[{width, height}];
}
DrawTime::DrawTime(u64 colour, u64 depth, u32 size, u32 samples) noexcept : where{colour, depth, u64{samples} << 32 | size}, from{NowNs()} {}
DrawTime::~DrawTime() {
    const double ms = double(NowNs() - from) / 1e6;
    std::scoped_lock lock{g_answers_mutex};
    auto& sum = g_draw_times[{where, u32(t_draw_way) | u32(t_recorder_slot != 0) << 4}];
    ++sum.count, sum.ms += ms;
}
JobTime::JobTime() noexcept : from{NowNs()} { t_job = this, t_parts = {}; }
JobPart::JobPart(u32 part_, u64 count) noexcept : part{part_} {
    if (t_job) from = NowNs(), ++t_parts[part][1], t_parts[part][2] += double(count);
}
JobPart::~JobPart() {
    if (t_job && from != 0) t_parts[part][0] += double(NowNs() - from) / 1e6;
}
void JobTime::Bound() noexcept { bound = NowNs(); }
JobTime::~JobTime() {
    t_job = nullptr;
    if (program == 0) return;
    const s64 to = NowNs();
    std::scoped_lock lock{g_answers_mutex};
    JobSum& sum = g_job_times[{program, AmdGpu::t_guest_queue}];
    ++sum.count, sum.parts = std::max(sum.parts, parts);
    if (repeated) {
        ++sum.repeated, sum.repeat_ms += double(to - from) / 1e6;
    } else {
        sum.ms += double(to - from) / 1e6;
        if (bound != 0) sum.bind_ms += double(bound - from) / 1e6;
        for (u32 i = 0; i < 6; ++i) for (u32 k = 0; k < 3; ++k) sum.in[i][k] += t_parts[i][k];
    }
}
namespace {
struct LaneTimes {
    std::array<std::atomic<s64>, 4> at{};
    std::atomic<bool> waits{};
};
std::array<LaneTimes, 1024> g_lane_lists;
std::array<std::array<double, 4>, 2> g_lane_ms{}; ///< (g_answers_mutex) without and with a wait for graphics work: count, and the three steps
} // namespace
void LaneList(u64 value, u32 stage, bool waits) noexcept {
    auto& its = g_lane_lists[value % g_lane_lists.size()];
    its.at[stage].store(NowNs(), std::memory_order_relaxed);
    if (stage == 1) its.waits.store(waits, std::memory_order_relaxed);
    if (stage != 3) return;
    std::array<s64, 4> at{};
    for (u32 i = 0; i < 4; ++i) at[i] = its.at[i].load(std::memory_order_relaxed);
    if (at[0] == 0 || at[1] < at[0] || at[2] < at[1] || at[3] < at[2]) return;
    its.at[0].store(0, std::memory_order_relaxed); // (several labels may hang on one list: the first counts)
    std::scoped_lock lock{g_answers_mutex};
    auto& sum = g_lane_ms[its.waits.load(std::memory_order_relaxed)];
    ++sum[0];
    for (u32 i = 0; i < 3; ++i) sum[i + 1] += double(at[i + 1] - at[i]) / 1e6;
}
std::array<u64, Native::MemoCounters> g_memo_from{}; ///< SHADGT_MEMO_COUNTS=1: what was counted before the flight
void TellWent(double pictures) noexcept {
    if (Native::MemoCountsOn()) {
        std::printf("memo counts a picture, by number:");
        for (size_t i = 0; i < Native::MemoCounters; ++i) {
            if (const u64 count = Native::g_memo_counts[i].load() - g_memo_from[i]; count != 0) std::printf(" %zu=%.1f", i, count / pictures);
        }
        std::printf("\n");
    }
    if (g_tell_pixels) g_tell_pixels();
    std::scoped_lock lock{g_answers_mutex};
    std::map<std::pair<u32, std::string>, std::pair<u32, std::string>> sums;
    for (const auto& [key, count] : g_went) {
        auto& [all, programs] = sums[{std::get<0>(key), std::get<1>(key)}];
        all += count;
        if (programs.size() < 90) programs += fmt::format(" {:x}", std::get<2>(key));
    }
    for (u32 waits = 0; waits < 2; ++waits) {
        const auto& sum = g_lane_ms[waits];
        if (sum[0] > 0) std::printf("lists of the compute queue%s: %.1f a picture; %.3f ms until the Vulkan thread came to it, %.3f for the driver, %.3f until its end was heard of\n", waits ? " that wait for graphics work" : "", sum[0] / pictures,
                                    sum[1] / sum[0], sum[2] / sum[0], sum[3] / sum[0]);
    }
    u32 begun = 0;
    for (const auto& [size, count] : g_passes_begun) begun += count;
    if (g_looked_at != 0) std::printf("skipping: %.0f of %.0f draws a picture left out\n", g_left_out / pictures, g_looked_at / pictures);
    std::printf("passes begun, a picture: %.1f;", begun / pictures);
    for (const auto& [size, count] : g_passes_begun) if (count / pictures >= 0.9) std::printf(" %ux%u %.1f;", size.first, size.second, count / pictures);
    std::printf("\n");
    std::map<std::array<u64, 3>, std::array<DrawSum, 4>> passes;
    std::array<DrawSum, 4> draws{};
    for (const auto& [key, sum] : g_draw_times) {
        const u32 way = key.second >> 4 ? 3 : key.second & 3;
        passes[key.first][way].count += sum.count, passes[key.first][way].ms += sum.ms, draws[way].count += sum.count, draws[way].ms += sum.ms;
    }
    std::printf("draws a picture: main recorder: turned away %.1f, %.3f ms; pass too short, or its begin %.1f, %.3f ms; shared %.1f, %.3f ms; the others %.1f, %.3f ms\n", draws[0].count / pictures, draws[0].ms / pictures,
                draws[1].count / pictures, draws[1].ms / pictures, draws[2].count / pictures, draws[2].ms / pictures, draws[3].count / pictures, draws[3].ms / pictures);
    std::vector<std::pair<std::array<u64, 3>, std::array<DrawSum, 4>>> by_time{passes.begin(), passes.end()};
    std::ranges::sort(by_time, [](const auto& a, const auto& b) { return a.second[0].ms + a.second[1].ms > b.second[0].ms + b.second[1].ms; });
    for (size_t i = 0; i < by_time.size() && i < 40; ++i) {
        const auto& [at, its] = by_time[i];
        std::printf("pass: colour %llx depth %llx %llux%llu %llu samples: away %.1f, %.3f ms; short %.1f, %.3f ms; shared %.1f\n", (unsigned long long)at[0], (unsigned long long)at[1], (unsigned long long)(at[2] >> 16 & 0xffff),
                    (unsigned long long)(at[2] & 0xffff), (unsigned long long)(at[2] >> 32), its[0].count / pictures, its[0].ms / pictures, its[1].count / pictures, its[1].ms / pictures, (its[2].count + its[3].count) / pictures);
    }
    std::vector<std::pair<std::pair<u64, u32>, JobSum>> jobs{g_job_times.begin(), g_job_times.end()};
    std::ranges::sort(jobs, [](const auto& a, const auto& b) { return a.second.ms + a.second.repeat_ms > b.second.ms + b.second.repeat_ms; });
    JobSum all{};
    for (const auto& [key, sum] : jobs) all.count += sum.count, all.repeated += sum.repeated, all.ms += sum.ms, all.bind_ms += sum.bind_ms, all.repeat_ms += sum.repeat_ms;
    std::printf("jobs: %.1f a picture, %.1f of them repeated; in full %.3f ms a picture (%.3f of it to bind), repeated %.3f\n", all.count / pictures, all.repeated / pictures, all.ms / pictures,
                all.bind_ms / pictures, all.repeat_ms / pictures);
    for (size_t i = 0; i < jobs.size() && i < 26; ++i) {
        const auto& [key, sum] = jobs[i];
        const double full = std::max(1u, sum.count - sum.repeated);
        std::printf("job: %llx queue %u, %.1f a picture, %.1f repeated, %u buffers, %u pictures: %.3f ms a picture in full, %.1f us each, %.1f to bind\n", (unsigned long long)key.first, key.second, sum.count / pictures,
                    sum.repeated / pictures, sum.parts & 255, sum.parts >> 8, sum.ms / pictures, sum.ms * 1e3 / full, sum.bind_ms * 1e3 / full);
        static constexpr const char* names[]{"regions", "watch", "copies", "write-back plan", "buffers", "stages"};
        if (i < 8) for (u32 k = 0; k < 6; ++k) if (sum.in[k][1] != 0) std::printf("     %s %.1f us, %.1f times, %.1f of them\n", names[k], sum.in[k][0] * 1e3 / full, sum.in[k][1] / full, sum.in[k][2] / full);
    }
    for (const auto& [key, sum] : sums) std::printf("went: queue %u, %.1f a picture: %s;%s\n", key.first, sum.first / pictures, key.second.c_str(), sum.second.c_str());
}
void Handed(u32 queue) noexcept {
    g_answers[queue & 63].handed.store(NowNs(), std::memory_order_relaxed);
}
void AnswerTimes(double* out, bool anew) noexcept {
    std::scoped_lock lock{g_answers_mutex};
    if (anew && Native::MemoCountsOn()) for (size_t i = 0; i < Native::MemoCounters; ++i) g_memo_from[i] = Native::g_memo_counts[i].load();
    if (anew) g_passes_begun.clear(), g_left_out = g_looked_at = 0, g_draw_times.clear(), g_went.clear(), g_lane_ms = {}, g_job_times.clear();
    for (auto& its : g_answers) {
        if (anew) {
            its.count = 0, its.ms = {};
            continue;
        }
        *out++ = double(its.count);
        for (const double ms : its.ms) *out++ = its.count ? ms / double(its.count) : 0.0;
    }
}

LabelScope::LabelScope(const Ticket& ticket) noexcept {
    LabelMade(ticket);
    AnswerAt(ticket, 1);
    t_label = ticket, t_put_off = false;
    std::scoped_lock lock{g_labels_mutex};
    auto& lane = g_lanes[ticket.lane];
    lane.labels.emplace_back(ticket.queue, ticket.number);
    lane.count.store(u32(lane.labels.size()), std::memory_order_release);
    t_now = ticket;
}
LabelScope::~LabelScope() {
    t_label = {};
    if (!std::exchange(t_put_off, false)) Come(t_now);
}
Ticket TakeLabel() noexcept {
    return std::exchange(t_label, {});
}
void PutOff() noexcept {
    t_put_off = true;
}
void Come(const Ticket& ticket) noexcept {
    AnswerAt(ticket, 2);
    LookAtDone(ticket);
    if (KeptOn()) LookAtKept(ticket);
    std::scoped_lock lock{g_labels_mutex};
    auto& come = g_labels_come[ticket.queue];
    auto& ahead = g_labels_ahead[ticket.queue];
    ahead.insert(ticket.number);
    u32 upto = come.load(std::memory_order_relaxed);
    while (!ahead.empty() && *ahead.begin() == upto + 1) ahead.erase(ahead.begin()), ++upto;
    come.store(upto, std::memory_order_release);
}
u32 LabelsCome(u32 queue) noexcept {
    return g_labels_come[queue & 63].load(std::memory_order_acquire);
}
void WaitsFor(u32 submission, u32* labels) noexcept {
    std::fill_n(labels, 64, 0);
    std::scoped_lock lock{g_waits_mutex, g_labels_mutex};
    const auto its = g_waits_for.find(submission);
    if (its == g_waits_for.end()) return;
    for (const u32 writer : its->second) {
        const auto& lane = g_lanes[writer >> 26].labels;
        const u32 number = writer & 0x3ffffff;
        if (number == 0 || number > lane.size()) continue; // no label came after it
        const auto [queue, of_queue] = lane[number - 1];
        labels[queue & 63] = std::max(labels[queue & 63], of_queue);
    }
}
Place Here() noexcept {
    // (the decoder's own place is what it has come to, not how far the recorder is)
    if (t_decodes != ~0u) return {.run = g_runs.load(std::memory_order_relaxed), .lane = t_decodes + 100, .labels = u32(g_progress[t_decodes & 63].load(std::memory_order_relaxed))};
    const u32 lane = std::min<u32>(AmdGpu::t_guest_queue, 31);
    return {.run = g_runs.load(std::memory_order_relaxed), .lane = lane, .labels = g_lanes[lane].count.load(std::memory_order_acquire)};
}
void Reset() noexcept {
    g_runs.fetch_add(1), g_done_run.fetch_add(1);
    if (!SpiedOn().empty()) {
        static const bool started = (std::thread(&Spy).detach(), true);
        std::fprintf(stderr, "[spy] %.3f run %u begins %d\n", SpyTime(), g_runs.load(), started);
    }
    {
        std::scoped_lock lock{g_bound_mutex};
        g_bound_by_label.clear(), g_read_by_label.clear(), g_read.clear(), g_read_known.clear();
        for (auto& its : g_bound) its.clear();
    }
    std::scoped_lock lock{g_labels_mutex};
    for (auto& lane : g_lanes) lane.labels.clear(), lane.count.store(0);
    for (u32 queue = 0; queue < 64; ++queue) g_labels_decoded[queue].store(0), g_labels_come[queue].store(0), g_labels_ahead[queue].clear();
}

void Expect(u32 submission, const u64* progress) {
    Expected next{.submission = submission, .progress = {}};
    std::copy_n(progress, next.progress.size(), next.progress.begin());
    std::scoped_lock lock{g_expected_mutex};
    g_expected.push_back(next);
    g_expects.store(true, std::memory_order_release);
}

u32 Made() noexcept {
    return g_made.load(std::memory_order_acquire);
}
u32 Through() noexcept {
    return g_through.load(std::memory_order_acquire);
}
} // namespace Flight

namespace {
/// What each named thread has worked so far, in milliseconds (one that waits in a loop counts as working). As ryty-replay's.
std::map<std::wstring, double> ThreadWork() {
    std::map<std::wstring, double> work;
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{.dwSize = sizeof(entry)};
    for (BOOL more = Thread32First(all, &entry); more; more = Thread32Next(all, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId()) continue;
        const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
        if (!thread) continue;
        PWSTR name = nullptr;
        FILETIME made, ended, kernel, user;
        if (SUCCEEDED(GetThreadDescription(thread, &name)) && name && *name && GetThreadTimes(thread, &made, &ended, &kernel, &user)) {
            const auto ms = [](const FILETIME& time) { return double(u64{time.dwHighDateTime} << 32 | time.dwLowDateTime) / 1e4; };
            work[name] += ms(kernel) + ms(user);
        }
        if (name) LocalFree(name);
        CloseHandle(thread);
    }
    CloseHandle(all);
    return work;
}

std::atomic<u64> g_pictures{}; ///< of the game, since it began

/// threads.txt beside the recordings: every five seconds what the renderer's threads have worked a picture. A flight of the same
/// stretch is measured against it.
void TellThreads(std::stop_token stop) {
    std::ofstream file{Root() / "threads.txt", std::ios::binary};
    auto then = Clock::now();
    auto work = ThreadWork();
    u64 pictures = g_pictures.load(), draws = Common::GetWorkCounters().draws.load();
    while (!stop.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::seconds{5});
        const auto now = Clock::now();
        auto work_now = ThreadWork();
        const u64 pictures_now = g_pictures.load(), draws_now = Common::GetWorkCounters().draws.load();
        if (const double count = double(pictures_now - pictures); count > 0) {
            std::vector<std::pair<double, std::wstring>> threads;
            for (const auto& [name, ms] : work_now) threads.emplace_back((ms - work[name]) / count, name);
            std::ranges::sort(threads, std::greater{});
            std::time_t clock = std::time(nullptr);
            std::tm local{};
            localtime_s(&local, &clock);
            file << fmt::format("{:02}:{:02}:{:02} {}{:.2f} ms a picture, {:.0f} draws; work:", local.tm_hour, local.tm_min, local.tm_sec,
                                g_state.load() == State::Off ? "" : "(recording) ",
                                std::chrono::duration<double, std::milli>(now - then).count() / count, double(draws_now - draws) / count);
            for (size_t i = 0; i < std::min<size_t>(threads.size(), 14); ++i) file << fmt::format(" {} {:.2f},", Narrow(threads[i].second), threads[i].first);
            file << std::endl;
        }
        then = now, work = std::move(work_now), pictures = pictures_now, draws = draws_now;
    }
}
} // namespace

double PictureTime() noexcept {
    return g_most > 1 && g_state.load(std::memory_order_acquire) != State::Off ? g_pace.Seconds() : 0;
}

u64 Progress(u32 queue) noexcept {
    return g_progress[queue & 63].load(std::memory_order_acquire);
}
void ResetProgress() noexcept {
    for (auto& count : g_progress) count.store(0, std::memory_order_release);
}

bool Ask(u32 most) noexcept {
    try {
        if (Root().empty()) {
            LOG_WARNING(Render, "DIAG-SGT-522: Ctrl+F9 records nothing: SHADGT_OFFLINE_RECORDER is not set");
            return false;
        }
        if (g_state.load(std::memory_order_acquire) != State::Off || !liverpool) {
            g_enough = true;
            return false;
        }
        for (const char* const name : {"SHADGT_EARLY_FENCES", "SHADGT_EARLY_FENCES_FLAG", "SHADGT_OCCLUSION_AT_DECODE"}) {
            const char* const env = std::getenv(name);
            if (env && *env && *env != '0') { // labels written at decoding do not pass by the journal
                LOG_ERROR(Render, "DIAG-SGT-522: nothing is recorded with {}", name);
                return false;
            }
        }
        u32 kept = 0;
        std::error_code none;
        for (const auto& entry : std::filesystem::directory_iterator{Root(), none}) {
            kept += entry.is_directory(none) && entry.path().filename().wstring().starts_with(L"picture-");
        }
        if (kept >= kKept) {
            LOG_ERROR(Render, "DIAG-SGT-522: {} recordings are kept already in {}: delete one first", kept, Narrow(Root().wstring()));
            Beep(300, 400);
            return false;
        }
        kRoom = most > 1 ? kRoomInSeries : kRoomForOne;
        g_data = std::make_unique_for_overwrite<u8[]>(kRoom);
        g_hot.clear();
        g_asked_at = Clock::now();
        g_tries = 0;
        g_enough = false;
        g_most = most, g_last = most - 1;
        g_number = g_together = 0;
        g_paused = RytyGt7RacePaused();
        g_pace.Settle();
        g_state.store(State::Asked, std::memory_order_release);
        LOG_WARNING(Render, "DIAG-SGT-522: a picture will be recorded; the race goes on by {:.2f} ms with each", g_pace.Seconds() * 1e3);
        Beep(1100, 60);
        return true;
    } catch (const std::exception& error) {
        LOG_ERROR(Render, "DIAG-SGT-522: nothing is recorded: {}", error.what());
        return false;
    }
}

void Submit(u32 count, const u32* const* draws, const u32* draw_bytes, const u32* const* constants, const u32* constant_bytes) noexcept {
    if (!g_on.load(std::memory_order_acquire)) return;
    NoteSignals(false);
    LookAtHot(false);
    std::scoped_lock lock{g_mutex};
    u8* to = Take(File::Kind::Submit, 0, sizeof(File::SubmitHead) + u64{count} * sizeof(File::Pair));
    if (!to) return;
    const File::SubmitHead head{.count = count, .reserved = 0};
    std::memcpy(to, &head, sizeof(head));
    to += sizeof(head);
    for (u32 i = 0; i < count; ++i, to += sizeof(File::Pair)) {
        const File::Pair pair{.draws = reinterpret_cast<u64>(draws[i]), .constants = constants ? reinterpret_cast<u64>(constants[i]) : 0,
                              .draw_bytes = draw_bytes[i], .constant_bytes = constant_bytes ? constant_bytes[i] : 0};
        std::memcpy(to, &pair, sizeof(pair));
    }
}

void DingDong(u32 queue, VAddr ring, u32 ring_words, u32 from, u32 to) noexcept {
    NativeRenderer::ReplayMarkRead(ring, u64{ring_words} * 4, false);
    if (!g_on.load(std::memory_order_acquire)) return;
    NoteSignals(false);
    LookAtHot(false);
    const u32 end = to > from ? to : ring_words; // as sceGnmDingDong: past the ring's end it goes on at its start
    const u32 again = to > from ? 0 : to;
    const File::DingDongHead head{.from = from, .to = to, .words = end - from + again, .reserved = 0};
    std::scoped_lock lock{g_mutex};
    if (u8* const at = Take(File::Kind::DingDong, queue, sizeof(head) + u64{head.words} * 4)) {
        std::memcpy(at, &head, sizeof(head));
        Read(ring + u64{from} * 4, at + sizeof(head), u64{end - from} * 4);
        if (again) Read(ring, at + sizeof(head) + u64{end - from} * 4, u64{again} * 4);
    }
}

void SubmitDone(const u32* next_offsets) noexcept {
    if (g_pictures.fetch_add(1, std::memory_order_relaxed) == 0 && !Root().empty()) {
        static std::jthread tells{TellThreads};
        tells.detach();
    }
    const State state = g_state.load(std::memory_order_acquire);
    if (state == State::Off) return g_pace.Picture();
    try {
        if (state == State::Running) {
            NoteSignals(false);
            {
                std::scoped_lock lock{g_mutex};
                Take(File::Kind::SubmitDone, 0, 0);
            }
            if (!End() || g_state.load(std::memory_order_relaxed) != State::Asked) return;
        }
        std::string why;
        if (Drain(why) && Begin(next_offsets, why)) return;
        if (g_number == 0) return Again(why);
        LOG_ERROR(Render, "DIAG-SGT-522: the series ends here: {}", why); // one missing in the middle is of no use
        Finish(false);
    } catch (const std::exception& error) {
        LOG_ERROR(Render, "DIAG-SGT-522: nothing is recorded: {}", error.what());
        Close(State::Off);
    }
}

void Flip(s32 index, s32 mode, s64 argument) noexcept {
    if (g_on.load(std::memory_order_acquire)) Put(File::Kind::Flip, 0, File::FlipCall{.index = index, .mode = mode, .argument = argument});
}

void Refuse(const char* why) noexcept {
    if (!g_on.load(std::memory_order_acquire)) return;
    std::scoped_lock lock{g_mutex};
    if (!g_refused) g_refused = why;
}

void Label(u32 queue, VAddr address, const u8* value, u64 size) noexcept {
    Count(queue);
    NativeRenderer::ReplayMarkRead(address, 8, false);
    Flight::UsedBy(queue, address, 8);
    if (!g_on.load(std::memory_order_acquire)) return;
    // Its job has yet to run, so what is there now is what was there before.
    File::LabelWrite label{.address = address, .bytes = u32(size), .before_bytes = u32(size ? size : 8)};
    if (address == 0 || !Core::RytyMemory::IsGuestReadable(address, label.before_bytes)) label.before_bytes = 0;
    std::scoped_lock lock{g_mutex};
    if (u8* to = Take(File::Kind::Label, queue, sizeof(label) + label.bytes + label.before_bytes)) {
        std::memcpy(to, &label, sizeof(label));
        to += sizeof(label);
        if (size) std::memcpy(to, value, size);
        if (label.before_bytes) Read(address, to + size, label.before_bytes);
    }
}

void CommandBuffer(u32 queue, const u32* words, u64 count, bool nested, bool constants) noexcept {
    Count(queue);
    const auto address = reinterpret_cast<VAddr>(words);
    NativeRenderer::ReplayMarkRead(address, count * 4, false);
    if (nested || queue == 0) Flight::UsedBy(queue, address, count * 4); // (a ring is written over once it is decoded)
    if (!g_on.load(std::memory_order_acquire)) return;
    const bool games = count != 0 && Core::RytyMemory::IsGuestReadable(address, count * 4);
    const bool held = games && nested && queue != 0;
    const File::Commands commands{.address = address, .hash = games ? Core::RytyMemory::HashGuestMemory(address, count * 4) : 0, .words = u32(count),
                                  .flags = (nested ? u32(File::Nested) : 0) | (constants ? u32(File::Constants) : 0) |
                                           (games ? 0 : u32(File::NotTheGames)) | (held ? u32(File::Held) : 0)};
    std::scoped_lock lock{g_mutex};
    if (u8* const to = Take(File::Kind::CommandBuffer, queue, sizeof(commands) + (held ? count * 4 : 0))) {
        std::memcpy(to, &commands, sizeof(commands));
        if (held) Read(address, to + sizeof(commands), count * 4);
    }
}

void Rewind(u32 queue, const u32* packet, u64 count, bool waited) noexcept {
    Count(queue);
    if (!g_on.load(std::memory_order_acquire)) return;
    const auto address = reinterpret_cast<VAddr>(packet);
    Put(File::Kind::Rewind, queue,
        File::Commands{.address = address, .hash = Core::RytyMemory::HashGuestMemory(address, count * 4), .words = u32(count),
                       .flags = waited ? u32(File::Waited) : 0});
}

void Wait(u32 queue, const AmdGpu::PM4CmdWaitRegMem& wait) noexcept {
    Count(queue);
    if (wait.mem_space.Value() == AmdGpu::PM4CmdWaitRegMem::MemSpace::Memory) {
        const auto label = reinterpret_cast<VAddr>(wait.Address<u32*>());
        Flight::UsedBy(queue, label, 8); // it is read again when the recorder comes to it
        g_waits_at[queue & 63] = label;
    }
    if (!g_on.load(std::memory_order_acquire)) return;
    const bool memory = wait.mem_space.Value() == AmdGpu::PM4CmdWaitRegMem::MemSpace::Memory;
    File::WaitPacket packet{.address = memory ? reinterpret_cast<u64>(wait.Address<u32*>()) : wait.Reg(), .reference = wait.ref,
                            .mask = wait.mask, .function = u32(wait.function.Value()), .memory = memory, .seen = 0, .reserved = 0,
                            .packet = reinterpret_cast<u64>(&wait)};
    if (memory) {
        if (Core::RytyMemory::IsGuestReadable(packet.address, 4)) {
            Read(packet.address, &packet.seen, 4);
        } else {
            packet.memory = 2; // a flip's label: it lies elsewhere in a replay
        }
    }
    Put(File::Kind::Wait, queue, packet);
}

void Decoded(u32 queue) noexcept {
    if (!g_on.load(std::memory_order_acquire)) return;
    std::scoped_lock lock{g_mutex};
    Take(File::Kind::Decoded, queue, 0);
}

} // namespace Vulkan::ReplayRecord
