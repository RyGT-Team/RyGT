// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include <tsl/robin_map.h>
#include "common/fast_hash.h"
#include "common/types.h"

namespace Vulkan {
/// PERF-GT7-924: the labels whose fences have not come back yet: how many of each, and the value of the newest one. A wait looks its
/// label up; it walked through all of them, and each had two heap blocks of its own. Not locked.
class PendingLabels {
public:
    /// One more fence of this label; no value: one that is not known yet.
    void Add(VAddr address, std::span<const u8> value) {
        Label& label = labels[address];
        ++label.count;
        const bool small = value.size() <= label.bytes.size() && (address & 3) == 0;
        label.size = small ? static_cast<u32>(value.size()) : 0;
        if (label.size != 0) std::memcpy(label.bytes.data(), value.data(), value.size());
        if (!small && !value.empty()) {
            odd[address].assign(value.begin(), value.end());
        } else if (!odd.empty()) {
            odd.erase(address);
        }
    }
    /// One of its fences came back. True: it was the last.
    bool Done(VAddr address) {
        const auto it = labels.find(address);
        if (it == labels.end() || --it.value().count != 0) return false;
        labels.erase(it);
        if (!odd.empty()) odd.erase(address);
        return true;
    }
    bool Contains(VAddr address) const {
        return labels.contains(address);
    }
    /// The dword that lies at this address once the labels have been written.
    std::optional<u32> Dword(VAddr address) const {
        for (const VAddr start : {address, address - sizeof(u32)}) {
            const auto it = labels.find(start);
            if (it != labels.end() && address + sizeof(u32) <= start + it->second.size) return Read(it->second.bytes.data() + (address - start));
        }
        for (const auto& [start, bytes] : odd) { // longer than 8 bytes or not on a dword: hardly ever one
            if (address >= start && address + sizeof(u32) <= start + bytes.size()) return Read(bytes.data() + (address - start));
        }
        return std::nullopt;
    }

private:
    struct Label {
        u32 count = 0;
        u32 size = 0;
        std::array<u8, 8> bytes{};
    };
    static u32 Read(const u8* at) {
        u32 value;
        std::memcpy(&value, at, sizeof(value));
        return value;
    }
    tsl::robin_map<VAddr, Label, Common::AddressHash> labels;
    std::unordered_map<VAddr, std::vector<u8>> odd;
};
} // namespace Vulkan
