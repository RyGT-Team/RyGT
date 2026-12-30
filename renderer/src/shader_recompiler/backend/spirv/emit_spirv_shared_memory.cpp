// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/div_ceil.h"
#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"

namespace Shader::Backend::SPIRV {

namespace {
// FEAT-SGT-540: whether element `index` of `size` bytes is inside shared memory.
Id InRange(EmitContext& ctx, Id index, u32 size) {
    return ctx.OpULessThan(ctx.U1[1], index,
                           ctx.ConstU32(Common::DivCeil(ctx.shared_memory_checked, size)));
}

Id LoadShared(EmitContext& ctx, Id type, Id pointer_type, Id memory, Id index, u32 size) {
    if (ctx.shared_memory_checked == 0) {
        return ctx.OpLoad(type, ctx.EmitSharedMemoryAccess(pointer_type, memory, index));
    }
    const Id in_range{InRange(ctx, index, size)};
    const Id before{ctx.last_label};
    const Id load_label{ctx.OpLabel()};
    const Id merge_label{ctx.OpLabel()};
    ctx.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(in_range, load_label, merge_label);
    ctx.AddLabel(load_label);
    const Id loaded{ctx.OpLoad(type, ctx.EmitSharedMemoryAccess(pointer_type, memory, index))};
    ctx.OpBranch(merge_label);
    ctx.AddLabel(merge_label);
    return ctx.OpPhi(type, loaded, load_label, ctx.ConstantNull(type), before);
}

void StoreShared(EmitContext& ctx, Id pointer_type, Id memory, Id index, u32 size, Id value) {
    if (ctx.shared_memory_checked == 0) {
        ctx.OpStore(ctx.EmitSharedMemoryAccess(pointer_type, memory, index), value);
        return;
    }
    const Id in_range{InRange(ctx, index, size)};
    const Id store_label{ctx.OpLabel()};
    const Id merge_label{ctx.OpLabel()};
    ctx.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(in_range, store_label, merge_label);
    ctx.AddLabel(store_label);
    ctx.OpStore(ctx.EmitSharedMemoryAccess(pointer_type, memory, index), value);
    ctx.OpBranch(merge_label);
    ctx.AddLabel(merge_label);
}
} // namespace

Id EmitLoadSharedU16(EmitContext& ctx, Id offset) {
    const Id shift_id{ctx.ConstU32(1U)};
    const Id index{ctx.OpShiftRightLogical(ctx.U32[1], offset, shift_id)};
    return LoadShared(ctx, ctx.U16, ctx.shared_u16, ctx.shared_memory_u16, index, 2);
}

Id EmitLoadSharedU32(EmitContext& ctx, Id offset) {
    const Id shift_id{ctx.ConstU32(2U)};
    const Id index{ctx.OpShiftRightLogical(ctx.U32[1], offset, shift_id)};
    return LoadShared(ctx, ctx.U32[1], ctx.shared_u32, ctx.shared_memory_u32, index, 4);
}

Id EmitLoadSharedU64(EmitContext& ctx, Id offset) {
    if (!ctx.profile.intel_arc_workarounds) {
        const Id shift_id{ctx.ConstU32(3U)};
        const Id index{ctx.OpShiftRightLogical(ctx.U32[1], offset, shift_id)};
        return LoadShared(ctx, ctx.U64, ctx.shared_u64, ctx.shared_memory_u64, index, 8);
    }
    // FIX-188: Intel Arc (#65) reads it as two 32-bit halves.
    const Id shift_id{ctx.ConstU32(2U)};
    const Id index0{ctx.OpShiftRightLogical(ctx.U32[1], offset, shift_id)};
    const Id index1{ctx.OpIAdd(ctx.U32[1], index0, ctx.ConstU32(1U))};
    const Id val0 = LoadShared(ctx, ctx.U32[1], ctx.shared_u32, ctx.shared_memory_u32, index0, 4);
    const Id val1 = LoadShared(ctx, ctx.U32[1], ctx.shared_u32, ctx.shared_memory_u32, index1, 4);
    const Id vec = ctx.OpCompositeConstruct(ctx.U32[2], val0, val1);
    return ctx.OpBitcast(ctx.U64, vec);
}

void EmitWriteSharedU16(EmitContext& ctx, Id offset, Id value) {
    const Id shift{ctx.ConstU32(1U)};
    const Id index{ctx.OpShiftRightLogical(ctx.U32[1], offset, shift)};
    StoreShared(ctx, ctx.shared_u16, ctx.shared_memory_u16, index, 2, value);
}

void EmitWriteSharedU32(EmitContext& ctx, Id offset, Id value) {
    const Id shift{ctx.ConstU32(2U)};
    const Id index{ctx.OpShiftRightLogical(ctx.U32[1], offset, shift)};
    StoreShared(ctx, ctx.shared_u32, ctx.shared_memory_u32, index, 4, value);
}

void EmitWriteSharedU64(EmitContext& ctx, Id offset, Id value) {
    if (!ctx.profile.intel_arc_workarounds) {
        const Id shift{ctx.ConstU32(3U)};
        const Id index{ctx.OpShiftRightLogical(ctx.U32[1], offset, shift)};
        StoreShared(ctx, ctx.shared_u64, ctx.shared_memory_u64, index, 8, value);
        return;
    }
    // FIX-188: Intel Arc (#65) writes it as two 32-bit halves.
    const Id shift{ctx.ConstU32(2U)};
    const Id index0{ctx.OpShiftRightLogical(ctx.U32[1], offset, shift)};
    const Id index1{ctx.OpIAdd(ctx.U32[1], index0, ctx.ConstU32(1U))};
    const Id vec = ctx.OpBitcast(ctx.U32[2], value);
    const Id val0 = ctx.OpCompositeExtract(ctx.U32[1], vec, 0U);
    const Id val1 = ctx.OpCompositeExtract(ctx.U32[1], vec, 1U);
    StoreShared(ctx, ctx.shared_u32, ctx.shared_memory_u32, index0, 4, val0);
    StoreShared(ctx, ctx.shared_u32, ctx.shared_memory_u32, index1, 4, val1);
}

} // namespace Shader::Backend::SPIRV
