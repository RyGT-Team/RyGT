// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: picture.bin, the journal of one recorded picture. Written by ryty_replay_record.cpp, read by ryty-replay
// (tools/replay.cpp), which has none of the renderer's headers. A Head, then events: an Event, its body, zeros up to 8 bytes.
// Another layout means another version; a reader refuses what it does not know.

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace RytyReplay {

constexpr std::uint32_t kVersion = 2;
constexpr char kName[8] = "RYTYPIC";

struct Head {
    char name[8];
    std::uint32_t version;
    std::uint32_t head_bytes; ///< where the events begin
    std::uint64_t events;
    std::uint64_t bytes; ///< of all events
};
static_assert(sizeof(Head) == 32);

enum class Kind : std::uint32_t {
    // The state at the start, everything being done.
    Queue = 1,     ///< QueueState: a mapped compute queue
    Display = 2,   ///< DisplayState
    Slot = 3,      ///< DisplaySlot
    Registers = 4, ///< the command processor's, as Liverpool::ReplayState goes through them: only for the build that wrote it
    // The picture.
    Signals = 10,       ///< at the start and whenever one has changed at a call of the game's
    Submit = 11,        ///< SubmitHead, then its Pairs
    DingDong = 12,      ///< DingDongHead, then the ring's words
    SubmitDone = 13,    ///< no body; the last one of the game's calls
    Flip = 14,          ///< FlipCall, by the CPU
    Label = 15,         ///< LabelWrite, then `bytes` of the new value, then `before_bytes` of what was there
    CommandBuffer = 16, ///< Commands: the decoder enters it; with Held its words behind it
    Rewind = 17,        ///< Commands: a REWIND is passed; from its packet to the buffer's end
    Wait = 18,          ///< WaitPacket: a WAIT_REG_MEM is met
    Decoded = 19,       ///< no body: a submission of this queue is decoded
    Memory = 20,        ///< of a series: MemoryWrite, then its bytes: written by the game since the submission before the next one
};

struct Event {
    std::uint32_t kind;
    std::uint32_t bytes; ///< of the body, without the zeros behind it
    std::uint64_t number;
    std::uint64_t tsc;
    std::uint32_t thread;
    std::uint32_t queue; ///< 0: graphics, else the number the game knows the compute queue by
};
static_assert(sizeof(Event) == 32);

struct QueueState {
    std::uint64_t ring, read_pointer;
    std::uint32_t ring_words, pipe;
    std::uint32_t next;       ///< the word the next sceGnmDingDong begins at
    std::uint32_t read_value; ///< of the read pointer
};
struct DisplayState {
    std::uint64_t labels; ///< in the renderer's own memory: of no use to a replay but to know a wait on one by
    std::int32_t flip_rate, shown;
    std::uint32_t hdr, reserved;
};
struct DisplaySlot {
    std::int32_t slot, group; ///< slots of one group were registered by one call
    std::uint64_t address;
    std::uint8_t attribute[40]; ///< BufferAttribute
};

enum Signal : std::uint32_t {
    InRace = 1, RaceRunning = 2, StartSignal = 4, OnTrack = 8, Paused = 16, ReplayReady = 32, IdleDemo = 64, MenuActive = 128,
    SceneRuns = 256,
    Ahead = 512, ///< Gt7LateFrames::EndsAtDecode
};
struct SignalState {
    std::uint32_t bits, refreshes;
    std::uint64_t screen;
    bool operator==(const SignalState&) const = default;
};

struct SubmitHead {
    std::uint32_t count, reserved;
};
struct Pair {
    std::uint64_t draws, constants;
    std::uint32_t draw_bytes, constant_bytes;
};
struct DingDongHead {
    std::uint32_t from, to, words, reserved;
};
struct FlipCall {
    std::int32_t index, mode;
    std::int64_t argument;
};
/// `bytes` 0: the value is not known when it is decoded (a clock); eight bytes of what was there are kept. The first value in
/// memory comes back when all of them are put back from the last event to the first.
struct LabelWrite {
    std::uint64_t address;
    std::uint32_t bytes, before_bytes;
};
enum CommandFlag : std::uint32_t {
    Nested = 1,
    Constants = 2,
    NotTheGames = 4, ///< the renderer's own start packets: the replay's sceGnmSubmitCommandBuffers sends them itself
    Waited = 8,      ///< a REWIND that was not valid yet
    Held = 16,       ///< a compute queue's: GT7 uses their memory again within a picture, so the words are kept
};
struct Commands {
    std::uint64_t address, hash; ///< XXH3 of the words
    std::uint32_t words, flags;
};
struct WaitPacket {
    std::uint64_t address; ///< or the register's number
    std::uint32_t reference, mask, function, memory;
    std::uint32_t seen; ///< the word when the packet was met
    std::uint32_t reserved;
    std::uint64_t packet; ///< where it lies: a replay puts its own flip label's address there
};

/// The game uses the memory of a job's arguments again within a picture, so what lies there at the picture's end is not what the job
/// was given. Whole pages, one after the other. Event::queue 1: the card has written them, too, so a change may be its own.
struct MemoryWrite {
    std::uint64_t address, bytes;
};

constexpr std::uint64_t Padded(std::uint64_t bytes) {
    return (bytes + 7) & ~std::uint64_t{7};
}

/// One level of a picture the card holds (RytyReplayPictures). Tightly packed, as Vulkan copies it into a buffer.
struct Picture {
    std::uint64_t address, bytes, hash;
    std::uint32_t format; ///< VkFormat
    std::uint32_t width, height;
    std::uint32_t aspect, mip, layer, layers, samples;
    std::uint32_t target; ///< drawn or computed into; else a texture that got a drawn picture's content
    std::uint32_t reserved;
};
/// The same in the game and in a replay: where it lies, its shape and level. Several alike are told apart by the caller.
inline std::string PictureName(const Picture& p) {
    char name[160];
    std::snprintf(name, sizeof(name), "card-%llx-f%u-%ux%u-m%u-a%u-l%u+%u-s%u-%s", static_cast<unsigned long long>(p.address), p.format, p.width, p.height,
                  p.mip, p.aspect, p.layer, p.layers, p.samples, p.target ? "target" : "texture");
    return name;
}
/// card-pictures.bin: every picture the card has written, as it is, the one written last at the end: CardPicture, the renderer's own
/// description of it (`info_bytes`: only for a build where it is the same), then a level's `picture.bytes`. The game's memory cannot
/// tell all of it: several pictures lie at one place, and textures the card has written are not in card-memory.bin.
struct CardPicture {
    Picture picture;
    std::uint64_t version; ///< the same for all levels of a picture
    std::uint32_t from_cpu, info_bytes;
};
using WholeSink = void (*)(void* context, const CardPicture* head, const void* info, const std::uint8_t* bytes);

/// card-memory.bin: what the card holds newer than the game's memory, in the game's own layout. Laid over that memory one after the
/// other: first buffers, then pictures, the one written last at the end.
struct CardMemory {
    std::uint64_t address, bytes;
    std::uint64_t kind;
};
enum CardMemoryKind : std::uint64_t {
    Written = 1,  ///< a buffer's pages the card wrote
    MayWrite = 2, ///< pages of a large range a shader could write: the game's memory may be the newer one
    Drawn = 3,    ///< a picture
};
using MemorySink = void (*)(void* context, std::uint64_t address, const std::uint8_t* bytes, std::uint64_t size, std::uint64_t kind);

/// Of each picture of a series only small ones are kept, and the display's: the light GT7 measures and what comes of it.
inline bool IsDisplay(const Picture& p) {
    return p.format == 64 && p.width >= 1280 && p.address < 0x300000000 && p.mip == 0; // (A2B10G10R10)
}
inline bool IsLight(const Picture& p) {
    return p.address >= 0xe000000000 && p.width <= 64 && p.height <= 64 && p.mip == 0 && p.bytes <= 32768;
}
/// Every fourth texel of every fourth row.
inline std::string Shrunk(const Picture& p, const std::uint8_t* bytes) {
    std::string small;
    small.reserve(p.bytes / 16);
    for (std::uint32_t y = 0; y + 4 <= p.height; y += 4) {
        for (std::uint32_t x = 0; x + 4 <= p.width; x += 4) small.append(reinterpret_cast<const char*>(bytes) + (std::uint64_t{y} * p.width + x) * 4, 4);
    }
    return small;
}

/// `bytes` null: it is not read (several samples, or too large).
using PictureSink = void (*)(void* context, const Picture* picture, const std::uint8_t* bytes);

/// As the command processor compares it.
constexpr bool Answers(const WaitPacket& wait, std::uint32_t value) {
    const std::uint32_t masked = value & wait.mask;
    switch (wait.function) {
    case 0: return true;
    case 1: return masked < wait.reference;
    case 2: return masked <= wait.reference;
    case 3: return masked == wait.reference;
    case 4: return masked != wait.reference;
    case 5: return masked >= wait.reference;
    case 6: return masked > wait.reference;
    default: return false;
    }
}

/// Every event in its order: each(const Event&, const std::uint8_t* body). False: the data ends in the middle of one.
template <typename Each>
bool ForEachEvent(const std::uint8_t* data, std::uint64_t size, Each&& each) {
    for (std::uint64_t at = 0; at < size;) {
        Event event;
        if (size - at < sizeof(event)) return false;
        std::memcpy(&event, data + at, sizeof(event));
        at += sizeof(event);
        if (size - at < Padded(event.bytes)) return false;
        each(event, data + at);
        at += Padded(event.bytes);
    }
    return true;
}

} // namespace RytyReplay
