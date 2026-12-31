// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-GT7-1155: a shader made for both eyes in one draw, with descriptor sets and with bindless (ryty_vr_eyes_patch.h). The
// modules are small ones by hand; what main reads is worked out word by word.

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "ryty_gpu/ryty_vr_eyes_patch.h"

namespace {

constexpr u32 Both = 1u << 30;
constexpr u64 Table = 0x0000'0123'FFFF'FF00ull; // the low word overflows with the right eye's distance

enum Id : u32 {
    Void = 1, FnType, U32, U64, F32, InU32, OutU32, InstanceVar, LayerOut, LayerIn, Flat, Main, Label, Lo, Hi, LoWide, HiWide, HiUp, Address, Block, PtrBlock,
    PtrWord, Zero, Thirty2, IndexA, IndexB, ReadA, ReadB, ValueA, ValueB, Number, TableLo, TableHi, WindowVar, Extra, Array, Reader, Bound = 64
};

struct Options {
    bool vertex = false, sets = false, own_layer = false; ///< own_layer: the pixel shader reads it itself
    bool words_again = false, pointer_copied = false, row_reader = false, calls_reader = false;
    u32 index = 40;
};

std::vector<u32> Module(const Options& o) {
    std::vector<u32> code{0x07230203, 0x00010600, 0, Bound, 0};
    const auto put = [&](u32 op, std::vector<u32> rest) {
        code.push_back(u32(rest.size() + 1) << 16 | op);
        code.insert(code.end(), rest.begin(), rest.end());
    };
    const auto text = [](std::vector<u32> first, const std::string& name) {
        std::vector<u32> words(name.size() / 4 + 1);
        std::memcpy(words.data(), name.data(), name.size());
        first.insert(first.end(), words.begin(), words.end());
        return first;
    };
    put(17, {1});
    put(14, {0, 1});
    std::vector<u32> entry = text({o.vertex ? 0u : 4u, Main}, "main");
    if (o.vertex) entry.push_back(InstanceVar), entry.push_back(LayerOut);
    if (o.own_layer) entry.push_back(LayerIn);
    put(15, entry);
    put(5, text({Flat}, o.sets ? "srt_flatbuf" : "flat_constants"));
    if (o.row_reader) put(5, text({Reader}, "read_const"));
    if (o.vertex) put(71, {InstanceVar, 11, 43}), put(71, {LayerOut, 11, 9});
    if (o.own_layer) put(71, {LayerIn, 11, 9});
    put(19, {Void});
    put(33, {FnType, Void});
    put(21, {U32, 32, 0});
    put(21, {U64, 64, 0});
    put(22, {F32, 32});
    put(32, {InU32, 1, U32});
    put(32, {OutU32, 3, U32});
    put(43, {U32, Zero, 0});
    put(43, {U32, Thirty2, 32});
    put(43, {U32, IndexA, 3});
    put(43, {U32, IndexB, o.index});
    put(29, {Array, U32});
    put(30, {Block, Array});
    put(32, {PtrBlock, o.sets ? 12u : 5349u, Block});
    put(32, {PtrWord, o.sets ? 12u : 5349u, U32});
    if (o.vertex) put(59, {InU32, InstanceVar, 1}), put(59, {OutU32, LayerOut, 3});
    if (o.own_layer) put(59, {InU32, LayerIn, 1});
    put(59, {InU32, TableLo, 1});
    put(59, {InU32, TableHi, 1});
    if (o.sets) put(59, {PtrBlock, Flat, 12});
    if (o.row_reader) put(54, {Void, Reader, 0, FnType}), put(248, {Extra + 20}), put(253, {}), put(56, {});
    put(54, {Void, Main, 0, FnType});
    put(248, {Label});
    if (!o.sets) {
        put(61, {U32, Lo, TableLo});
        put(61, {U32, Hi, TableHi});
        put(113, {U64, LoWide, Lo});
        put(113, {U64, HiWide, Hi});
        put(196, {U64, HiUp, HiWide, Thirty2});
        put(197, {U64, Address, LoWide, HiUp});
        put(120, {PtrBlock, Flat, Address});
    }
    if (o.calls_reader) put(57, {Void, Extra + 21, Reader});
    if (o.vertex) put(61, {U32, Number, InstanceVar});
    const auto read = [&](u32 pointer, u32 value, u32 index) {
        put(65, {PtrWord, pointer, Flat, Zero, index});
        if (o.sets) put(61, {U32, value, pointer});
        else put(61, {U32, value, pointer, 2, 4});
    };
    read(ReadA, ValueA, IndexA);
    if (o.words_again) put(113, {U64, Extra, Lo});
    if (o.pointer_copied) put(83, {PtrBlock, Extra, Flat});
    read(ReadB, ValueB, IndexB);
    put(253, {});
    put(56, {});
    return code;
}

struct Seen {
    std::map<u32, u64> reads; ///< a value read: from which byte behind the table's address, or of the set's buffer
    std::optional<u64> number; ///< what the shader takes for the instance's number
};
/// Runs main.
Seen RunCode(const std::vector<u32>& code, u32 instance, u32 layer) {
    std::map<u32, u64> value;
    std::map<u32, u32> built_in;
    Seen seen;
    u32 function = 0;
    std::map<u32, u32> bits;
    for (size_t at = 5; at < code.size(); at += code[at] >> 16) {
        const u32* const w = &code[at];
        const u32 op = w[0] & 0xffff;
        if (op == 71 && w[2] == 11) built_in[w[1]] = w[3];
        if (op == 21) bits[w[1]] = w[2];
        if (op == 43) value[w[2]] = w[3];
        if (op == 54) function = w[2];
        if (function != Main) continue;
        const auto cut = [&](u64 result) { value[w[2]] = bits[w[1]] == 32 ? u32(result) : result; };
        switch (op) {
        case 61:
            if (w[3] == TableLo) cut(u32(Table));
            else if (w[3] == TableHi) cut(Table >> 32);
            else if (built_in.contains(w[3])) cut(built_in[w[3]] == 43 ? instance : layer);
            else if (value.contains(w[3])) seen.reads[w[2]] = value[w[3]];
            break;
        case 65: value[w[2]] = (w[3] == Flat && value.contains(Flat) ? value[Flat] - Table : 0) + value.at(w[5]) * 4; break;
        case 83: cut(value.at(w[3])); break;
        case 113:
        case 120: value[w[2]] = value.at(w[3]); break;
        case 128: cut(value.at(w[3]) + value.at(w[4])); break;
        case 132: cut(value.at(w[3]) * value.at(w[4])); break;
        case 194: cut(value.at(w[3]) >> value.at(w[4])); break;
        case 196: cut(value.at(w[3]) << value.at(w[4])); break;
        case 197: cut(value.at(w[3]) | value.at(w[4])); break;
        case 199: cut(value.at(w[3]) & value.at(w[4])); break;
        default: break;
        }
    }
    if (value.contains(Number)) seen.number = value[Number];
    return seen;
}
u32 Patch(const Options& o, std::vector<u32>& out) {
    return Vulkan::RytyVr::EyesPatchCode(Module(o), out, !o.sets, Both);
}

TEST(EyesPatch, PixelsReadTheWordsOfTheirLayer) {
    for (const bool sets : {false, true}) {
        for (const bool own_layer : {false, true}) {
            std::vector<u32> out;
            ASSERT_EQ(Patch({.sets = sets, .own_layer = own_layer}, out), 48u);
            for (const u32 eye : {0u, 1u}) {
                const auto seen = RunCode(out, 0, eye);
                EXPECT_EQ(seen.reads.at(ValueA), (3 + 48 * eye) * 4) << sets << eye;
                EXPECT_EQ(seen.reads.at(ValueB), (40 + 48 * eye) * 4) << sets << eye;
            }
        }
    }
}

TEST(EyesPatch, BindlessPixelsNeverReadPastTheTwoEyes) {
    std::vector<u32> out;
    const u32 pitch = Patch({}, out);
    ASSERT_NE(pitch, 0u);
    for (u32 layer = 0; layer < 6; ++layer) EXPECT_LT(RunCode(out, 0, layer).reads.at(ValueB), 2u * pitch * 4) << layer; // a cube's sides
}

TEST(EyesPatch, VerticesKnowTheEyeFromTheInstance) {
    for (const bool sets : {false, true}) {
        std::vector<u32> out;
        ASSERT_EQ(Patch({.vertex = true, .sets = sets}, out), 48u);
        for (const u32 instance : {0u, 7u}) { // one eye: as it was
            const auto seen = RunCode(out, instance, 0);
            EXPECT_EQ(seen.reads.at(ValueB), 40u * 4);
            EXPECT_EQ(seen.number, instance);
        }
        for (u32 instance = 0; instance < 6; ++instance) { // both, three of the game's instances from its fifth on
            const auto seen = RunCode(out, (Both | 5 * 2) + instance, 0);
            const u32 eye = instance & 1;
            EXPECT_EQ(seen.reads.at(ValueA), (3 + 48 * eye) * 4) << sets << instance;
            EXPECT_EQ(seen.reads.at(ValueB), (40 + 48 * eye) * 4) << sets << instance;
            EXPECT_EQ(seen.number, 5 + instance / 2) << sets;
        }
    }
}

TEST(EyesPatch, LeavesAShaderThatReadsItsWordsAnotherWay) {
    std::vector<u32> out;
    EXPECT_EQ(Patch({.words_again = true}, out), 0u);     // through the row, too
    EXPECT_EQ(Patch({.pointer_copied = true}, out), 0u);
    EXPECT_EQ(Patch({.row_reader = true, .calls_reader = true}, out), 0u);
    EXPECT_NE(Patch({.row_reader = true}, out), 0u);      // there, but never called
    EXPECT_EQ(Patch({.index = 5000}, out), 0u);
    EXPECT_EQ(Vulkan::RytyVr::EyesPatchCode(Module({.sets = true}), out, true, Both), 0u); // no pointer
    EXPECT_EQ(Vulkan::RytyVr::EyesPatchCode(Module({}), out, false, Both), 0u);
}

TEST(EyesPatch, OnlyOneAddressIsChanged) {
    std::vector<u32> out;
    const auto before = Module({});
    ASSERT_NE(Patch({}, out), 0u);
    const auto chains = [](const std::vector<u32>& code) {
        std::vector<std::vector<u32>> all;
        for (size_t at = 5; at < code.size(); at += code[at] >> 16) {
            if ((code[at] & 0xffff) == 65) all.emplace_back(code.begin() + at, code.begin() + at + (code[at] >> 16));
        }
        return all;
    };
    EXPECT_EQ(chains(before), chains(out));
}

} // namespace
