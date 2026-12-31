// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: how the renderer in the game asks the waiting `ryty-replay record` to save the game's memory. That program stops
// the game's process from outside, for nothing inside can: other threads of the game write while one is held.

#pragma once

#include <atomic>
#include <cstdint>

namespace RytyReplay {

constexpr wchar_t kShareName[] = L"Local\\ryty-offline-recorder";
constexpr std::uint32_t kShareVersion = 2;
constexpr std::uint32_t kNoMore = ~0u; ///< Share::number: the series is over, the files are closed

enum ShareState : std::uint32_t {
    Waiting,
    Asked,   ///< by the game: folder and process are set
    Copying, ///< the game is, or is about to be, stopped
    Done,
    Failed,
    GaveUp, ///< by the game, before the copying began: nothing is to be stopped any more
};

struct Share {
    std::uint32_t version;
    std::atomic<std::uint32_t> state;
    std::uint32_t process; ///< the game
    std::uint32_t helper;  ///< who copies: the game looks whether it still lives
    std::uint64_t bytes; ///< written
    std::uint32_t number; ///< 0: all of the memory; else of a series: the pages that differ from the save before
    wchar_t folder[1024];
};

} // namespace RytyReplay