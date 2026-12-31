// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#ifdef RYGT_FETCH_AB
#include <atomic>
#endif

namespace Common {
// PERF-GT7-920: _mm_prefetch(at, _MM_HINT_T0) with clang-cl and the headers of MSVC became PREFETCHT2: there the hint is 1, and clang
// reads 1 as T2. _m_prefetchw became a prefetch for reading, as x86-64-v3 has no PREFETCHW (now -mprfchw). No header decides it here.
#ifdef RYGT_FETCH_AB // the test build, whole: both ways by turns, without a branch
alignas(64) inline constinit std::atomic<std::uintptr_t> fetch_near{~std::uintptr_t{0}}; // 0: as before
alignas(64) inline constinit char fetch_nothing[64]{};
inline const void* FetchNear(const void* at) noexcept {
    const std::uintptr_t on = fetch_near.load(std::memory_order_relaxed);
    return reinterpret_cast<const void*>((reinterpret_cast<std::uintptr_t>(at) & on) | (reinterpret_cast<std::uintptr_t>(&fetch_nothing) & ~on));
}
#endif
/// Asks for the line at this address, to be read soon. Any address will do.
inline void FetchRead(const void* at) noexcept {
#ifdef RYGT_FETCH_AB
    __builtin_prefetch(at, 0, 1);
    at = FetchNear(at);
#endif
    __builtin_prefetch(at, 0, 3);
}
/// The same for a line to be written: it is taken from the other processors at once.
inline void FetchWrite(const void* at) noexcept {
#ifdef RYGT_FETCH_AB
    __builtin_prefetch(at, 0, 3);
    at = FetchNear(at);
#endif
    __builtin_prefetch(at, 1, 3);
}
} // namespace Common
