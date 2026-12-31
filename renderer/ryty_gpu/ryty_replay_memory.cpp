// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: the game's side of saving its memory (ryty_replay_share.h).

#include <chrono>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <string>
#include <thread>

#include "common/logging/log.h"
#include "ryty_gpu/ryty_replay_record.h"
#include "ryty_gpu/ryty_replay_share.h"

#include <windows.h>

namespace Vulkan::ReplayRecord {
namespace {

using Clock = std::chrono::steady_clock;

bool SaveMemory(const std::filesystem::path& folder, std::uint32_t number) {
    const HANDLE file = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, RytyReplay::kShareName);
    auto* const share = file ? static_cast<RytyReplay::Share*>(MapViewOfFile(file, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RytyReplay::Share))) : nullptr;
    const auto close = [&] {
        if (share) UnmapViewOfFile(share);
        if (file) CloseHandle(file);
    };
    const std::wstring name = folder.wstring();
    std::uint32_t free = RytyReplay::Waiting;
    if (!share || share->version != RytyReplay::kShareVersion || name.size() >= std::size(share->folder) ||
        !share->state.compare_exchange_strong(free, RytyReplay::GaveUp)) { // (GaveUp: taken, and not to be acted on yet)
        LOG_ERROR(Render, "DIAG-SGT-522: `ryty-replay record` is not waiting{}: the memory is not saved", share ? " (it is busy or another version)" : "");
        close();
        return false;
    }
    std::wmemcpy(share->folder, name.c_str(), name.size() + 1);
    share->process = GetCurrentProcessId();
    share->bytes = 0;
    share->number = number;
    const HANDLE helper = OpenProcess(SYNCHRONIZE, FALSE, share->helper);
    share->state = RytyReplay::Asked;
    // Real time goes on while the process stands: the state is looked at before the clock.
    const auto from = Clock::now();
    bool saved = false;
    while (true) {
        std::uint32_t state = share->state;
        if (state == RytyReplay::Done || state == RytyReplay::Failed) {
            saved = state == RytyReplay::Done;
            break;
        }
        const auto passed = Clock::now() - from;
        if (state == RytyReplay::Asked && passed > std::chrono::seconds{2} && share->state.compare_exchange_strong(state, RytyReplay::GaveUp)) break;
        // If it has died, Windows lets the game go on.
        if (passed > std::chrono::seconds{60} || (helper && WaitForSingleObject(helper, 0) == WAIT_OBJECT_0)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - from).count();
    if (number == 0 || !saved) LOG_WARNING(Render, "DIAG-SGT-522: memory {}: {} MB in {:.1f} s", saved ? "saved" : "NOT saved", share->bytes >> 20, seconds);
    share->state = RytyReplay::Waiting;
    if (helper) CloseHandle(helper);
    close();
    return saved;
}

[[maybe_unused]] const bool installed = (save_memory = &SaveMemory, true);

} // namespace
} // namespace Vulkan::ReplayRecord