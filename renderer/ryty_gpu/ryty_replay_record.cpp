// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: the journal of one picture (ryty_replay_format.h). A picture lies between two sceGnmSubmitDone. At both of them
// the game's submit thread is held with gnmdriver's lock, so nothing new comes, until everything handed in is decoded, recorded,
// done on the card and told to the game. Where that does not come in time the lock is let go and the next picture is tried: a
// decoded wait may be for work another thread has yet to hand in. Nothing here waits without a limit.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include "common/game_title.h"
#include "common/guest_clock.h"
#include "common/logging/log.h"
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
#include "ryty_gpu/ryty_vr.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"

#include <windows.h>
#include <intrin.h>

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

constexpr u64 kRoom = 16 << 20; ///< taken when the key is pressed: the hooks never allocate
constexpr u32 kTries = 25;      ///< pictures; one that does not come to rest holds the game for 0.2 s
constexpr auto kPatience = std::chrono::seconds{20};
constexpr u32 kKept = 2; ///< recordings (some 5 GB each)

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

void Close(State state) {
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
    NoteSignals(true);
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

void Save() {
    std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    std::array<char, 32> name{};
    std::strftime(name.data(), name.size(), "picture-%Y%m%d-%H%M%S", &local);
    const auto folder = Root() / name.data();
    std::filesystem::create_directories(folder);

    if (!save_memory || !save_memory(folder)) { // first: the game's other threads go on writing
        std::error_code gone;
        std::filesystem::remove_all(folder, gone); // (made a moment ago)
        throw std::runtime_error{"its memory could not be saved"};
    }
    const std::string found = Examine();
    LOG_WARNING(Render, "DIAG-SGT-522: {}", found);
    WriteFile(folder / "check.txt", found);
    File::Head head{.name = {}, .version = File::kVersion, .head_bytes = sizeof(File::Head), .events = g_events, .bytes = g_used};
    std::memcpy(head.name, File::kName, sizeof(head.name));
    WriteFile(folder / "picture.bin", {{&head, sizeof(head)}, {g_data.get(), g_used}});
    WriteFile(folder / "environment.txt", Environment());
    WriteFile(folder / "settings.json", Common::RytyReadGameConfig());
    WriteFile(folder / "info.txt", fmt::format("format {}\ncommit {}\nserial {}\nneo {}\n", File::kVersion, Common::g_scm_rev,
                                               Common::CurrentGameSerial(), Libraries::Kernel::sceKernelIsNeoMode()));
    LOG_WARNING(Render, "DIAG-SGT-522: the picture is recorded in {}", Narrow(folder.wstring()));
}

/// sceGnmSubmitDone of the recorded picture. True: whatever became of it, everything handed in is done.
bool End() {
    std::string why;
    const bool drained = Drain(why);
    {
        std::scoped_lock lock{g_mutex};
        g_on.store(false, std::memory_order_relaxed);
        if (g_refused) why = g_refused; // (says more than what may have come of it)
    }
    if (!why.empty()) {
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
            Save();
            saved = true;
        } catch (const std::exception& error) {
            LOG_ERROR(Render, "DIAG-SGT-522: the picture is not saved: {}", error.what());
        }
    }}.join();
    Close(State::Off);
    std::thread{[saved] {
        for (int i = 0; i < (saved ? 2 : 1); ++i) Beep(saved ? 1500 : 300, saved ? 100 : 400);
    }}.detach();
    return true;
}

} // namespace

bool Ask() noexcept {
    try {
        if (Root().empty()) {
            LOG_WARNING(Render, "DIAG-SGT-522: Ctrl+F9 records nothing: SHADGT_OFFLINE_RECORDER is not set");
            return false;
        }
        if (g_state.load(std::memory_order_acquire) != State::Off || !liverpool) return false;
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
        g_data = std::make_unique_for_overwrite<u8[]>(kRoom);
        g_asked_at = Clock::now();
        g_tries = 0;
        g_state.store(State::Asked, std::memory_order_release);
        LOG_WARNING(Render, "DIAG-SGT-522: a picture will be recorded");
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
    if (!g_on.load(std::memory_order_acquire)) return;
    NoteSignals(false);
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
    const State state = g_state.load(std::memory_order_acquire);
    if (state == State::Off) return;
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
        if (!Drain(why) || !Begin(next_offsets, why)) Again(why);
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
    if (!g_on.load(std::memory_order_acquire)) return;
    const auto address = reinterpret_cast<VAddr>(words);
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
    if (!g_on.load(std::memory_order_acquire)) return;
    const auto address = reinterpret_cast<VAddr>(packet);
    Put(File::Kind::Rewind, queue,
        File::Commands{.address = address, .hash = Core::RytyMemory::HashGuestMemory(address, count * 4), .words = u32(count),
                       .flags = waited ? u32(File::Waited) : 0});
}

void Wait(u32 queue, const AmdGpu::PM4CmdWaitRegMem& wait) noexcept {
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
