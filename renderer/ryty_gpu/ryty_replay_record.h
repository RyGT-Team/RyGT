// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522 (SHADGT_OFFLINE_RECORDER): one picture of the running game is recorded for ryty-replay. These are the places the
// renderer tells it from. Without the CMake option RYGT_REPLAY each of them is nothing. With it each is one call and no branch.

#pragma once

#ifdef RYGT_REPLAY

#include <filesystem>

#include "common/types.h"

namespace AmdGpu {
struct PM4CmdWaitRegMem;
}

namespace Vulkan::ReplayRecord {

bool Ask() noexcept; ///< the key: the window's thread, or ryty-replay's test. False: nothing will be recorded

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

/// Saves the game's memory (and the card's pictures) into the folder while everything stands still.
inline bool (*save_memory)(const std::filesystem::path& folder) = nullptr;

} // namespace Vulkan::ReplayRecord

#define RYTY_JOURNAL(...) ::Vulkan::ReplayRecord::__VA_ARGS__
#else
#define RYTY_JOURNAL(...) ((void)0)
#endif
