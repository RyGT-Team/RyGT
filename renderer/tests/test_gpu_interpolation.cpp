// SPDX-FileCopyrightText: Copyright 2026 RyGT
// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-547: which pixel inputs interpolated by hand go back to the GPU. SHADGT_TEST_SPV_DIR=<folder>
// writes the modules out for spirv-val.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <spirv/unified1/spirv.hpp11>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/translate/translate.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/post_order.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"

namespace {
using namespace Shader;
using IR::Attribute;

struct Outcome {
    Info::Interpolation input;
    std::vector<u32> code;
    u32 count(spv::Decoration what) const {
        u32 n = 0;
        for (size_t at = 5; at < code.size() && (code[at] >> 16) != 0; at += code[at] >> 16) {
            n += spv::Op(code[at] & 0xffff) == spv::Op::OpDecorate &&
                 spv::Decoration(code[at + 2]) == what;
        }
        return n;
    }
    bool ByHand() const {
        return input.primary == Qualifier::PerVertex && count(spv::Decoration::PerVertexKHR) == 1;
    }
    bool ByGpu(Qualifier primary = Qualifier::Smooth,
               Qualifier auxiliary = Qualifier::None) const {
        return input.primary == primary && input.auxiliary == auxiliary &&
               count(spv::Decoration::PerVertexKHR) == 0;
    }
};

/// As V_INTERP_P1/P2 are translated.
IR::F32 ByHand(IR::IREmitter& ir, u32 comp, Attribute place) {
    const auto p = [&](u32 vertex) { return ir.GetAttribute(Attribute::Param0, comp, vertex); };
    const IR::F32 half{
        ir.FPFma(ir.FPSub(p(1), p(0)), ir.GetAttribute(place, 0), p(0))};
    return IR::F32{ir.FPFma(ir.FPSub(p(2), p(0)), ir.GetAttribute(place, 1), half)};
}

/// A pixel shader that puts out what `body` makes of its first input.
Outcome Translate(const std::function<IR::F32(IR::IREmitter&)>& body, const char* name = nullptr,
                  u8 mrtz_mask = 0) {
    Info info{};
    info.hw_stage = HwStage::Fragment;
    info.sw_stage = SwStage::Fragment;
    info.fs_interpolation[0].primary = Qualifier::PerVertex; // as V_INTERP_P2 sets it
    IR::Program program{info};
    Pools pools{};
    auto* const entry = pools.block_pool.Create(pools.inst_pool);
    program.blocks.push_back(entry);
    IR::IREmitter ir{*entry};
    ir.Prologue();
    ir.SetAttribute(Attribute::RenderTarget0, body(ir));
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
    profile.supports_fragment_shader_barycentric = true;
    profile.needs_manual_interpolation = true;
    profile.gpu_interpolation = true;
    RuntimeInfo runtime{};
    runtime.Initialize(HwStage::Fragment, SwStage::Fragment);
    runtime.hw.fs.num_inputs = 1;
    runtime.hw.fs.mrtz_mask = mrtz_mask;
    runtime.hw.fs.addr_flags.persp_sample_ena = 1; // brings the capability for Sample inputs
    runtime.hw.fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;

    Optimization::DeadCodeEliminationPass(program);
    Optimization::GpuInterpolationPass(program, runtime);
    Optimization::CollectShaderInfoPass(program, profile);
    Backend::Bindings bindings{};
    Outcome out{info.fs_interpolation[0],
                Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings)};
    if (const char* dir = std::getenv("SHADGT_TEST_SPV_DIR"); dir && name) {
        std::ofstream file{std::filesystem::path(dir) / name, std::ios::binary};
        file.write(reinterpret_cast<const char*>(out.code.data()),
                   std::streamsize(out.code.size() * 4));
        EXPECT_TRUE(file.good());
    }
    return out;
}
} // namespace

TEST(GpuInterpolation, OrdinaryInputsGoToTheGpu) {
    EXPECT_TRUE(Translate([](auto& ir) { return ByHand(ir, 0, Attribute::BaryCoordSmooth); },
                    "interp_smooth.spv")
                    .ByGpu());
    EXPECT_TRUE(Translate([](auto& ir) { return ByHand(ir, 0, Attribute::BaryCoordSmoothCentroid); },
                    "interp_centroid.spv")
                    .ByGpu(Qualifier::Smooth, Qualifier::Centroid));
    EXPECT_TRUE(Translate([](auto& ir) { return ByHand(ir, 0, Attribute::BaryCoordNoPersp); },
                    "interp_nopersp.spv")
                    .ByGpu(Qualifier::NoPerspective));
}

TEST(GpuInterpolation, SeveralComponentsShareAPlace) {
    EXPECT_TRUE(Translate([](auto& ir) {
                    return IR::F32{ir.FPMul(ByHand(ir, 0, Attribute::BaryCoordSmooth),
                                            ByHand(ir, 2, Attribute::BaryCoordSmooth))};
                }).ByGpu());
}

TEST(GpuInterpolation, SampleInputsGoToTheGpu) {
    const auto body = [](IR::IREmitter& ir) { return ByHand(ir, 0, Attribute::BaryCoordSmoothSample); };
    const auto sample = Translate(body, "interp_sample.spv");
    EXPECT_TRUE(sample.ByGpu(Qualifier::Smooth, Qualifier::Sample));
    EXPECT_EQ(sample.count(spv::Decoration::Sample), 1u);
    // Once per pixel it is read at the centre, as by hand (NEO-GT7-005).
    const auto pixel = Translate(body, "interp_sample_pixel_rate.spv", HwFragmentRuntimeInfo::MrtzPixelRate);
    EXPECT_TRUE(pixel.ByGpu(Qualifier::Smooth, Qualifier::Sample));
    EXPECT_EQ(pixel.count(spv::Decoration::Sample), 0u);
}

TEST(GpuInterpolation, TheGamesSamplePositionsStayByHand) {
    // Only the pass: the emitter wants the table's push data.
    Info info{};
    info.hw_stage = HwStage::Fragment;
    info.sw_stage = SwStage::Fragment;
    info.fs_interpolation[0].primary = Qualifier::PerVertex;
    IR::Program program{info};
    Pools pools{};
    auto* const block = pools.block_pool.Create(pools.inst_pool);
    program.blocks.push_back(block);
    program.post_order_blocks = {block};
    IR::IREmitter ir{*block};
    ir.SetAttribute(Attribute::RenderTarget0, ByHand(ir, 0, Attribute::BaryCoordSmoothSample));
    RuntimeInfo runtime{};
    runtime.Initialize(HwStage::Fragment, SwStage::Fragment);
    runtime.hw.fs.mrtz_mask = HwFragmentRuntimeInfo::MrtzSampleTable;
    Optimization::GpuInterpolationPass(program, runtime);
    EXPECT_EQ(info.fs_interpolation[0].primary, Qualifier::PerVertex);
    runtime.hw.fs.mrtz_mask = 0;
    Optimization::GpuInterpolationPass(program, runtime);
    EXPECT_EQ(info.fs_interpolation[0].primary, Qualifier::Smooth);
}
TEST(GpuInterpolation, TwoPlacesStayByHand) {
    EXPECT_TRUE(Translate([](auto& ir) {
                    return IR::F32{ir.FPAdd(ByHand(ir, 0, Attribute::BaryCoordSmooth),
                                            ByHand(ir, 1, Attribute::BaryCoordSmoothCentroid))};
                }, "interp_two_places.spv").ByHand());
}

TEST(GpuInterpolation, AVertexReadOnItsOwnStaysByHand) {
    EXPECT_TRUE(Translate([](auto& ir) {
                    return IR::F32{ir.FPAdd(ByHand(ir, 0, Attribute::BaryCoordSmooth),
                                            ir.GetAttribute(Attribute::Param0, 1, 0))};
                }).ByHand());
}

TEST(GpuInterpolation, OtherWeightsStayByHand) {
    EXPECT_TRUE(Translate([](auto& ir) {
                    const auto p = [&](u32 v) { return ir.GetAttribute(Attribute::Param0, 0, v); };
                    const auto i = ir.GetAttribute(Attribute::BaryCoordSmooth, 0);
                    const auto moved = ir.FPAdd(ir.GetAttribute(Attribute::BaryCoordSmooth, 1),
                                                ir.Imm32(0.25f));
                    return IR::F32{ir.FPFma(ir.FPSub(p(2), p(0)), moved,
                                            ir.FPFma(ir.FPSub(p(1), p(0)), i, p(0)))};
                }).ByHand());
}

TEST(GpuInterpolation, WholeNumbersStayByHand) {
    const auto with = [](auto use) {
        return Translate([=](IR::IREmitter& ir) {
                   return IR::F32{use(ir, ByHand(ir, 0, Attribute::BaryCoordSmooth))};
               })
            .ByHand();
    };
    EXPECT_TRUE(with([](auto& ir, IR::F32 v) { return ir.FPFloor(v); }));
    EXPECT_TRUE(with([](auto& ir, IR::F32 v) { return ir.FPTrunc(v); }));
    EXPECT_TRUE(with([](auto& ir, IR::F32 v) { return ir.FPFract(v); }));
    EXPECT_TRUE(with([](auto& ir, IR::F32 v) {
        return ir.template BitCast<IR::F32>(IR::U32{ir.ConvertFToU(32, v)});
    }));
    EXPECT_TRUE(with([](auto& ir, IR::F32 v) { // scaled and moved first
        return ir.FPFloor(ir.FPAdd(ir.FPMul(v, ir.Imm32(255.0f)), ir.Imm32(0.5f)));
    }));
    EXPECT_TRUE(with([](auto& ir, IR::F32 v) {
        return ir.Select(ir.FPEqual(v, ir.Imm32(1.0f)), v, ir.Imm32(0.0f));
    }));
    EXPECT_TRUE(with([](auto& ir, IR::F32 v) { // v == 1 in other words
        return ir.Select(ir.FPEqual(ir.FPAdd(v, ir.Imm32(-1.0f)), ir.Imm32(0.0f)), v,
                         ir.Imm32(0.0f));
    }));
    EXPECT_TRUE(with([](auto& ir, IR::F32 v) { // its bits
        return ir.template BitCast<IR::F32>(
            IR::U32{ir.BitwiseAnd(ir.template BitCast<IR::U32>(v), ir.Imm32(0xffu))});
    }));
}

TEST(GpuInterpolation, ComparedWithZeroGoesToTheGpu) {
    EXPECT_TRUE(Translate([](auto& ir) { // a legacy multiply
                    const IR::F32 v = ByHand(ir, 0, Attribute::BaryCoordSmooth);
                    const IR::F32 zero = ir.Imm32(0.0f);
                    return IR::F32{
                        ir.Select(ir.FPEqual(v, zero), zero, ir.FPMul(v, ir.Imm32(3.0f)))};
                }).ByGpu());
}

namespace {
enum : u32 { P1 = 0, P2 = 1, Mov = 2 };
/// The instruction word of V_INTERP_P1/P2/MOV_F32.
constexpr u32 Vintrp(u32 op, u32 vdst, u32 vsrc, u32 chan) {
    return 0x32u << 26 | vdst << 18 | op << 16 | chan << 8 | vsrc;
}

/// PS4 code, translated as on NVIDIA. v0 and v1 hold i and j; puts out `result`.
Info::Interpolation TranslateGcn(const std::vector<u32>& code, u32 result) {
    Info info{};
    info.hw_stage = HwStage::Fragment;
    info.sw_stage = SwStage::Fragment;
    IR::Program program{info};
    Pools pools{};
    auto* const block = pools.block_pool.Create(pools.inst_pool);
    program.blocks.push_back(block);
    program.syntax_list.emplace_back();
    program.syntax_list.back().type = IR::AbstractSyntaxNode::Type::Block;
    program.syntax_list.back().data.block = block;
    program.syntax_list.emplace_back();
    program.syntax_list.back().type = IR::AbstractSyntaxNode::Type::Return;
    program.post_order_blocks = IR::PostOrder(block);

    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.supports_fragment_shader_barycentric = true;
    profile.needs_manual_interpolation = true;
    profile.gpu_interpolation = true;
    RuntimeInfo runtime{};
    runtime.Initialize(HwStage::Fragment, SwStage::Fragment);
    runtime.hw.fs.addr_flags.persp_center_ena = 1;
    runtime.hw.fs.num_inputs = 1;
    runtime.hw.fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;

    Gcn::Translator translator(program.info, runtime, profile);
    translator.EmitPrologue(block);
    Gcn::GcnDecodeContext decoder;
    Gcn::GcnCodeSlice slice(code.data(), code.data() + code.size());
    while (!slice.atEnd()) {
        translator.TranslateInstruction(decoder.decodeInstruction(slice));
    }
    IR::IREmitter ir{*block};
    ir.SetAttribute(Attribute::RenderTarget0, ir.GetVectorReg<IR::F32>(IR::VectorReg(result)));
    ir.Epilogue();
    Optimization::SsaRewritePass(program);
    Optimization::ConstantPropagationPass(program.post_order_blocks);
    Optimization::DeadCodeEliminationPass(program);
    Optimization::GpuInterpolationPass(program, runtime);
    Optimization::CollectShaderInfoPass(program, profile);
    return info.fs_interpolation[0];
}
} // namespace

TEST(GpuInterpolation, FromPs4Code) {
    EXPECT_EQ(TranslateGcn({Vintrp(P1, 2, 0, 1), Vintrp(P2, 2, 1, 1)}, 2).primary,
              Qualifier::Smooth);
    // The last read may write over i.
    EXPECT_EQ(TranslateGcn({Vintrp(P1, 0, 0, 1), Vintrp(P2, 0, 1, 1)}, 0).primary,
              Qualifier::Smooth);
    // j is another number by the time it is used: v_mov_b32 v1, 0.5
    EXPECT_EQ(TranslateGcn({Vintrp(P1, 2, 0, 1), 0x7e0202f0, Vintrp(P2, 2, 1, 1)}, 2).primary,
              Qualifier::PerVertex);
    EXPECT_EQ(TranslateGcn({Vintrp(Mov, 2, 2, 1)}, 2).primary, Qualifier::PerVertex);
}
