// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-374: the bytes a fence or a label writes, held in place.
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "video_core/amdgpu/label_bytes.h"

namespace {

std::vector<u8> Bytes(const AmdGpu::LabelBytes& bytes) {
    return {bytes.begin(), bytes.end()};
}

TEST(LabelBytes, AFenceValueIsHeldInPlace) {
    const std::uint64_t qword = 0x1122334455667788ull;
    std::uint8_t raw[8];
    std::memcpy(raw, &qword, sizeof(raw));
    const auto four = AmdGpu::ToLabelBytes(std::span<const u8>{raw, 4});
    const auto eight = AmdGpu::ToLabelBytes(raw);
    EXPECT_EQ(Bytes(four), std::vector<u8>(raw, raw + 4));
    EXPECT_EQ(Bytes(eight), std::vector<u8>(raw, raw + 8));
    EXPECT_TRUE(four.is_inline());
    EXPECT_TRUE(eight.is_inline());
}

TEST(LabelBytes, LongerLabelsAndNoneKeepTheirBytes) {
    std::vector<u8> data(40);
    for (size_t i = 0; i < data.size(); ++i) data[i] = u8(i * 7);
    const auto long_label = AmdGpu::ToLabelBytes(data);
    EXPECT_EQ(Bytes(long_label), data);
    EXPECT_TRUE(AmdGpu::ToLabelBytes({}).empty());
}

TEST(LabelBytes, AssigningReplacesWhatWasThere) {
    AmdGpu::LabelBytes bytes = AmdGpu::ToLabelBytes(std::vector<u8>(20, 9));
    const std::vector<u8> fence{1, 2, 3, 4};
    AmdGpu::AssignLabelBytes(bytes, fence);
    EXPECT_EQ(Bytes(bytes), fence);
    AmdGpu::AssignLabelBytes(bytes, {});
    EXPECT_TRUE(bytes.empty());
}

TEST(LabelBytes, ReadsAsASpan) {
    const auto bytes = AmdGpu::ToLabelBytes(std::vector<u8>{5, 6, 7, 8});
    const std::span<const u8> view = bytes;
    std::uint32_t value;
    std::memcpy(&value, view.data(), sizeof(value));
    EXPECT_EQ(value, 0x08070605u);
}

} // namespace
