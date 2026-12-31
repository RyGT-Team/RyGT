// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-GT7-924: the label table against the two maps it replaced, in random order.
#include <cstdio>
#include <map>
#include <random>
#include "video_core/renderer_vulkan/pending_labels.h"

int main() {
    std::mt19937 random{924};
    Vulkan::PendingLabels labels;
    std::map<VAddr, u32> counts; // as it was before
    std::map<VAddr, std::vector<u8>> values;
    u64 found = 0, wrong = 0, two = 0;
    for (u32 step = 0; step < 2'000'000; ++step) {
        const VAddr address = 0x1000 + (random() % 24) * 4 + (random() % 16 == 0 ? random() % 4 : 0);
        if (random() % 2) {
            constexpr u32 sizes[]{0, 4, 4, 4, 8, 8, 12, 3};
            std::vector<u8> value(sizes[random() % 8]);
            for (u8& byte : value) byte = u8(random());
            labels.Add(address, value);
            ++counts[address];
            if (value.empty()) values.erase(address); else values[address] = value;
        } else if (const auto it = counts.find(address); it != counts.end()) {
            const bool last = --it->second == 0;
            if (last) counts.erase(it), values.erase(address);
            wrong += labels.Done(address) != last;
        } else {
            wrong += labels.Done(address);
        }
        const VAddr asked = 0x1000 + (random() % 26) * 4;
        wrong += labels.Contains(address) != counts.contains(address);
        std::vector<u32> allowed; // where labels overlap, the hash map's order chose one of them
        for (const auto& [start, bytes] : values) {
            if (asked < start || asked + 4 > start + bytes.size()) continue;
            u32 value;
            std::memcpy(&value, bytes.data() + (asked - start), 4);
            allowed.push_back(value);
        }
        const auto got = labels.Dword(asked);
        wrong += got ? std::ranges::find(allowed, *got) == allowed.end() : !allowed.empty();
        found += got.has_value(), two += allowed.size() > 1;
    }
    std::printf("%llu found, %llu with more than one label, %llu wrong\n", (unsigned long long)found, (unsigned long long)two, (unsigned long long)wrong);
    return wrong != 0;
}
