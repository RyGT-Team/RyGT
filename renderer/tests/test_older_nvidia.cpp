// SPDX-FileCopyrightText: Copyright 2026 RyGT
// SPDX-License-Identifier: GPL-2.0-or-later
// FIX-SGT-552: shaders for a GPU that can't read one vertex's inputs in pixel shaders and has no
// 16-bit floats (NVIDIA before Turing). SHADGT_TEST_SPV_DIR=<folder> writes the modules out.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <spirv/unified1/spirv.hpp11>
#include "gcn/instructions.hpp"
#include "gcn/translator.hpp"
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

enum : u32 { P1 = 0, P2 = 1, Mov = 2 };
enum : u32 { P10 = 0, P20 = 1, P0 = 2 };
constexpr u32 Vintrp(u32 op, u32 vdst, u32 vsrc, u32 chan) {
    return 0x32u << 26 | vdst << 18 | op << 16 | chan << 8 | vsrc;
}

u32 Count(const std::vector<u32>& code, const std::function<bool(const u32*)>& wanted) {
    u32 n = 0;
    for (size_t at = 5; at < code.size() && (code[at] >> 16) != 0; at += code[at] >> 16) {
        n += wanted(&code[at]);
    }
    return n;
}
bool IsOp(const u32* w, spv::Op op) {
    return spv::Op(w[0] & 0xffff) == op;
}

struct Outcome {
    Info::Interpolation input;
    std::vector<u32> code;
    u32 Rounded() const { // SnapWholeInputsPass's RoundEven
        return Count(code, [](const u32* w) { return IsOp(w, spv::Op::OpExtInst) && w[4] == 2; });
    }
};

/// PS4 code of a pixel shader; `use` makes the output from the VGPRs. v0 and v1 hold i and j.
Outcome Translate(const std::vector<u32>& gcn, const std::function<IR::F32(IR::IREmitter&)>& use,
                  const char* name = nullptr, bool flat = false) {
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
    profile.snap_whole_inputs = true;
    RuntimeInfo runtime{};
    runtime.Initialize(HwStage::Fragment, SwStage::Fragment);
    runtime.hw.fs.addr_flags.persp_center_ena = 1;
    runtime.hw.fs.num_inputs = 1;
    runtime.hw.fs.inputs[0].is_flat = flat;
    runtime.hw.fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;

    std::vector<Gcn::GcnInst> program_code;
    Gcn::GcnDecodeContext decoder;
    Gcn::GcnCodeSlice slice(gcn.data(), gcn.data() + gcn.size());
    while (!slice.atEnd()) {
        program_code.push_back(decoder.decodeInstruction(slice));
    }
    Gcn::Translator translator(program.info, runtime, profile);
    translator.NoteInterpMovs(program_code);
    translator.EmitPrologue(block);
    for (const auto& inst : program_code) {
        translator.TranslateInstruction(inst);
    }
    IR::IREmitter ir{*block};
    ir.SetAttribute(Attribute::RenderTarget0, use(ir));
    ir.Epilogue();
    Optimization::SsaRewritePass(program);
    Optimization::ConstantPropagationPass(program.post_order_blocks);
    Optimization::DeadCodeEliminationPass(program);
    Optimization::SnapWholeInputsPass(program);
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

IR::F32 V(IR::IREmitter& ir, u32 reg) {
    return ir.GetVectorReg<IR::F32>(IR::VectorReg(reg));
}
} // namespace

TEST(OlderNvidia, AnInputAlsoReadRawStaysInterpolated) {
    const auto sum = [](IR::IREmitter& ir) { return IR::F32{ir.FPAdd(V(ir, 2), V(ir, 3))}; };
    // The raw read of another component after the interpolation, and before it.
    EXPECT_EQ(Translate({Vintrp(P1, 2, 0, 0), Vintrp(P2, 2, 1, 0), Vintrp(Mov, 3, P0, 1)}, sum,
                        "pascal_mixed.spv")
                  .input.primary,
              Qualifier::Smooth);
    EXPECT_EQ(Translate({Vintrp(Mov, 3, P0, 1), Vintrp(P1, 2, 0, 0), Vintrp(P2, 2, 1, 0)}, sum)
                  .input.primary,
              Qualifier::Smooth);
}

TEST(OlderNvidia, HandInterpolationIsSmooth) {
    // P0 + (P10 + P20), as a shader that has weights of its own begins.
    const auto sum = [](IR::IREmitter& ir) {
        return IR::F32{ir.FPAdd(V(ir, 2), IR::F32{ir.FPAdd(V(ir, 3), V(ir, 4))})};
    };
    EXPECT_EQ(
        Translate({Vintrp(Mov, 2, P0, 0), Vintrp(Mov, 3, P10, 0), Vintrp(Mov, 4, P20, 0)}, sum)
            .input.primary,
        Qualifier::Smooth);
}

TEST(OlderNvidia, AnInputOnlyReadRawIsFlat) {
    const auto raw = [](IR::IREmitter& ir) { return V(ir, 2); };
    EXPECT_EQ(Translate({Vintrp(Mov, 2, P0, 0)}, raw).input.primary, Qualifier::Flat);
    EXPECT_EQ(Translate({Vintrp(Mov, 2, P0, 0)}, raw, nullptr, true).input.primary,
              Qualifier::Flat);
}

TEST(OlderNvidia, WholeNumbersAreMadeWholeAgain) {
    const std::vector<u32> read{Vintrp(P1, 2, 0, 0), Vintrp(P2, 2, 1, 0)};
    const auto trunc = [](IR::IREmitter& ir) { return IR::F32{ir.FPTrunc(V(ir, 2))}; };
    EXPECT_EQ(Translate(read, trunc, "pascal_whole.spv").Rounded(), 1u);
    // An ordinary use costs nothing, and a flat input is exact already.
    EXPECT_EQ(Translate(read, [](IR::IREmitter& ir) { return V(ir, 2); }).Rounded(), 0u);
    EXPECT_EQ(Translate({Vintrp(Mov, 2, P0, 0)}, trunc).Rounded(), 0u);
}

TEST(OlderNvidia, NoSixteenBitFloats) {
    // Translated with Profile::support_float16 off.
    const std::vector<u64> code{
        VOP2(OpcodeVOP2::V_ADD_F16, VOperand8::V0, SOperand9::V0, VOperand8::V1).Get(),
        VOP3P(OpcodeVOP3P::V_MAD_MIXLO_F16, VOperand8::V0, SOperand9::V0, SOperand9::V1,
              SOperand9::V2)
            .Get(),
        VOP3P(OpcodeVOP3P::V_MAD_MIXHI_F16, VOperand8::V0, SOperand9::V0, SOperand9::V1,
              SOperand9::V2)
            .Get(),
        VOP3P(OpcodeVOP3P::V_PK_ADD_F16, VOperand8::V0, SOperand9::V0, SOperand9::V1).Get()};
    for (const u64 inst : code) {
        EXPECT_EQ(Count(TranslateToSpirv(inst),
                        [](const u32* w) {
                            return IsOp(w, spv::Op::OpCapability) &&
                                   spv::Capability(w[1]) == spv::Capability::Float16;
                        }),
                  0u);
    }
}
