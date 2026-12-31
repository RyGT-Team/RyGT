// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-546: constants read four words at once (wide_constants.h). Which reads belong together is settled before the program is
// written out; the first of them in the block's order then reads all four, the others take their word of it.
#include <algorithm>
#include <map>
#include <optional>
#include <ranges>
#include <unordered_map>
#include <vector>
#ifdef RYGT_REPLAY
#include <cstdio>
#include <cstdlib>
#endif

#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/wide_constants.h"

namespace Shader::Backend::SPIRV {
namespace {

/// The word of the flattened user data an instruction reads, if its place is known.
std::optional<u32> FlatWord(const IR::Inst& inst, u32 size) {
    u32 word = 0;
    if (inst.GetOpcode() == IR::Opcode::GetUserData) {
        word = u32(inst.Arg(0).ScalarReg());
    } else if (inst.GetOpcode() == IR::Opcode::ReadConst && inst.Flags<u32>() != 0) {
        word = inst.Flags<u32>();
    } else {
        return std::nullopt;
    }
    return word < size ? std::optional{word} : std::nullopt;
}

/// By block: between a loop's header and the block that goes back to it (the blocks are in the program's order).
std::vector<bool> InLoops(const IR::Program& program) {
    std::unordered_map<const IR::Block*, size_t> order;
    for (const IR::Block* block : program.blocks) order.emplace(block, order.size());
    std::vector<bool> in_loop(program.blocks.size());
    for (const IR::Block* block : program.blocks) {
        const size_t header = order.at(block);
        for (const IR::Block* from : block->ImmPredecessors()) {
            const auto it = order.find(from);
            if (it == order.end() || it->second < header) continue;
            std::fill(in_loop.begin() + header, in_loop.begin() + it->second + 1, true);
        }
    }
    return in_loop;
}

} // namespace

void EmitContext::PlanWideConstants(const IR::Program& program) {
    const u32 wanted = WideConstants(), least = WideConstantsLeast();
#ifdef RYGT_REPLAY
    static const bool count = std::getenv("RYTY_WIDE_COUNT") != nullptr;
#else
    constexpr bool count = false;
#endif
    if ((wanted == 0 && !count) || !profile.bindless) return;
    const u32 flat_size = info.srt_info.flattened_bufsize_dw;
    const bool flat_by_address = BindlessConstantsByAddress();
    const auto in_loop = InLoops(program);
    [[maybe_unused]] u32 flats = 0, flats_joined = 0, reads = 0, reads_loop = 0, reads_walk = 0, reads_joined = 0, reads_joined_walk = 0;
    [[maybe_unused]] std::array<u32, 5> flat_rows{};
    size_t number = 0;
    for (const IR::Block* block : program.blocks) {
        const bool loops = in_loop[number++];
        struct Run {
            u32 handle;
            const IR::Inst* base; ///< null: the place is known
            u32 first;
            std::array<const IR::Inst*, 4> of;
            std::array<u32, 4> at;
        };
        std::vector<Run> runs;
        std::vector<u32> stops; // what no read may be moved past
        std::map<u32, u32> rows; // of the flattened user data: the words read, a bit each
        u32 at = 0;
        for (const IR::Inst& inst : block->Instructions()) {
            ++at;
            if (inst.MayHaveSideEffects()) {
                stops.push_back(at);
                continue;
            }
            if (const auto word = FlatWord(inst, flat_size)) {
                rows[*word / 4] |= 1u << (*word % 4);
                ++flats;
                continue;
            }
            if (inst.GetOpcode() != IR::Opcode::ReadConstBuffer || !inst.Arg(0).IsImmediate()) continue;
            const u32 handle = inst.Arg(0).U32();
            if (handle >= info.buffers.size() || info.buffers[handle].buffer_type != BufferType::Guest) continue;
            ++reads, reads_loop += loops, reads_walk += BindlessWalks(handle);
            if (loops) continue;
            const IR::Inst* base = nullptr;
            u32 word = 0;
            if (const IR::Value index = inst.Arg(1); index.IsImmediate()) {
                word = index.U32();
            } else {
                base = index.Inst();
                if (base->GetOpcode() == IR::Opcode::IAdd32) {
                    const IR::Value a = base->Arg(0), b = base->Arg(1);
                    if (b.IsImmediate() && !a.IsImmediate()) {
                        word = b.U32(), base = a.Inst();
                    } else if (a.IsImmediate() && !b.IsImmediate()) {
                        word = a.U32(), base = b.Inst();
                    }
                }
            }
            const u32 first = word & ~3u;
            auto run = std::ranges::find_if(runs, [&](const Run& r) { return r.handle == handle && r.base == base && r.first == first; });
            if (run == runs.end()) run = runs.insert(runs.end(), Run{handle, base, first, {}, {}});
            if (!run->of[word % 4]) run->of[word % 4] = &inst, run->at[word % 4] = at;
        }
        for (const auto& [row, words] : rows) {
            const u32 used = u32(std::popcount(words));
            ++flat_rows[used];
            if (used < least || row * 4 + 3 >= flat_size || !flat_by_address) continue;
            flats_joined += used;
            if ((wanted & 1) != 0) wide_flat_rows[block].push_back(row);
        }
        for (const Run& run : runs) {
            if (std::ranges::any_of(run.of, [](const IR::Inst* inst) { return inst == nullptr; })) continue;
            const auto [from, to] = std::ranges::minmax(run.at);
            if (std::ranges::any_of(stops, [&](u32 stop) { return stop > from && stop < to; })) continue;
            reads_joined += 4, reads_joined_walk += BindlessWalks(run.handle) ? 4 : 0;
            if ((wanted & 2) == 0) continue;
            for (u32 i = 0; i < 4; ++i) wide_members[run.of[i]] = {u32(wide_runs.size()), i};
            wide_runs.push_back({run.handle, run.base, run.first, Id{}});
        }
    }
#ifdef RYGT_REPLAY
    if (count) {
        std::fprintf(stderr, "[wide] %llx stage %u: flat %u (rows by words used %u %u %u %u), joined %u; buffers %u (in loops %u, may walk %u), joined %u (may walk %u)\n",
                     (unsigned long long)info.pgm_hash, u32(info.sw_stage), flats, flat_rows[1], flat_rows[2], flat_rows[3], flat_rows[4], flats_joined, reads, reads_loop, reads_walk,
                     reads_joined, reads_joined_walk);
    }
#endif
}

void EmitContext::BeginWideBlock(const IR::Block* block) {
    wide_flat.clear();
    if (const auto it = wide_flat_rows.find(block); it != wide_flat_rows.end()) {
        for (const u32 row : it->second) wide_flat.emplace(row, Id{});
    }
}

Id EmitContext::WideFlatWord(u32 word) {
    const auto it = wide_flat.find(word / 4);
    if (it == wide_flat.end()) return Id{};
    if (!Sirit::ValidId(it->second)) {
        const Id pointer = OpAccessChain(TypePointer(spv::StorageClass::PhysicalStorageBuffer, U32[4]), flat_constants_wide, u32_zero_value, ConstU32(word / 4));
        it->second = OpLoad(U32[4], pointer, spv::MemoryAccessMask::Aligned, 16u);
    }
    return OpCompositeExtract(U32[1], it->second, word % 4);
}

/// Words `index` to `index` + 3 of a buffer: at once where they lie within it and at a multiple of 16 bytes, else as before.
Id EmitContext::BufferReadWide(u32 handle, Id index) {
    const u32 entry = TableEntry(handle);
    const bool descriptor = BindlessBufferIsDescriptor(handle);
    const Id byte = OpShiftLeftLogical(U32[1], index, ConstU32(2u)), end = OpIAdd(U32[1], byte, ConstU32(16u));
    const Id lowest = OpIAdd(U32[1], DirectTableWord(descriptor ? entry + 1 : entry), byte); // where it starts in the card's buffer, or its address' lower half
    Id whole = OpLogicalAnd(U1[1], OpULessThanEqual(U1[1], end, DirectTableWord(entry + 2)), OpUGreaterThanEqual(U1[1], end, byte));
    whole = OpLogicalAnd(U1[1], whole, OpIEqual(U1[1], OpBitwiseAnd(U32[1], lowest, ConstU32(15u)), u32_zero_value));
    const bool walks = BindlessWalks(handle);
    if (!descriptor) { // a guest's address (mode 1) is walked, or counts as outside (BufferPointer): one by one
        whole = OpLogicalAnd(U1[1], whole, OpINotEqual(U1[1], DirectTableWord(entry + 3), u32_one_value));
    }
    const Id wide_label = OpLabel(), narrow_label = OpLabel(), merge_label = OpLabel();
    OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
    OpBranchConditional(whole, wide_label, narrow_label);

    AddLabel(wide_label);
    Id wide{};
    if (descriptor) {
        const auto [variable, pointer_type] = BindlessBufferVariable(PointerType::U32x4, info.buffers[handle].is_written, buffers[handle].coherent);
        wide = OpLoad(U32[4], OpAccessChain(pointer_type, variable, DirectTableWord(entry), u32_zero_value, OpShiftRightLogical(U32[1], lowest, ConstU32(4u))));
    } else {
        const Id address = OpIAdd(U64, DirectTableAddress(entry), OpUConvert(U64, byte));
        wide = OpLoad(U32[4], OpConvertUToPtr(TypePointer(spv::StorageClass::PhysicalStorageBuffer, U32[4]), address), spv::MemoryAccessMask::Aligned, 16u);
    }
    const Id wide_end = last_label;
    OpBranch(merge_label);

    AddLabel(narrow_label);
    std::array<Id, 4> words;
    for (u32 i = 0; i < 4; ++i) {
        words[i] = BufferRead(handle, PointerType::U32, i == 0 ? index : OpIAdd(U32[1], index, ConstU32(i)), U32[1]);
    }
    const Id narrow = OpCompositeConstruct(U32[4], words);
    const Id narrow_end = last_label;
    OpBranch(merge_label);

    AddLabel(merge_label);
    return OpPhi(U32[4], wide, wide_end, narrow, narrow_end);
}

Id EmitContext::WideBufferWord(const IR::Inst* inst) {
    const auto it = wide_members.find(inst);
    if (it == wide_members.end()) return Id{};
    WideRun& run = wide_runs[it->second.first];
    if (!Sirit::ValidId(run.result)) { // the first of them: what they count from is there already
        Id index = run.base ? run.base->Definition<Id>() : ConstU32(run.first);
        if (run.base && run.first != 0) index = OpIAdd(U32[1], index, ConstU32(run.first));
        if (const Id offset = buffers[run.handle].Offset(PointerSize::B32); Sirit::ValidId(offset)) index = OpIAdd(U32[1], index, offset);
        run.result = BufferReadWide(run.handle, index);
    }
    return OpCompositeExtract(U32[1], run.result, it->second.second);
}

} // namespace Shader::Backend::SPIRV