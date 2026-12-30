// SPDX-FileCopyrightText: Copyright 2026 RyGT
// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-SGT-539, 540: the round limit of pixel shader loops and the range checks of shared memory. The
// modules' structure is checked here; SHADGT_TEST_SPV_DIR=<folder> writes them out for spirv-val.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <fmt/format.h>
#include <gtest/gtest.h>
#include <spirv/unified1/spirv.hpp11>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/post_order.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"

namespace {
using namespace Shader;
using Node = IR::AbstractSyntaxNode;

/// A switch for the length of a test; empty: not set.
struct Switch {
    explicit Switch(const char* name_, const char* value) : name{name_} {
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

struct Module {
    u32 variables = 0;             ///< of the function
    u32 less_than = 0;             ///< unsigned comparisons
    u32 phis = 0;
    std::set<u32> loop_headers;    ///< blocks with a loop merge
    std::multiset<u32> stores;     ///< blocks with stores to a function variable
    std::multiset<u32> shared;     ///< blocks with loads or stores of shared memory
    std::set<u32> conditional;     ///< first targets of selections
    std::set<u32> constants;       ///< 32-bit constants' values
};

Module Read(const std::vector<u32>& code) {
    Module m;
    std::set<u32> locals, shared_pointers, shared_variables;
    u32 block = 0;
    for (size_t at = 5; at < code.size();) {
        const u32 words = code[at] >> 16;
        if (words == 0 || at + words > code.size()) {
            ADD_FAILURE() << "broken module";
            return m;
        }
        switch (spv::Op(code[at] & 0xffff)) {
        case spv::Op::OpLabel:
            block = code[at + 1];
            break;
        case spv::Op::OpVariable:
            if (spv::StorageClass(code[at + 3]) == spv::StorageClass::Function) {
                ++m.variables;
                locals.insert(code[at + 2]);
            } else if (spv::StorageClass(code[at + 3]) == spv::StorageClass::Workgroup) {
                shared_variables.insert(code[at + 2]);
            }
            break;
        case spv::Op::OpAccessChain:
            if (shared_variables.contains(code[at + 3])) shared_pointers.insert(code[at + 2]);
            break;
        case spv::Op::OpStore:
            if (locals.contains(code[at + 1])) m.stores.insert(block);
            if (shared_pointers.contains(code[at + 1])) m.shared.insert(block);
            break;
        case spv::Op::OpLoad:
            if (shared_pointers.contains(code[at + 3])) m.shared.insert(block);
            break;
        case spv::Op::OpLoopMerge:
            m.loop_headers.insert(block);
            break;
        case spv::Op::OpBranchConditional:
            m.conditional.insert(code[at + 2]);
            break;
        case spv::Op::OpULessThan:
            ++m.less_than;
            break;
        case spv::Op::OpPhi:
            ++m.phis;
            break;
        case spv::Op::OpConstant:
            if (words == 4) m.constants.insert(code[at + 3]);
            break;
        default:
            break;
        }
        at += words;
    }
    return m;
}

void Save(const std::vector<u32>& code, const char* name) {
    if (const char* dir = std::getenv("SHADGT_TEST_SPV_DIR")) {
        std::ofstream file{std::filesystem::path(dir) / name, std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()), std::streamsize(code.size() * 4));
        ASSERT_TRUE(file);
    }
}

std::vector<u32> Finish(IR::Program& program, HwStage hw, SwStage sw) {
    program.post_order_blocks = IR::PostOrder(program.blocks.front());
    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.subgroup_size = 32;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    profile.supports_workgroup_explicit_memory_layout = true;
    RuntimeInfo runtime{};
    runtime.Initialize(hw, sw);
    if (hw == HwStage::Compute) {
        runtime.hw.cs.workgroup_size = {8, 8, 1};
        runtime.hw.cs.shared_memory_size = 1000;
    } else {
        runtime.hw.fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;
    }
    Optimization::CollectShaderInfoPass(program, profile);
    Backend::Bindings bindings{};
    return Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

/// A loop in a loop. Each counts up to a pixel's position, and is left by a break or at its end.
std::vector<u32> EmitLoops(HwStage hw, SwStage sw) {
    Info info{};
    info.hw_stage = hw;
    info.sw_stage = sw;
    IR::Program program{info};
    Pools pools{};
    const auto make = [&] {
        auto* const block = pools.block_pool.Create(pools.inst_pool);
        program.blocks.push_back(block);
        return block;
    };
    auto *const entry = make(), *const outer = make(), *const outer_body = make(), *const inner = make(),
              *const inner_body = make(), *const inner_skip = make(), *const inner_next = make(),
              *const outer_rest = make(), *const outer_next = make(), *const exit = make();
    entry->AddBranch(outer);
    outer->AddBranch(outer_body);
    outer_body->AddBranch(inner);
    inner->AddBranch(inner_body);
    inner_body->AddBranch(outer_rest);
    inner_body->AddBranch(inner_skip);
    inner_skip->AddBranch(inner_next);
    inner_next->AddBranch(inner);
    inner_next->AddBranch(outer_rest);
    outer_rest->AddBranch(outer_next);
    outer_next->AddBranch(outer);
    outer_next->AddBranch(exit);
    const auto phi = [](IR::Block* block) -> IR::Inst& {
        IR::Inst& inst = *block->PrependNewInst(block->begin(), IR::Opcode::Phi);
        inst.SetFlags(IR::Type::U32);
        return inst;
    };
    IR::IREmitter a{*entry};
    a.Prologue();
    const IR::U32 place = hw == HwStage::Compute
                              ? a.GetAttributeU32(IR::Attribute::WorkgroupId, 0)
                              : a.BitCast<IR::U32>(a.GetAttribute(IR::Attribute::FragCoord, 0));
    IR::Inst& i = phi(outer);
    IR::Inst& j = phi(inner);
    IR::IREmitter b{*inner_body};
    const IR::U1 leave = b.IEqual(IR::U32{&j}, place);
    IR::IREmitter c{*inner_next};
    const IR::U32 next_j{c.IAdd(IR::U32{&j}, c.Imm32(1u))};
    const IR::U1 inner_again = c.INotEqual(next_j, IR::U32{&i});
    IR::IREmitter d{*outer_next};
    const IR::U32 next_i{d.IAdd(IR::U32{&i}, d.Imm32(3u))};
    const IR::U1 outer_again = d.INotEqual(next_i, place);
    i.AddPhiOperand(entry, a.Imm32(0u));
    i.AddPhiOperand(outer_next, next_i);
    j.AddPhiOperand(outer_body, a.Imm32(0u));
    j.AddPhiOperand(inner_next, next_j);
    IR::IREmitter e{*exit};
    if (hw == HwStage::Fragment) {
        e.SetAttribute(IR::Attribute::RenderTarget0, e.BitCast<IR::F32>(next_i));
    }
    e.Epilogue();

    const auto node = [&](Node::Type type) -> Node& {
        program.syntax_list.emplace_back();
        program.syntax_list.back().type = type;
        return program.syntax_list.back();
    };
    const auto block = [&](IR::Block* what) { node(Node::Type::Block).data.block = what; };
    block(entry);
    block(outer);
    node(Node::Type::Loop).data.loop = {outer_body, outer_next, exit};
    block(outer_body);
    block(inner);
    node(Node::Type::Loop).data.loop = {inner_body, inner_next, outer_rest};
    block(inner_body);
    node(Node::Type::Break).data.break_node = {leave, outer_rest, inner_skip};
    block(inner_skip);
    block(inner_next);
    node(Node::Type::Repeat).data.repeat = {inner_again, inner, outer_rest};
    block(outer_rest);
    block(outer_next);
    node(Node::Type::Repeat).data.repeat = {outer_again, outer, exit};
    block(exit);
    node(Node::Type::Return);
    return Finish(program, hw, sw);
}

/// Shared memory read and written at a place the shader works out, `bits` wide.
std::vector<u32> EmitShared(int bits) {
    Info info{};
    info.hw_stage = HwStage::Compute;
    info.sw_stage = SwStage::Compute;
    IR::Program program{info};
    Pools pools{};
    auto* const entry = pools.block_pool.Create(pools.inst_pool);
    program.blocks.push_back(entry);
    IR::IREmitter ir{*entry};
    ir.Prologue();
    const IR::U32 place = ir.GetAttributeU32(IR::Attribute::WorkgroupId, 0);
    const IR::Value value = ir.LoadShared(bits, false, place);
    ir.WriteShared(bits, value, IR::U32{ir.IAdd(place, ir.Imm32(64u))});
    ir.Epilogue();
    program.syntax_list.emplace_back();
    program.syntax_list.back().type = Node::Type::Block;
    program.syntax_list.back().data.block = entry;
    program.syntax_list.emplace_back();
    program.syntax_list.back().type = Node::Type::Return;
    return Finish(program, HwStage::Compute, SwStage::Compute);
}
} // namespace

TEST(ShaderGuards, OnByDefault) {
    EXPECT_EQ(LoopCap(), 4096u);
    EXPECT_TRUE(SharedRangeChecks());
    EXPECT_EQ(Read(EmitLoops(HwStage::Fragment, SwStage::Fragment)).variables, 2u);
    EXPECT_EQ(Read(EmitShared(32)).less_than, 2u);
}

TEST(ShaderGuards, ZeroTurnsThemOff) {
    const Switch cap{"SHADGT_LOOP_CAP", "0"};
    const Switch checks{"SHADGT_SHARED_RANGE_CHECKS", "0"};
    EXPECT_EQ(LoopCap(), 0u);
    EXPECT_FALSE(SharedRangeChecks());
    const auto loops = Read(EmitLoops(HwStage::Fragment, SwStage::Fragment));
    EXPECT_EQ(loops.loop_headers.size(), 2u);
    EXPECT_EQ(loops.variables, 0u);
    EXPECT_EQ(loops.less_than, 0u);
    const auto shared = Read(EmitShared(32));
    EXPECT_EQ(shared.shared.size(), 2u);
    EXPECT_EQ(shared.less_than, 0u);
}

TEST(ShaderGuards, PixelShaderLoopsCountTheirRounds) {
    const Switch cap{"SHADGT_LOOP_CAP", "4096"};
    const auto code = EmitLoops(HwStage::Fragment, SwStage::Fragment);
    Save(code, "loop_cap_fragment.spv");
    const auto m = Read(code);
    EXPECT_EQ(m.loop_headers.size(), 2u);
    EXPECT_EQ(m.variables, 2u);     // a count for each loop
    EXPECT_EQ(m.less_than, 2u);     // compared where the loop repeats
    EXPECT_EQ(m.stores.size(), 3u); // there, and at the break
    EXPECT_TRUE(m.constants.contains(4096u));
    for (const u32 header : m.loop_headers) {
        // A header runs every round: a count set back in one would never reach the limit.
        EXPECT_FALSE(m.stores.contains(header));
    }
}

TEST(ShaderGuards, OtherStagesLoopAsBefore) {
    const Switch cap{"SHADGT_LOOP_CAP", "4096"};
    const auto m = Read(EmitLoops(HwStage::Compute, SwStage::Compute));
    EXPECT_EQ(m.loop_headers.size(), 2u);
    EXPECT_EQ(m.variables, 0u);
}

TEST(ShaderGuards, SharedMemoryIsReachedOnlyInRange) {
    const Switch checks{"SHADGT_SHARED_RANGE_CHECKS", "1"};
    for (const int bits : {16, 32, 64}) {
        const auto code = EmitShared(bits);
        Save(code, fmt::format("shared_range_{}.spv", bits).c_str());
        const auto m = Read(code);
        EXPECT_EQ(m.shared.size(), 2u) << bits;
        for (const u32 block : m.shared) {
            EXPECT_TRUE(m.conditional.contains(block)) << bits;
        }
        EXPECT_EQ(m.less_than, 2u) << bits;
        EXPECT_EQ(m.phis, 1u) << bits; // the value read, or zero
        EXPECT_TRUE(m.constants.contains(8000u / u32(bits))) << bits; // elements in 1000 bytes
    }
}
