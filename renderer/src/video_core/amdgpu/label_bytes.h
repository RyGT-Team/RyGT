// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "common/small_vector.h"
#include "common/types.h"

namespace AmdGpu {

/// PERF-SGT-374: the bytes a fence or a WRITE_DATA label writes to guest memory. A fence writes 4
/// or 8 and most labels as few: held in place, they need no allocation per fence.
using LabelBytes = SmallVector<u8, 8>;

inline void AssignLabelBytes(LabelBytes& out, std::span<const u8> bytes) {
    out.clear();
    out.insert(out.end(), bytes.data(), bytes.data() + bytes.size());
}

inline LabelBytes ToLabelBytes(std::span<const u8> bytes) {
    LabelBytes out;
    AssignLabelBytes(out, bytes);
    return out;
}

} // namespace AmdGpu
