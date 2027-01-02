// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-546: constants read four words at once. The modules' structure is checked here; SHADGT_TEST_SPV_DIR=<folder> writes
// them out for spirv-val.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <gtest/gtest.h>
#include <spirv/unified1/spirv.hpp11>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/bindless_rows.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/post_order.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/wide_constants.h"

namespace {
using namespace Shader;
using Node = IR::AbstractSyntaxNode;

struct Switch {
    Switch(const char* name_, const char* value) : name{name_} {
        Set(value);
    }
    ~Switch() {
        Set("");
    }
    void Set(const char* value) {
#ifdef _WIN32
        _putenv_s(name, value);
#else
        *value ? setenv(name, value, 1) : unsetenv(name);
#endif
    }
    const char* name;
};

/// These tests and test_bindless_reads.cpp count the reads of a shader as they are emitted, before PERF-SGT-606 and 610 make functions
/// of them. Every test of this program gets that form, unless SHADGT_SMALL_SPIRV is given.
const bool g_as_emitted = [] {
    if (std::getenv("SHADGT_SMALL_SPIRV") != nullptr) return false;
#ifdef _WIN32
    return _putenv_s("SHADGT_SMALL_SPIRV", "0") == 0;
#else
    return setenv("SHADGT_SMALL_SPIRV", "0", 1) == 0;
#endif
}();

/// Loads by address (they name an alignment) and from the heap's buffers, of one word and of four.
struct Loads {
    u32 address = 0, address_wide = 0, heap = 0, heap_wide = 0;
    u32 phis_wide = 0, selections = 0;
    u32 aligned_wide = 0; ///< of address_wide: those that say 16 bytes
};

Loads Count(const std::vector<u32>& code) {
    Loads loads;
    std::set<u32> words, rows, buffers, chains;
    for (size_t at = 5; at < code.size();) {
        const u32 length = code[at] >> 16;
        if (length == 0 || at + length > code.size()) {
            ADD_FAILURE() << "broken module";
            return loads;
        }
        switch (spv::Op(code[at] & 0xffff)) {
        case spv::Op::OpTypeInt:
            if (code[at + 2] == 32 && code[at + 3] == 0) words.insert(code[at + 1]);
            break;
        case spv::Op::OpTypeVector:
            if (words.contains(code[at + 2]) && code[at + 3] == 4) rows.insert(code[at + 1]);
            break;
        case spv::Op::OpVariable:
            if (spv::StorageClass(code[at + 3]) == spv::StorageClass::StorageBuffer) buffers.insert(code[at + 2]);
            break;
        case spv::Op::OpAccessChain:
            if (buffers.contains(code[at + 3])) chains.insert(code[at + 2]);
            break;
        case spv::Op::OpLoad: {
            const bool wide = rows.contains(code[at + 1]);
            if (length > 4) {
                ++(wide ? loads.address_wide : loads.address);
                loads.aligned_wide += wide && code[at + 5] == 16;
            } else if (chains.contains(code[at + 3])) {
                ++(wide ? loads.heap_wide : loads.heap);
            }
            break;
        }
        case spv::Op::OpPhi:
            loads.phis_wide += rows.contains(code[at + 1]);
            break;
        case spv::Op::OpSelectionMerge:
            ++loads.selections;
            break;
        default:
            break;
        }
        at += length;
    }
    return loads;
}

/// User data: words 4 to 7 (a whole row), 17 (one), 40 to 42 (three of a row), 60 to 63 of 62 (past the end).
/// A buffer: 8 to 11 and place + 4 to 7 (whole), 13 (one), place + 16 to 19 with a store in between.
std::vector<u32> Emit() {
    Info info{};
    info.hw_stage = HwStage::Compute;
    info.sw_stage = SwStage::Compute;
    info.srt_info.flattened_bufsize_dw = 62;
    info.flattened_ud_buf.resize(62);
    const auto types = IR::Type::U32 | IR::Type::F32;
    info.buffers.push_back({.used_types = types | BufferResource::NoDirectFlag, .buffer_type = BufferType::Guest});
    info.buffers.push_back({.used_types = types, .buffer_type = BufferType::Guest, .is_written = true});
    IR::Program program{info};
    Pools pools{};
    auto* const entry = pools.block_pool.Create(pools.inst_pool);
    program.blocks.push_back(entry);
    IR::IREmitter ir{*entry};
    ir.Prologue();
    const IR::U32 place = ir.GetAttributeU32(IR::Attribute::WorkgroupId, 0);
    const IR::BufferInstInfo flags{};
    IR::U32 sum = ir.Imm32(0u);
    const auto take = [&](const IR::U32& value) { sum = IR::U32{ir.IAdd(sum, value)}; };
    const auto user = [&](u32 word) {
        const IR::U32 read = ir.ReadConst(ir.CompositeConstruct(ir.Imm32(0u), ir.Imm32(0u)), ir.Imm32(0u));
        read.Inst()->SetFlags<u32>(word);
        take(read);
    };
    for (const u32 word : {4u, 5u, 6u, 7u, 17u, 40u, 41u, 42u, 60u, 61u}) user(word);
    for (const u32 word : {8u, 9u, 10u, 11u, 13u}) take(ir.ReadConstBuffer(ir.Imm32(0u), ir.Imm32(word), flags));
    const auto from = [&](u32 word) { take(ir.ReadConstBuffer(ir.Imm32(0u), IR::U32{ir.IAdd(place, ir.Imm32(word))}, flags)); };
    for (const u32 word : {7u, 4u, 5u, 6u}) from(word); // (in any order)
    for (const u32 word : {16u, 17u}) from(word);
    ir.StoreBufferU32(1, ir.Imm32(1u), place, sum, flags);
    for (const u32 word : {18u, 19u}) from(word);
    ir.StoreBufferU32(1, ir.Imm32(1u), IR::U32{ir.IAdd(place, ir.Imm32(1u))}, sum, flags);
    ir.Epilogue();
    program.syntax_list.emplace_back();
    program.syntax_list.back().type = Node::Type::Block;
    program.syntax_list.back().data.block = entry;
    program.syntax_list.emplace_back();
    program.syntax_list.back().type = Node::Type::Return;
    program.post_order_blocks = IR::PostOrder(entry);

    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.subgroup_size = 32;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    profile.bindless = true;
    RuntimeInfo runtime{};
    runtime.Initialize(HwStage::Compute, SwStage::Compute);
    runtime.hw.cs.workgroup_size = {8, 8, 1};
    Optimization::CollectShaderInfoPass(program, profile);
    Backend::Bindings bindings{};
    return Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

void Save(const std::vector<u32>& code, const char* name) {
    if (const char* dir = std::getenv("SHADGT_TEST_SPV_DIR")) {
        std::ofstream file{std::filesystem::path(dir) / name, std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()), std::streamsize(code.size() * 4));
        ASSERT_TRUE(file);
    }
}
} // namespace

TEST(WideConstants, OffByDefault) {
    EXPECT_EQ(WideConstants(), 0u);
    const auto loads = Count(Emit());
    EXPECT_EQ(loads.address, 10u);
    EXPECT_EQ(loads.heap, 13u);
    EXPECT_EQ(loads.address_wide + loads.heap_wide + loads.phis_wide + loads.selections, 0u);
}

TEST(WideConstants, UserDataInWholeRows) {
    const Switch on{"SHADGT_WIDE_CONSTANTS", "1"};
    const auto code = Emit();
    Save(code, "wide_user_data.spv");
    const auto loads = Count(code);
    EXPECT_EQ(loads.address_wide, 1u); // words 4 to 7
    EXPECT_EQ(loads.aligned_wide, 1u);
    EXPECT_EQ(loads.address, 6u);
    EXPECT_EQ(loads.heap, 13u);
    EXPECT_EQ(loads.selections, 0u); // nothing to check
}

TEST(WideConstants, UserDataInPartsOfRows) {
    const Switch on{"SHADGT_WIDE_CONSTANTS", "1"};
    const Switch least{"SHADGT_WIDE_CONSTANTS_LEAST", "2"};
    const auto loads = Count(Emit());
    EXPECT_EQ(loads.address_wide, 2u); // 4 to 7, 40 to 42; not 60 and 61: the row ends past the data
    EXPECT_EQ(loads.address, 3u);
}

TEST(WideConstants, BuffersBehindOneCheckForFour) {
    const Switch on{"SHADGT_WIDE_CONSTANTS", "2"};
    const auto code = Emit();
    Save(code, "wide_buffers.spv");
    const auto loads = Count(code);
    EXPECT_EQ(loads.heap_wide, 2u);  // 8 to 11, place + 4 to 7; not the four with a store between
    EXPECT_EQ(loads.selections, 2u);
    EXPECT_EQ(loads.phis_wide, 2u);
    EXPECT_EQ(loads.heap, 13u);      // the eight of them one by one where the check fails, and the other five
    EXPECT_EQ(loads.address, 10u);
    EXPECT_EQ(loads.address_wide, 0u);
}

TEST(WideConstants, Both) {
    const Switch on{"SHADGT_WIDE_CONSTANTS", "3"};
    const auto code = Emit();
    Save(code, "wide_both.spv");
    const auto loads = Count(code);
    EXPECT_EQ(loads.address_wide, 1u);
    EXPECT_EQ(loads.heap_wide, 2u);
}