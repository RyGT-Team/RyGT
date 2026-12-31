// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>
#include "common/types.h"

namespace Common {

#ifdef RYTY_GPU
} // namespace Common
namespace Core::RytyMemory {
bool GuardedCopy(void* dest, const void* source, size_t size);
/// FEAT-SGT-117: the guest arena (FIX-055's GuestRangeOf), first and past-the-end addresses.
std::pair<u64, u64> GuestArena();
}
namespace Common {
#endif

/// PERF-GT7-111 (TEST): the guest reads of one shader translation, in order: recorded for the
/// precompile manifest, or replayed when the translation is made again without the game.
struct GuestReadLog {
    struct Span {
        VAddr address;
        u32 size;
        u32 offset;
    };
    std::vector<Span> spans;
    std::vector<u8> bytes;
    bool replay = false;
    size_t next = 0;
    u32 misses = 0;
    void Append(VAddr address, const void* data, size_t size) {
        spans.push_back({address, static_cast<u32>(size), static_cast<u32>(bytes.size())});
        const auto* p = static_cast<const u8*>(data);
        bytes.insert(bytes.end(), p, p + size);
    }
    /// Replay: the next span if it is this read, else zeros (counted).
    void Take(VAddr address, void* dest, size_t size) {
        if (next < spans.size() && spans[next].address == address && spans[next].size == size) {
            std::memcpy(dest, bytes.data() + spans[next].offset, size);
            ++next;
            return;
        }
        std::memset(dest, 0, size);
        ++misses;
    }
};
extern thread_local GuestReadLog* t_guest_read_log;
inline constexpr VAddr FlatBufReadTag = ~VAddr{0}; ///< the SRT walker's output

#ifdef SHADGT_DIAGNOSTICS
/// PERF-GTS-502 (diagnostics): set while this thread must not read the game's memory (the second
/// half of a shader translation, on a worker); such a read is written to stderr (20 at most).
extern thread_local const char* t_guest_reads_forbidden;
void NoteForbiddenGuestRead(const void* source, size_t size);
class ForbidGuestReads {
public:
    explicit ForbidGuestReads(const char* what) : previous{t_guest_reads_forbidden} {
        t_guest_reads_forbidden = what;
    }
    ~ForbidGuestReads() {
        t_guest_reads_forbidden = previous;
    }
    ForbidGuestReads(const ForbidGuestReads&) = delete;
    ForbidGuestReads& operator=(const ForbidGuestReads&) = delete;

private:
    const char* previous;
};
#endif

inline void CopyGuestRaw(void* dest, const void* source, size_t size);

/// Copies guest memory; recorded or replayed where the thread has a log of its reads.
inline void CopyGuest(void* dest, const void* source, size_t size) {
#ifdef SHADGT_DIAGNOSTICS
    if (t_guest_reads_forbidden) [[unlikely]] {
        NoteForbiddenGuestRead(source, size);
    }
#endif
    if (GuestReadLog* log = t_guest_read_log) [[unlikely]] {
        if (log->replay) {
            log->Take(reinterpret_cast<VAddr>(source), dest, size);
        } else {
            CopyGuestRaw(dest, source, size);
            log->Append(reinterpret_cast<VAddr>(source), dest, size);
        }
        return;
    }
    CopyGuestRaw(dest, source, size);
}

inline void CopyGuestRaw(void* dest, const void* source, size_t size) {
#ifdef RYTY_GPU
    // FIX-058: a garbage descriptor can point at memory that is not mapped (GT Sport's
    // tessellation constants on the race summary); such a copy reads zeros instead of faulting.
    if (!Core::RytyMemory::GuardedCopy(dest, source, size)) {
        std::memset(dest, 0, size);
    }
#else
    std::memcpy(dest, source, size);
#endif
}

} // namespace Common
