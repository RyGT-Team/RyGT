// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>

namespace Core::RytyMemory {

/// Protects [address, end) of mapped guest memory in pieces that each stay inside one of Ryty's
/// views: a protection cannot cross from a view to the next. `protect(start, bytes)` makes the
/// call and returns whether it worked. A piece ends at a multiple of its size, 16 KB at first
/// (Ryty's usual view).
/// PERF-SGT-382: with `larger_views` the piece doubles while the calls work and halves from the
/// first that fails, down to the views' size. A 5 MB texture over 2 MB views (the kept views of
/// GT7's streamed textures, PERF-RT-162) took 320 calls of 16 KB; it takes 10.
/// Returns how far it got: less than `end` when a 16 KB piece failed (not such a view).
template <typename Protect>
std::uint64_t ProtectInPieces(std::uint64_t address, std::uint64_t end, bool larger_views,
                              Protect&& protect) {
    constexpr std::uint64_t SmallestPiece = 0x4000;
    constexpr std::uint64_t LargestPiece = std::uint64_t{1} << 30;
    std::uint64_t piece = SmallestPiece;
    bool growing = larger_views;
    while (address < end) {
        const std::uint64_t piece_end = std::min(end, (address + piece) & ~(piece - 1));
        if (protect(address, piece_end - address)) {
            address = piece_end;
            if (growing && piece < LargestPiece) {
                piece <<= 1;
            }
            continue;
        }
        if (piece == SmallestPiece) {
            break;
        }
        piece >>= 1;
        growing = false;
    }
    return address;
}

} // namespace Core::RytyMemory
