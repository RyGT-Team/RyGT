// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Whether guest memory may be read, asked of Windows once and remembered (in the job walk's file
// until PERF-SGT-593).

#include <algorithm>
#include <atomic>
#include <memory>
#include <span>
#include <windows.h>

#include "ryty_gpu/native/memory_range_runs.h"
#include "ryty_gpu/native/readable_memory.h"

namespace Native {

namespace {
// NAT-147: 64 KiB granules of the low 1 TiB known to be readable (committed, not no-access),
// so the recorder's checks don't call VirtualQuery per draw (with many pages protected one by
// one for write tracking, VirtualQuery walked them one region at a time: a quarter of the
// recorder's time). Only "readable" is remembered; mapping/protection notifications forget it.
constexpr u32 GranuleBits = 16;
constexpr u64 Granules = (u64{1} << 40) >> GranuleBits;
std::atomic<u64> readable_bits[Granules / 64];
std::atomic<u64> readable_generation{1};
struct ReadableRegion {
    u64 begin{}, end{}, generation{};
};
thread_local ReadableRegion recent_readable_region;

bool RangeKnownReadable(u64 address, u64 size) {
    const auto& recent = recent_readable_region;
    return recent.generation == readable_generation.load(std::memory_order_acquire) &&
           address >= recent.begin && address <= recent.end && size <= recent.end - address;
}

bool GranuleKnown(u64 granule) {
    return granule < Granules &&
           (readable_bits[granule / 64].load(std::memory_order_relaxed) >> (granule % 64)) & 1;
}

// VirtualQuery can scan a large mapped view even when asked about a few bytes.
// Keep all complete granules established by that answer, within a bounded window,
// instead of repeating the same region query for each 64 KiB granule. Partial
// granules are never promoted; ForgetReadable still clears every changed granule.
void RememberReadableRegion(const MEMORY_BASIC_INFORMATION& info, const u8* queried,
                            u64 generation) {
    constexpr u64 GranuleSize = u64{1} << GranuleBits;
    constexpr u64 MaxRememberedGranules = (16ull << 20) >> GranuleBits;
    const u64 base = reinterpret_cast<u64>(info.BaseAddress);
    const u64 end = base + info.RegionSize;
    const u64 recent_begin = std::max(base, reinterpret_cast<u64>(queried));
    recent_readable_region = {recent_begin, recent_begin + std::min<u64>(end - recent_begin, 16ull << 20),
                              generation};
    const u64 first = std::max((base + GranuleSize - 1) >> GranuleBits,
                              reinterpret_cast<u64>(queried) >> GranuleBits);
    const u64 last = std::min({end >> GranuleBits, Granules,
                              first + MaxRememberedGranules});
    for (u64 granule = first; granule < last;) {
        const u64 word = granule / 64;
        const u64 stop = std::min(last, (word + 1) * 64);
        const u32 lo = static_cast<u32>(granule % 64);
        const u32 hi = static_cast<u32>(stop - word * 64);
        const u64 mask = (~u64{0} << lo) & (~u64{0} >> (64 - hi));
        readable_bits[word].fetch_or(mask, std::memory_order_relaxed);
        granule = stop;
    }
}

bool QueryReadable(const u8* p, const u8* end) {
    while (p < end) {
        const u64 generation = readable_generation.load(std::memory_order_acquire);
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(p, &info, sizeof(info)) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            return false;
        }
        RememberReadableRegion(info, p, generation);
        p = static_cast<const u8*>(info.BaseAddress) + info.RegionSize;
    }
    return true;
}

// Whether the whole granule is readable (checked once, then remembered).
bool GranuleReadable(u64 granule) {
    if (GranuleKnown(granule)) {
        return true;
    }
    if (granule >= Granules) {
        return false;
    }
    const auto* begin = reinterpret_cast<const u8*>(granule << GranuleBits);
    if (!QueryReadable(begin, begin + (u64{1} << GranuleBits))) {
        return false;
    }
    readable_bits[granule / 64].fetch_or(u64{1} << (granule % 64), std::memory_order_relaxed);
    return true;
}
} // namespace

void ForgetReadable(u64 address, u64 size) {
    if (size == 0) {
        return;
    }
    readable_generation.fetch_add(1, std::memory_order_acq_rel);
    constexpr u64 AddressLimit = Granules << GranuleBits;
    if (address >= AddressLimit) return;
    const u64 end = size >= AddressLimit - address ? Granules
        : ((address + size - 1) >> GranuleBits) + 1;
    VisitBitWords(address >> GranuleBits, end, [](u64 word, u64 mask) {
        readable_bits[word].fetch_and(~mask, std::memory_order_relaxed);
    });
}

u64 ReadablePrefix(const void* address, u64 size) {
    if (size == 0 || RangeKnownReadable(reinterpret_cast<u64>(address), size)) {
        return size;
    }
    {
        // NAT-147: whole readable granules first.
        const u64 begin = reinterpret_cast<u64>(address);
        u64 granule = begin >> GranuleBits;
        const u64 last = (begin + std::max<u64>(size, 1) - 1) >> GranuleBits;
        while (granule <= last && GranuleReadable(granule)) {
            ++granule;
        }
        if (granule > last) {
            return size;
        }
    }
    const u8* const start = static_cast<const u8*>(address);
    const u8* p = start;
    const u8* const end = start + size;
    while (p < end) {
        const u64 generation = readable_generation.load(std::memory_order_acquire);
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(p, &info, sizeof(info)) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            break;
        }
        RememberReadableRegion(info, p, generation);
        p = static_cast<const u8*>(info.BaseAddress) + info.RegionSize;
    }
    return static_cast<u64>(std::min(p, end) - start);
}

bool Readable(const void* address, size_t size) {
    // FIX-SGT-029: a range that wraps past the top of the address space is never readable. The
    // granule walk below took such a range as readable (its last granule came out below its
    // first): LogFailedWalk read the words before a bad stop pointer (0xa) at 0xff..fa and
    // crashed GT7 with prepared draws on.
    if (size != 0 && reinterpret_cast<u64>(address) > ~u64{0} - (size - 1)) {
        return false;
    }
    if (size == 0 || RangeKnownReadable(reinterpret_cast<u64>(address), size)) {
        return true;
    }
    {
        // NAT-147: every granule of the range known readable (or found readable now).
        const u64 begin = reinterpret_cast<u64>(address);
        const u64 last = (begin + std::max<u64>(size, 1) - 1) >> GranuleBits;
        bool all = true;
        for (u64 granule = begin >> GranuleBits; granule <= last; ++granule) {
            if (!GranuleReadable(granule)) {
                all = false;
                break;
            }
        }
        if (all) {
            return true;
        }
    }
    // The range may span several regions (separate mappings, or pages protected differently).
    const u8* p = static_cast<const u8*>(address);
    const u8* const end = p + size;
    while (p < end) {
        const u64 generation = readable_generation.load(std::memory_order_acquire);
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(p, &info, sizeof(info)) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            return false;
        }
        RememberReadableRegion(info, p, generation);
        p = static_cast<const u8*>(info.BaseAddress) + info.RegionSize;
    }
    return true;
}

} // namespace Native
