// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstdio>
#include "common/guest_read.h"

namespace Common {

thread_local GuestReadLog* t_guest_read_log = nullptr; // PERF-GT7-111

#ifdef SHADGT_DIAGNOSTICS
thread_local const char* t_guest_reads_forbidden = nullptr; // PERF-GTS-502

void NoteForbiddenGuestRead(const void* source, size_t size) {
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 20) {
        std::fprintf(stderr, "PERF-GTS-502: game memory read at %p+%#zx during %s\n", source, size,
                     t_guest_reads_forbidden);
    }
}
#endif

} // namespace Common
