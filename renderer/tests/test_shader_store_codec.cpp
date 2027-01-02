// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-441: the shader store's zstd frames, and the blobs written before them.

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <vector>
#include <gtest/gtest.h>

#include "video_core/shader_store_codec.h"
#include "video_core/shader_store_file.h"

namespace {
namespace Codec = Storage::Codec;
namespace fs = std::filesystem;

std::vector<std::uint32_t> Spirv(std::size_t words) {
    std::vector<std::uint32_t> spirv{0x07230203u, 0x00010600u, 0, 100, 0};
    for (std::size_t i = spirv.size(); i < words; ++i) spirv.push_back(std::uint32_t(i % 37) << 16 | 0x3d);
    return spirv;
}

std::vector<std::uint8_t> Meta() {
    std::vector<std::uint8_t> meta{0x13, 0, 0, 0}; // the version a raw .meta starts with
    for (int i = 0; i < 3000; ++i) meta.push_back(std::uint8_t(i * 7));
    return meta;
}

TEST(ShaderStoreCodec, RawBlobsAreReadAsTheyAre) {
    auto spirv = Spirv(4000);
    const auto before = spirv;
    EXPECT_FALSE(Codec::IsCompressed({reinterpret_cast<const std::uint8_t*>(spirv.data()), 4}));
    EXPECT_TRUE(Codec::Decode(spirv));
    EXPECT_EQ(spirv, before);
    auto meta = Meta();
    EXPECT_TRUE(Codec::Decode(meta));
    EXPECT_EQ(meta, Meta());
    std::vector<std::uint8_t> empty;
    EXPECT_TRUE(Codec::Decode(empty));
    EXPECT_TRUE(empty.empty());
}

TEST(ShaderStoreCodec, RoundTrip) {
    const auto spirv = Spirv(25000);
    const auto frame = Codec::Encode(spirv, 3);
    ASSERT_TRUE(Codec::IsCompressed(frame));
    EXPECT_LT(frame.size(), spirv.size() * 4 / 3);
    // A frame of an odd byte count still decodes to whole words.
    std::vector<std::uint8_t> bytes = frame;
    ASSERT_TRUE(Codec::Decode(bytes));
    ASSERT_EQ(bytes.size(), spirv.size() * 4);
    std::vector<std::uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), bytes.size());
    EXPECT_EQ(words, spirv);
}

TEST(ShaderStoreCodec, LevelZeroWritesRaw) {
    const auto meta = Meta();
    EXPECT_EQ(Codec::Encode(meta, 0), meta);
}

TEST(ShaderStoreCodec, ATornFrameIsRefused) {
    auto frame = Codec::Encode(Spirv(25000), 3);
    auto torn = std::vector<std::uint8_t>(frame.begin(), frame.begin() + frame.size() / 2);
    EXPECT_FALSE(Codec::Decode(torn));
    EXPECT_TRUE(torn.empty());
    auto longer = frame;
    longer.push_back(0);
    EXPECT_FALSE(Codec::Decode(longer));
    auto edited = frame;
    edited[edited.size() / 2] ^= 0xff;
    // An edited frame either fails or (without a checksum) must at least keep its size.
    if (Codec::Decode(edited)) EXPECT_EQ(edited.size(), 25000u * 4);
}

TEST(ShaderStoreCodec, AFrameWordsDontFitIsRefused) {
    std::vector<std::uint8_t> three{1, 2, 3};
    auto frame = Codec::Compress(three, 3);
    std::vector<std::uint32_t> words((frame.size() + 3) / 4);
    std::memcpy(words.data(), frame.data(), frame.size());
    // The padded tail makes it more than one frame: refused, never half a word.
    EXPECT_FALSE(Codec::Decode(words));
}

struct TempDir {
    fs::path path = fs::temp_directory_path() / ("shadgt-codec-" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    TempDir() { fs::remove_all(path); fs::create_directories(path); }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

void WriteFile(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out{path, std::ios::binary};
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

// PERF-SGT-306 compares by content: a blob stored again unchanged is only touched, whether it is on
// disk raw (an older build's) or as a frame of another level (the converter's).
TEST(ShaderStoreCodec, RefreshComparesWhatTheFileHolds) {
    TempDir dir;
    const auto spirv = Spirv(25000);
    const auto* data = spirv.data();
    const std::size_t size = spirv.size() * 4;
    const auto raw = dir.path / "raw.spv";
    WriteFile(raw, Codec::Encode(spirv, 0));
    EXPECT_TRUE(Storage::RefreshUnchangedBlob(raw, data, size));
    const auto framed = dir.path / "framed.spv";
    WriteFile(framed, Codec::Encode(spirv, 12));
    EXPECT_TRUE(Storage::RefreshUnchangedBlob(framed, data, size));
    auto other = spirv;
    other.back() ^= 1;
    EXPECT_FALSE(Storage::RefreshUnchangedBlob(framed, other.data(), size));
    const auto torn = dir.path / "torn.spv";
    auto frame = Codec::Encode(spirv, 3);
    frame.resize(frame.size() / 2);
    WriteFile(torn, frame);
    EXPECT_FALSE(Storage::RefreshUnchangedBlob(torn, data, size));
}

} // namespace

// PERF-SGT-608
TEST(ShaderStoreCodec, SpirvSortedAndBack) {
    namespace Codec = Storage::Codec;
    const auto op = [](std::uint32_t words, std::uint32_t code) { return words << 16 | code; };
    std::vector<std::uint32_t> spirv{0x07230203, 0x00010600, 0, 90, 0, op(2, 17), 1, op(4, 21), 5, 32, 0, op(4, 43), 5, 6, 0xfffffffe, op(4, 74), 80, 20, 7,
                                     op(5, 54), 2, 4, 0, 3, op(2, 248), 10};
    for (std::uint32_t i = 0; i < 400; ++i) spirv.insert(spirv.end(), {op(5, 128), 5, 20 + i, i ? 19 + i : 6, 6});
    spirv.insert(spirv.end(), {op(3, 62), 0xffffffff, 1, op(1, 253), op(1, 56)});
    const std::span<const std::uint8_t> bytes{reinterpret_cast<const std::uint8_t*>(spirv.data()), spirv.size() * 4};
    const auto sorted = Codec::SortSpirv(bytes);
    ASSERT_FALSE(sorted.empty());
    EXPECT_LT(sorted.size(), bytes.size() / 2);
    std::vector<std::uint8_t> back;
    ASSERT_TRUE(Codec::UnsortSpirv(sorted, back));
    EXPECT_TRUE(std::ranges::equal(back, bytes));

    auto stored = Codec::Encode(spirv, 3);
    std::vector<std::uint8_t> plain;
    ASSERT_TRUE(Codec::Decompress(stored, plain));
    EXPECT_TRUE(Codec::IsSorted(plain));
    ASSERT_TRUE(Codec::Decode(stored));
    EXPECT_TRUE(std::ranges::equal(stored, bytes));

    for (std::size_t cut = 0; cut < sorted.size(); cut += 7) { // torn anywhere
        EXPECT_FALSE(Codec::UnsortSpirv(std::span{sorted}.first(cut), back)) << cut;
    }
    for (std::size_t i = 0; i < sorted.size(); ++i) { // wrong anywhere: refused or other words, never read past its end
        auto wrong = sorted;
        wrong[i] ^= 0x5a;
        (void)Codec::UnsortSpirv(wrong, back);
    }
}

TEST(ShaderStoreCodec, OnlyWholeSpirvIsSorted) {
    namespace Codec = Storage::Codec;
    const auto sort = [](const std::vector<std::uint32_t>& words) { return Codec::SortSpirv({reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * 4}); };
    EXPECT_TRUE(sort({}).empty());
    EXPECT_TRUE(sort({1, 2, 3, 4, 5, 1u << 16 | 56}).empty()) << "a .meta";
    EXPECT_TRUE(sort({0x07230203, 0, 0, 9, 0, 3u << 16 | 62, 1}).empty()) << "cut short";
    EXPECT_TRUE(sort({0x07230203, 0, 0, 9, 0, 0}).empty());
    EXPECT_FALSE(sort({0x07230203, 0, 0, 9, 0, 1u << 16 | 56}).empty());
}
