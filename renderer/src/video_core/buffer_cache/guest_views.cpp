// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <windows.h>

#include "video_core/buffer_cache/guest_views.h"

namespace VideoCore {

VAddr GuestViewBase(VAddr address) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == 0) {
        return 0;
    }
    return reinterpret_cast<VAddr>(mbi.AllocationBase);
#else
    return 0;
#endif
}

VAddr GuestViewEnd(VAddr base, u64 max_size) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(base), &mbi, sizeof(mbi)) == 0) {
        return 0;
    }
    VAddr end = base;
    while (end - base <= max_size) {
        MEMORY_BASIC_INFORMATION run{};
        if (VirtualQuery(reinterpret_cast<void*>(end), &run, sizeof(run)) == 0 ||
            run.AllocationBase != mbi.AllocationBase || run.State != MEM_COMMIT) {
            break;
        }
        end += run.RegionSize;
    }
    return end;
#else
    return 0;
#endif
}

} // namespace VideoCore
