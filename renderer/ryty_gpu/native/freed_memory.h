// SPDX-License-Identifier: GPL-2.0-or-later
// DIAG-SGT-586: what is freed too early? A test for GPU page faults on AMD cards (RyGT #289).
// SHADGT_FREED_HOLD_S=<s>: what the renderer frees once the GPU should be done with it stays that many seconds longer. When
// the faults stop with it, something is freed too early, and SHADGT_FREED_KINDS narrows it down.
// SHADGT_FREED_GARBAGE=1: meanwhile it is filled with garbage, so that a late read shows on any card: an address read from it
// leads nowhere, a colour is far too bright, a corner far away. Not the game's own memory: its views are other addresses of the
// very bytes the game goes on using.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

#include "common/logging/log.h"
#include "common/types.h"

namespace Native::FreedMemory {

enum Kind : u32 { GameMemory = 1, Pictures = 2, Buffers = 4 };
/// As an address no GPU has it mapped, as a float it is 865 million, and a byte fill makes it too.
inline constexpr u32 Garbage = 0x4e4e4e4e;

struct Settings {
    std::chrono::seconds hold{};
    bool garbage = false;
    u32 kinds = 0; ///< 0: off
    u64 most_bytes = 0;
};

inline const Settings& Get() {
    static const Settings settings = [] {
        const auto number = [](const char* name, u64 otherwise) {
            const char* const env = std::getenv(name);
            return env && *env ? u64(std::strtoull(env, nullptr, 10)) : otherwise;
        };
        Settings s;
        s.garbage = number("SHADGT_FREED_GARBAGE", 0) == 1;
        s.hold = std::chrono::seconds{std::min<u64>(number("SHADGT_FREED_HOLD_S", s.garbage ? 5 : 0), 60)};
        if (s.hold.count() == 0) {
            s.garbage = false;
            return s;
        }
        s.kinds = u32(number("SHADGT_FREED_KINDS", 7)) & 7;
        s.most_bytes = number("SHADGT_FREED_LIMIT_MB", 2048) << 20;
        LOG_WARNING(Render_Vulkan, "DIAG-SGT-586: freed memory stays {} s longer{}: game memory {}, pictures {}, buffers {}; {} MB at the most",
                    s.hold.count(), s.garbage ? ", filled with garbage" : "", (s.kinds & GameMemory) != 0, (s.kinds & Pictures) != 0,
                    (s.kinds & Buffers) != 0, s.most_bytes >> 20);
        return s;
    }();
    return settings;
}

inline bool Holds(Kind kind) {
    return (Get().kinds & kind) != 0;
}

struct Held {
    std::chrono::steady_clock::time_point since;
    u64 bytes;
    std::function<void()> free;
};
/// One for each kind: a kind's owners are freed on the threads that free them without the switch, too.
struct Shelf {
    std::mutex mutex;
    std::deque<Held> held;
    u64 bytes = 0, kept = 0, early = 0;
    std::chrono::steady_clock::time_point told{};
};
inline std::atomic<bool> closing{false};
inline Shelf& ShelfOf(Kind kind) {
    static auto* const shelves = new std::array<Shelf, 3>; // never destroyed: the workers outlive static objects
    return (*shelves)[kind == GameMemory ? 0 : kind == Pictures ? 1 : 2];
}

/// Frees it `hold` later, sooner only when more than the limit is held (told of in the log). `bytes`: what it costs to keep.
inline void Later(Kind kind, u64 bytes, std::function<void()> free) {
    if (closing.load(std::memory_order_acquire)) {
        free();
        return;
    }
    const auto& settings = Get();
    auto& shelf = ShelfOf(kind);
    const auto now = std::chrono::steady_clock::now();
    std::vector<std::function<void()>> due;
    {
        std::scoped_lock lock{shelf.mutex};
        shelf.held.push_back({now, bytes, std::move(free)});
        shelf.bytes += bytes;
        ++shelf.kept;
        while (!shelf.held.empty()) {
            auto& oldest = shelf.held.front();
            const bool over = shelf.bytes > settings.most_bytes;
            if (now - oldest.since < settings.hold) {
                if (!over) break;
                ++shelf.early;
            }
            shelf.bytes -= oldest.bytes;
            due.push_back(std::move(oldest.free));
            shelf.held.pop_front();
        }
        if (now - shelf.told >= std::chrono::seconds{10}) {
            shelf.told = now;
            LOG_INFO(Render_Vulkan, "DIAG-SGT-586: {}: {} kept so far, {} now ({} MB), {} freed sooner for the limit",
                     kind == GameMemory ? "game memory" : kind == Pictures ? "pictures" : "buffers", shelf.kept, shelf.held.size(),
                     shelf.bytes >> 20, shelf.early);
        }
    }
    for (auto& one : due) one();
}

/// Before the device goes: frees all that is held, and from then on at once.
inline void Close() {
    if (closing.exchange(true, std::memory_order_acq_rel) || Get().kinds == 0) return;
    for (const Kind kind : {GameMemory, Pictures, Buffers}) {
        std::deque<Held> held;
        {
            auto& shelf = ShelfOf(kind);
            std::scoped_lock lock{shelf.mutex};
            held.swap(shelf.held);
            shelf.bytes = 0;
        }
        for (auto& one : held) one.free();
    }
}

} // namespace Native::FreedMemory