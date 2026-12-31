// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522 (SHADGT_OFFLINE_RECORDER): one picture of the running game is recorded for ryty-replay. These are the places the
// renderer tells it from. Without the CMake option RYGT_REPLAY each of them is nothing. With it each is one call and no branch.

#pragma once

#ifdef RYGT_REPLAY

#include <vector>
#include <mutex>
#include <array>
#include <filesystem>

#include "common/types.h"

namespace AmdGpu {
struct PM4CmdWaitRegMem;
}

namespace Vulkan::ReplayRecord {

/// The key: the window's thread, or ryty-replay's test. False: nothing will be recorded. More than one picture is a series: at most so
/// many, of the later ones what differs from the one before; it ends 100 pictures after a pause has ended, or when asked again.
bool Ask(u32 most = 1) noexcept;

/// The game's calls, under gnmdriver's lock (a flip: any thread).
[[gnu::noinline]] void Submit(u32 count, const u32* const* draws, const u32* draw_bytes, const u32* const* constants,
                              const u32* constant_bytes) noexcept;
[[gnu::noinline]] void DingDong(u32 queue, VAddr ring, u32 ring_words, u32 from, u32 to) noexcept;
[[gnu::noinline]] void SubmitDone(const u32* next_offsets) noexcept; ///< pictures begin and end here
[[gnu::noinline]] void Flip(s32 index, s32 mode, s64 argument) noexcept;
/// What a replay of a single picture cannot do has happened: this picture is not taken.
[[gnu::noinline]] void Refuse(const char* why) noexcept;

/// The decoder's, on the command thread.
[[gnu::noinline]] void Label(u32 queue, VAddr address, const u8* value, u64 size) noexcept;
[[gnu::noinline]] void CommandBuffer(u32 queue, const u32* words, u64 count, bool nested, bool constants = false) noexcept;
[[gnu::noinline]] void Rewind(u32 queue, const u32* packet, u64 count, bool waited) noexcept;
[[gnu::noinline]] void Wait(u32 queue, const AmdGpu::PM4CmdWaitRegMem& wait) noexcept;
[[gnu::noinline]] void Decoded(u32 queue) noexcept;

/// While a series is recorded a picture takes a second or two, and the race went on by 0.06 to 0.3 s with each: a picture then had the
/// new textures and the memory of ten to twenty of the game's. So the game gets a picture's time with each picture, no more. How long
/// that is, in seconds; 0: nothing is recorded and time goes by as ever.
double PictureTime() noexcept;

/// How many of the four above each queue has come to since it was last set back, also when nothing is recorded: a replay writes what the
/// game wrote only once each queue is as far as it was in the game then.
u64 Progress(u32 queue) noexcept;
void ResetProgress() noexcept;

/// A series at full speed (ryty-replay --flight). The game writes over memory once the label of the job that used it has come, and when
/// that comes is the renderer's affair: with the card's work or, for a compute queue's, often before. So while the series is played
/// carefully each piece of the game's memory notes the label that comes next on the queue that uses it, and in the flight that one is
/// waited for, no more.
/// With SHADGT_DIAG_GPU_TIME=1: what the card's own clock says of the lists it has run, of the drawing's queue and of the compute queue.
struct CardTime {
    double busy_ms = 0, window_ms = 0; ///< in lists; from the first one's begin to the last one's end
    u64 first = 0, last = 0, lists = 0;
    std::vector<float> gaps; ///< ms between two lists with nothing on this queue
};
extern std::array<CardTime, 2> g_card_time;
extern std::mutex g_card_time_mutex;

namespace Flight {
void Note(bool on) noexcept;
void Used(VAddr address, u64 size) noexcept;                   ///< by the job the recorder is at
void UsedBy(u32 queue, VAddr address, u64 size) noexcept;      ///< by the decoder, for this queue
/// `labels`: by queue, how many of its labels have to have come (64), and behind them the last submission that used it on the graphics queue and on any other. False: used by something no label has followed yet.
bool LastUse(VAddr address, u64 size, u32* labels) noexcept;
void CardWrites(VAddr address, u64 size) noexcept; ///< a job of the card writes that range
void NextPicture() noexcept;
/// Words the card had left and the game has written since, with nothing changed: submission, address, value of each (of the careful run).
u64 Left(const u64** words) noexcept;
/// With RYTY_REPLAY_PLAYERS: every range that was used, and by which submission.
struct UseSeen {
    u32 submission; ///< handed in last then
    u32 lane;       ///< 0: the drawing; else a compute queue, or a lane of the renderer's own
    u64 address, size;
};
u64 UsesSeen(const UseSeen** uses) noexcept;
void Submission(u32 number) noexcept; ///< what is used from now on is used by this one
bool CardWroteNow(VAddr address) noexcept;
bool CardWroteLately(VAddr address) noexcept;
void WentWhere(u32 queue, u64 program, const char* how) noexcept; ///< a job of a compute queue: which of the card's it goes to, and why
void Handed(u32 queue) noexcept;                  ///< the player hands in a job there now
void TellWent(double pictures) noexcept;
/// A list for the card's compute queue: 0 recorded, 1 the Vulkan thread comes to it, 2 handed to the driver, 3 its end was heard of.
void LaneList(u64 value, u32 stage, bool waits = false) noexcept;
/// How long a draw takes on a recorder, by the picture it goes into and how it came there.
enum class DrawWay : u32 { Away, Short, Shared }; ///< turned away by its registers; its pass is too short, or still is; in a section
inline thread_local DrawWay t_draw_way = DrawWay::Away;
struct DrawTime {
    DrawTime(u64 colour, u64 depth, u32 size, u32 samples) noexcept;
    ~DrawTime();
    std::array<u64, 3> where;
    s64 from;
};
inline void (*g_tell_pixels)() noexcept = nullptr; ///< writes down which draws showed a pixel (RYTY_REPLAY_PIXELS)
/// A what-if (RYTY_REPLAY_SKIP=<file of RYTY_REPLAY_PIXELS>): whether this draw showed no pixel in this very picture when that was written. Command thread.
[[gnu::noinline]] bool ShowsNothing(u64 colour, u64 depth, u64 indices, u32 count, u32 instances, u32 offset, u64 picture) noexcept;
/// Passes the card begins, by size.
[[gnu::noinline]] void CountPass(u32 width, u32 height) noexcept;
/// A place a compute job writes to for the first time (RYTY_REPLAY_EVENTS=1).
[[gnu::noinline]] void FirstPlace(u64 address, u64 size) noexcept;
/// How long the recorder takes for a job, by program: looked up, bound, recorded.
struct JobTime {
    JobTime() noexcept;
    ~JobTime();
    void Bound() noexcept;
    u64 program{};
    u32 parts{}; ///< buffers | pictures << 8
    bool repeated{};
    s64 from, bound{};
};
/// A part of the job at hand (nothing outside one): 0 a region brought up to date, 1 its pages watched, 2 its copies recorded, 3 the
/// write-back planned, 4 all buffers bound, 5 all stages bound; `count`: pages and the like.
struct JobPart {
    explicit JobPart(u32 part, u64 count = 0) noexcept;
    ~JobPart();
    u32 part;
    s64 from{};
};
void AnswerTimes(double* out, bool anew) noexcept; ///< 64 queues: answers, ms to the decoder, to the recorder, until the label has come ///< in this picture, by 64 bytes

u32 LabelsCome(u32 queue) noexcept;
/// The labels a submission has to have seen: of the jobs of other compute queues that wrote last what it uses. By queue: 64 numbers.
void WaitsFor(u32 submission, u32* labels) noexcept;
/// Where the recorder is: how often the labels were counted anew, its lane, and how many of that lane's labels it has passed. The same
/// job is at the same place in a careful run and in its flight.
struct Place {
    u32 run = 0, lane = 0, labels = 0;
    bool operator==(const Place&) const = default;
};
Place Here() noexcept;
/// RYTY_REPLAY_DONE=<file>: what a job has bound, looked at when the label behind it comes: its inputs and its results are there then, and
/// nobody has been told that they may be written over. Records of 208 bytes.
void NoteBound(VAddr address, u64 size, bool write, u64 program) noexcept;
/// RYTY_REPLAY_PRINTS: what the decoder reads itself (2), and where a range is bound from (16 and more: Bound), beside the ranges bound.
extern void (*g_print)(VAddr, u64, u32, u64);
void Print(VAddr address, u64 size, u32 what, u64 program) noexcept;
/// RYTY_REPLAY_WORDS=<address>[,<address>..]: all words of a range that is bound there, on stderr.
void TellWords(const char* when, VAddr address, u64 size, bool write, u64 program) noexcept;
void Reset() noexcept;                                         ///< the labels are counted anew. Only while nothing is under way
struct Ticket {
    u32 queue = 0, number = 0, lane = 0;
};
/// Around what the recorder does for a label. It has come at the end of this, unless its signal was put off (PutOff).
class LabelScope {
public:
    explicit LabelScope(const Ticket& ticket) noexcept;
    ~LabelScope();
};
Ticket NewLabel(u32 queue, u32 lane) noexcept; ///< decoded
Ticket TakeLabel() noexcept;                   ///< the one the recorder is at, once; number 0: none
void PutOff() noexcept;
void Come(const Ticket& ticket) noexcept;
/// Once each queue's count (Progress) has come so far, the recorder tells that it has made all until there, and then when the card is
/// through with it. In order.
void Expect(u32 submission, const u64* progress);
u32 Through() noexcept; ///< the last one the card is through with
u32 Made() noexcept;    ///< and the recorder
} // namespace Flight

/// Saves the game's memory (and the card's pictures) into the folder while everything stands still.
/// `number`: see RytyReplay::Share.
inline bool (*save_memory)(const std::filesystem::path& folder, u32 number) = nullptr;

} // namespace Vulkan::ReplayRecord

namespace Vulkan::ReplayTest {
/// ryty-replay study --lose n: every n-th draw a helper records is left out, a fault its comparison has to find.
[[gnu::noinline]] bool LosesDraw() noexcept;
/// RYTY_REPLAY_SLOW=<stage>,<us>: this much is added to one of the threads at each draw (r: whoever records it, c: the command thread) or each
/// submission (v: the Vulkan thread; p: the game's part, in the tool). k,<MB>: the card fills so much at the begin of each list. How much of it a
/// picture then takes longer says how far that one sets the pace, with nothing else changed.
enum class Stage : char { Recorder = 'r', Commands = 'c', Vulkan = 'v', Card = 'k' };
[[gnu::noinline]] void Slow(Stage stage) noexcept;
double SlowBy(Stage stage) noexcept; ///< what was asked of this one, or 0
double SlowedMs() noexcept;          ///< all that was added
/// ryty-replay study --delay seed: some of the calls wait up to 0.2 ms, others each time and with each seed.
[[gnu::noinline]] void Delay(u32 place) noexcept;
} // namespace Vulkan::ReplayTest

#define RYTY_JOURNAL(...) ::Vulkan::ReplayRecord::__VA_ARGS__
#define RYTY_DELAY(place) ::Vulkan::ReplayTest::Delay(place)
#else
#define RYTY_DELAY(place) ((void)0)
#define RYTY_JOURNAL(...) ((void)0)
#endif
