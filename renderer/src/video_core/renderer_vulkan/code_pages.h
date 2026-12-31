// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include "common/types.h"

namespace Vulkan {

/// PERF-SGT-534: where the code lies that the seen draws' records go by (their programs, their fetch shaders), in pieces of 64 KB.
/// What else a record needs of guest memory is read again at each draw, so only an unmap of such a piece makes it worthless. A
/// piece once noted stays noted: at worst an unmap counts that need not. Any thread.
class CodePages {
public:
    static constexpr u32 PageBits = 16;
    static constexpr VAddr Limit = VAddr{1} << 40; ///< the guest's addresses are 40 bits; anything above counts as code

    void Note(VAddr from, u64 size) noexcept {
        if (from >= Limit || size == 0) return; // (Touches says yes there)
        const u64 last = (std::min(from + size, Limit) - 1) >> PageBits;
        for (u64 page = from >> PageBits; page <= last; ++page) {
            auto& word = bits[page / 64];
            const u64 bit = u64{1} << (page % 64);
            if ((word.load(std::memory_order_seq_cst) & bit) == 0) word.fetch_or(bit, std::memory_order_seq_cst);
        }
    }
    [[nodiscard]] bool Touches(VAddr from, u64 size) const noexcept {
        if (size == 0) return false;
        if (from >= Limit || size > Limit - from) return true;
        const u64 first = from >> PageBits, last = (from + size - 1) >> PageBits;
        for (u64 at = first / 64; at <= last / 64; ++at) {
            u64 mask = ~u64{0};
            if (at == first / 64) mask &= ~u64{0} << (first % 64);
            if (at == last / 64) mask &= ~u64{0} >> (63 - last % 64);
            if ((bits[at].load(std::memory_order_seq_cst) & mask) != 0) return true;
        }
        return false;
    }

private:
    std::array<std::atomic<u64>, (Limit >> PageBits) / 64> bits{}; ///< 2 MB, of which only the words with code are ever touched
};

} // namespace Vulkan