// SPDX-FileCopyrightText: Copyright 2026 RyGT
// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-548: where the driver may join a multiply and an add. The switches are read once, so ctest
// runs this with them set too (joined_pixel_math_switched, tests/CMakeLists.txt).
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

/// The NoContraction marks of a shader that works out x * y + x and puts it in `out`.
u32 Marks(HwStage hw, SwStage sw, IR::Attribute in, IR::Attribute out) {
    Info info{};
    info.hw_stage = hw;
    info.sw_stage = sw;
    IR::Program program{info};
    Pools pools{};
    auto* const entry = pools.block_pool.Create(pools.inst_pool);
    program.blocks.push_back(entry);
    IR::IREmitter ir{*entry};
    ir.Prologue();
    const auto read = [&](u32 comp) {
        return hw == HwStage::Fragment
                   ? ir.GetAttribute(in, comp)
                   : IR::F32{ir.ConvertUToF(32, 32, ir.GetAttributeU32(in))};
    };
    const IR::F32 x = read(0), y = read(1);
    ir.SetAttribute(out, IR::F32{ir.FPAdd(ir.FPMul(x, y), x)});
    ir.Epilogue();
    program.syntax_list.emplace_back();
    program.syntax_list.back().type = IR::AbstractSyntaxNode::Type::Block;
    program.syntax_list.back().data.block = entry;
    program.syntax_list.emplace_back();
    program.syntax_list.back().type = IR::AbstractSyntaxNode::Type::Return;
    program.post_order_blocks = IR::PostOrder(entry);
    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.subgroup_size = 32;
    RuntimeInfo runtime{};
    runtime.Initialize(hw, sw);
    if (hw == HwStage::Fragment) {
        runtime.hw.fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;
    }
    Optimization::CollectShaderInfoPass(program, profile);
    Backend::Bindings bindings{};
    const auto code = Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    u32 marks = 0;
    for (size_t at = 5; at < code.size() && (code[at] >> 16) != 0; at += code[at] >> 16) {
        marks += spv::Op(code[at] & 0xffff) == spv::Op::OpDecorate &&
                 spv::Decoration(code[at + 2]) == spv::Decoration::NoContraction;
    }
    return marks;
}
} // namespace

TEST(JoinedPixelMath, OnlyPixelShadersThatWriteNoDepth) {
    const u32 exact = RelaxedFloat() ? 0 : 2;
    EXPECT_EQ(Marks(HwStage::Fragment, SwStage::Fragment, IR::Attribute::FragCoord, IR::Attribute::RenderTarget0),
              JoinedPixelMath() ? 0 : exact);
    EXPECT_EQ(Marks(HwStage::Fragment, SwStage::Fragment, IR::Attribute::FragCoord, IR::Attribute::Depth), exact);
    EXPECT_EQ(Marks(HwStage::Vertex, SwStage::Vertex, IR::Attribute::VertexId, IR::Attribute::Position0), exact);
}
