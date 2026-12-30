// SPDX-FileCopyrightText: Copyright 2026 RyGT
// SPDX-License-Identifier: GPL-2.0-or-later
// FIX-SGT-554: AMD-307's position copies stay within the stages' limits, and the pixel shader reads
// them where they are. SHADGT_TEST_SPV_DIR=<folder> writes the modules out.
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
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
using IR::Attribute;

struct Interface {
    std::set<u32> locations; ///< of the variables of the storage class asked for
    u32 builtins{};
};

Interface Read(const std::vector<u32>& code, spv::StorageClass wanted) {
    std::map<u32, u32> location;
    std::set<u32> builtin, variables;
    for (size_t at = 5; at < code.size() && (code[at] >> 16) != 0; at += code[at] >> 16) {
        const auto op = spv::Op(code[at] & 0xffff);
        if (op == spv::Op::OpDecorate &&
            spv::Decoration(code[at + 2]) == spv::Decoration::Location) {
            location[code[at + 1]] = code[at + 3];
        } else if (op == spv::Op::OpDecorate &&
                   spv::Decoration(code[at + 2]) == spv::Decoration::BuiltIn) {
            builtin.insert(code[at + 1]);
        } else if (op == spv::Op::OpVariable && spv::StorageClass(code[at + 3]) == wanted) {
            variables.insert(code[at + 2]);
        }
    }
    Interface out;
    for (const u32 id : variables) {
        if (location.contains(id))
            out.locations.insert(location[id]);
        out.builtins += builtin.contains(id);
    }
    return out;
}

std::vector<u32> Emit(HwStage hw, SwStage sw, const char* name,
                      const std::function<void(Info&, RuntimeInfo&)>& setup,
                      const std::function<void(IR::IREmitter&)>& body) {
    Info info{};
    info.hw_stage = hw;
    info.sw_stage = sw;
    IR::Program program{info};
    Pools pools{};
    auto* const entry = pools.block_pool.Create(pools.inst_pool);
    program.blocks.push_back(entry);
    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.subgroup_size = 64;
    profile.supports_amd_shader_explicit_vertex_parameter = true;
    profile.vertex_order_check = true;
    RuntimeInfo runtime{};
    runtime.Initialize(hw, sw);
    setup(info, runtime);
    IR::IREmitter ir{*entry};
    ir.Prologue();
    body(ir);
    ir.Epilogue();
    program.syntax_list.emplace_back();
    program.syntax_list.back().type = IR::AbstractSyntaxNode::Type::Block;
    program.syntax_list.back().data.block = entry;
    program.syntax_list.emplace_back();
    program.syntax_list.back().type = IR::AbstractSyntaxNode::Type::Return;
    program.post_order_blocks = IR::PostOrder(entry);
    Optimization::CollectShaderInfoPass(program, profile);
    Backend::Bindings bindings{};
    auto code = Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    if (const char* dir = std::getenv("SHADGT_TEST_SPV_DIR")) {
        std::ofstream file{std::filesystem::path(dir) / name, std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()), std::streamsize(code.size() * 4));
        EXPECT_TRUE(file.good());
    }
    return code;
}

/// The stage that feeds the rasterizer, with `params` outputs of its own.
std::vector<u32> Last(SwStage sw, u32 params) {
    const bool geometry = sw == SwStage::Geometry;
    return Emit(
        geometry ? HwStage::Geometry : HwStage::Vertex, sw,
        geometry ? "order_gs.spv" : "order_tes.spv",
        [&](Info& info, RuntimeInfo& runtime) {
            if (!geometry)
                return;
            info.gs_copy_data.num_attrs = params;
            runtime.hw.gs.in_primitive = AmdGpu::PrimitiveType::PointList;
            runtime.hw.gs.out_primitive[0] = AmdGpu::GsOutputPrimitiveType::TriangleStrip;
            runtime.hw.gs.output_vertices = 40;
            runtime.hw.gs.num_invocations = 1;
            runtime.hw.gs.in_vertex_data_size = 4;
        },
        [&](IR::IREmitter& ir) {
            for (u32 i = 0; i < 4; ++i)
                ir.SetAttribute(Attribute::Position0, ir.Imm32(1.0f), i);
            for (u32 p = 0; !geometry && p < params; ++p) {
                for (u32 i = 0; i < 4; ++i)
                    ir.SetAttribute(Attribute::Param0 + p, ir.Imm32(1.0f), i);
            }
        });
}
constexpr u32 Limit = 128; // max*OutputComponents and maxFragmentInputComponents on AMD
} // namespace

TEST(OrderCheckSlots, OutputsStayWithinTheLimit) {
    for (const auto sw : {SwStage::Geometry, SwStage::TessellationEval}) {
        for (const u32 params : {2u, 9u, 24u}) {
            const auto out = Read(Last(sw, params), spv::StorageClass::Output);
            EXPECT_TRUE(out.locations.contains(OrderCheckRefLocation)) << u32(sw) << " " << params;
            EXPECT_TRUE(out.locations.contains(OrderCheckVertexLocation))
                << u32(sw) << " " << params;
            EXPECT_EQ(out.locations.size(), params + 2);
            // Position, layer, viewport, point size and 8 clip distances.
            EXPECT_LE((*out.locations.rbegin() + 1) * 4 + 4 + 1 + 1 + 1 + 8, Limit);
        }
    }
}

TEST(OrderCheckSlots, BothStagesAgree) {
    for (u32 exports = 0; exports <= 32; ++exports) {
        HwFragmentRuntimeInfo fs{};
        fs.vertex_order_check = FragmentOrderCheck(exports, 0);
        EXPECT_EQ(fs.vertex_order_check != 0, exports + 2 <= OrderCheckRefLocation);
        EXPECT_EQ(fs.OrderLocation(), OrderCheckRefLocation);
        // A plain vertex shader's go right after its exports, as before.
        if (exports != 0) {
            fs.vertex_order_check = FragmentOrderCheck(exports, u8(exports));
            EXPECT_EQ(fs.vertex_order_check != 0, exports + 2 <= 30);
            if (fs.vertex_order_check)
                EXPECT_EQ(fs.OrderLocation(), exports);
        }
    }
}

TEST(OrderCheckSlots, ThePixelShaderReadsThemThere) {
    const auto code = Emit(
        HwStage::Fragment, SwStage::Fragment, "order_ps.spv",
        [](Info& info, RuntimeInfo& runtime) {
            info.fs_interpolation[0].primary = Qualifier::PerVertex;
            runtime.hw.fs.num_inputs = 1;
            runtime.hw.fs.vertex_order_check = FragmentOrderCheck(9, 0);
            runtime.hw.fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;
        },
        [](IR::IREmitter& ir) {
            ir.SetAttribute(Attribute::RenderTarget0, ir.GetAttribute(Attribute::Param0, 0, 1));
        });
    const auto in = Read(code, spv::StorageClass::Input);
    EXPECT_EQ(in.locations, (std::set<u32>{0, OrderCheckRefLocation, OrderCheckVertexLocation}));
    // FragCoord, front facing, sample ID and the barycentrics.
    EXPECT_LE((*in.locations.rbegin() + 1) * 4 + 4 + 1 + 1 + 6, Limit);
}
