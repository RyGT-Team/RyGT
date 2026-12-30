// SPDX-FileCopyrightText: Copyright 2026 RyGT
// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-547: pixel inputs back to the GPU's interpolation. On NVIDIA every V_INTERP_P1/P2 is
// translated to GCN's own arithmetic on the three vertices' values,
//     (p2 - p0) * j + ((p1 - p0) * i + p0).
// Where that is all a shader does with an attribute, and i and j are the untouched barycentrics of
// one place the GPU can interpolate at, the attribute is read as an ordinary interpolated input.
//
// An attribute stays by hand when
// - a vertex's value is used in any other way (V_INTERP_MOV, half an interpolation);
// - it is read at two places: an input has one qualifier;
// - it is read at the game's own sample positions (NEO-GTS-511, 512), which a Sample input isn't;
// - a result may hold a whole number that has to be exact, see NeedsExactValue.
#include <array>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader::Optimization {
namespace {

using Interpolation = Info::Interpolation;

IR::Inst* Producer(const IR::Value& value, IR::Opcode opcode) {
    IR::Inst* const inst = value.TryInst();
    return inst && inst->GetOpcode() == opcode ? inst : nullptr;
}

struct Match {
    IR::Block* block;
    IR::Inst* result;
    IR::Attribute attribute;
    u32 comp;
    IR::Attribute place; ///< the barycentrics
};

std::optional<Interpolation> GpuInterpolation(IR::Attribute place, bool sample_table) {
    switch (place) {
    case IR::Attribute::BaryCoordSmooth:
        return Interpolation{Qualifier::Smooth, Qualifier::None};
    case IR::Attribute::BaryCoordSmoothCentroid:
        return Interpolation{Qualifier::Smooth, Qualifier::Centroid};
    case IR::Attribute::BaryCoordSmoothSample:
        // Most of GT7's inputs. By hand it is InterpolateAtSample, or the pixel's centre in a shader
        // that runs once per pixel; a Sample input is the same in both (EmitContext::DefineInputs
        // leaves the decoration out once per pixel, NEO-GT7-005).
        if (sample_table) {
            return std::nullopt;
        }
        return Interpolation{Qualifier::Smooth, Qualifier::Sample};
    case IR::Attribute::BaryCoordNoPersp:
        return Interpolation{Qualifier::NoPerspective, Qualifier::None};
    default:
        return std::nullopt;
    }
}

bool IsVertexValue(const IR::Value& value, IR::Attribute attribute, u32 comp, u32 vertex) {
    const IR::Inst* const inst = Producer(value, IR::Opcode::GetAttribute);
    return inst && inst->Arg(0).Attribute() == attribute && inst->Arg(1).U32() == comp &&
           inst->Arg(2).U32() == vertex;
}

/// (p[vertex] - p0) * weight + rest; the weight has to be component `vertex - 1` of `place`.
bool IsStep(const IR::Inst& fma, IR::Attribute attribute, u32 comp, u32 vertex,
            IR::Attribute place) {
    const IR::Inst* const delta = Producer(fma.Arg(0), IR::Opcode::FPSub32);
    const IR::Inst* const weight = Producer(fma.Arg(1), IR::Opcode::GetAttribute);
    return delta && weight && IsVertexValue(delta->Arg(0), attribute, comp, vertex) &&
           IsVertexValue(delta->Arg(1), attribute, comp, 0) &&
           weight->Arg(0).Attribute() == place && weight->Arg(1).U32() == vertex - 1;
}

std::optional<Match> MatchInterpolation(IR::Block* block, IR::Inst& inst, bool sample_table) {
    if (inst.GetOpcode() != IR::Opcode::FPFma32) {
        return std::nullopt;
    }
    const IR::Inst* const first = Producer(inst.Arg(2), IR::Opcode::FPFma32);
    const IR::Inst* const base =
        first ? Producer(first->Arg(2), IR::Opcode::GetAttribute) : nullptr;
    const IR::Inst* const weight = Producer(inst.Arg(1), IR::Opcode::GetAttribute);
    if (!base || !weight || !IR::IsParam(base->Arg(0).Attribute())) {
        return std::nullopt;
    }
    const IR::Attribute attribute = base->Arg(0).Attribute();
    const IR::Attribute place = weight->Arg(0).Attribute();
    const u32 comp = base->Arg(1).U32();
    if (!GpuInterpolation(place, sample_table) || !IsVertexValue(first->Arg(2), attribute, comp, 0) ||
        !IsStep(*first, attribute, comp, 1, place) || !IsStep(inst, attribute, comp, 2, place)) {
        return std::nullopt;
    }
    return Match{block, &inst, attribute, comp, place};
}

/// The same for all of a draw: a whole number stays one after it is added or multiplied.
bool IsConstant(const IR::Value& value) {
    if (value.IsImmediate()) {
        return true;
    }
    const IR::Inst* const inst = value.TryInst();
    switch (inst->GetOpcode()) {
    case IR::Opcode::BitCastF32U32:
        return IsConstant(inst->Arg(0));
    case IR::Opcode::GetUserData:
    case IR::Opcode::ReadConst:
    case IR::Opcode::ReadConstBuffer:
        return true;
    default:
        return false;
    }
}

/// Games pass whole numbers (an index, a flag) as interpolated inputs with the same value at all
/// three vertices. GCN's arithmetic gives that value exactly; NVIDIA's interpolation may give
/// 0.99999994 for 1, and then a truncation makes it 0 on parts of a triangle. True when `value`,
/// maybe scaled or moved by constants, is rounded, compared or read as an integer.
/// `moved`: something was added, so that a comparison with 0 is one with another number.
bool NeedsExactValue(IR::Inst* value, bool moved, std::set<std::pair<IR::Inst*, bool>>& seen) {
    if (!seen.emplace(value, moved).second) {
        return false;
    }
    const auto others_constant = [](const IR::Inst* user, size_t operand) {
        for (size_t i = 0; i < user->NumArgs(); ++i) {
            if (i != operand && !IsConstant(user->Arg(i))) {
                return false;
            }
        }
        return true;
    };
    const bool as_integer = value->GetOpcode() == IR::Opcode::BitCastU32F32 ||
                            value->GetOpcode() == IR::Opcode::SelectU32;
    for (const auto& [user, operand] : value->Uses()) {
        switch (user->GetOpcode()) {
        case IR::Opcode::ConvertS32F32:
        case IR::Opcode::ConvertU32F32:
        case IR::Opcode::FPRoundEven32:
        case IR::Opcode::FPFloor32:
        case IR::Opcode::FPCeil32:
        case IR::Opcode::FPTrunc32:
        case IR::Opcode::FPFract32:
            return true;
        case IR::Opcode::FPOrdEqual32:
        case IR::Opcode::FPUnordEqual32:
        case IR::Opcode::FPOrdNotEqual32:
        case IR::Opcode::FPUnordNotEqual32:
        case IR::Opcode::FPOrdLessThan32:
        case IR::Opcode::FPUnordLessThan32:
        case IR::Opcode::FPOrdGreaterThan32:
        case IR::Opcode::FPUnordGreaterThan32:
        case IR::Opcode::FPOrdLessThanEqual32:
        case IR::Opcode::FPUnordLessThanEqual32:
        case IR::Opcode::FPOrdGreaterThanEqual32:
        case IR::Opcode::FPUnordGreaterThanEqual32: {
            // The GPU interpolates zeros to zero exactly (every legacy multiply compares with it).
            const IR::Value other = user->Arg(operand == 0 ? 1 : 0);
            if (moved || !other.IsImmediate() || other.F32() != 0.0f) {
                return true;
            }
            break;
        }
        case IR::Opcode::FPAdd32:
        case IR::Opcode::FPSub32:
        case IR::Opcode::FPFma32:
            if (others_constant(user, operand) && NeedsExactValue(user, true, seen)) {
                return true;
            }
            break;
        case IR::Opcode::FPMul32:
            if (others_constant(user, operand) && NeedsExactValue(user, moved, seen)) {
                return true;
            }
            break;
        case IR::Opcode::FPAbs32:
        case IR::Opcode::FPNeg32:
        case IR::Opcode::FPSaturate32:
        case IR::Opcode::FPClamp32:
        case IR::Opcode::FPMin32:
        case IR::Opcode::FPMax32:
        case IR::Opcode::FPMinTri32:
        case IR::Opcode::FPMaxTri32:
        case IR::Opcode::FPMedTri32:
        case IR::Opcode::SelectF32:
        case IR::Opcode::SelectU32:
        case IR::Opcode::BitCastU32F32:
        case IR::Opcode::BitCastF32U32:
        case IR::Opcode::Phi:
            if (NeedsExactValue(user, moved, seen)) {
                return true;
            }
            break;
        default:
            if (as_integer) {
                return true;
            }
            break;
        }
    }
    return false;
}

} // namespace

void GpuInterpolationPass(IR::Program& program, const RuntimeInfo& runtime_info) {
    Info& info = program.info;
    const bool sample_table = runtime_info.hw.fs.SampleTable();
    std::vector<Match> matches;
    std::set<const IR::Inst*> covered; // the arithmetic of the matches
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (const auto match = MatchInterpolation(block, inst, sample_table)) {
                matches.push_back(*match);
                const IR::Inst* const first = inst.Arg(2).TryInst();
                covered.insert({&inst, first, inst.Arg(0).TryInst(), first->Arg(0).TryInst()});
            }
        }
    }
    if (matches.empty()) {
        return;
    }

    std::map<IR::Attribute, IR::Attribute> places;
    std::set<IR::Attribute> by_hand;
    std::set<const IR::Inst*> results;
    for (const Match& match : matches) {
        results.insert(match.result);
        const auto [place, added] = places.emplace(match.attribute, match.place);
        std::set<std::pair<IR::Inst*, bool>> seen;
        if ((!added && place->second != match.place) ||
            NeedsExactValue(match.result, false, seen)) {
            by_hand.insert(match.attribute);
        }
    }
    const auto only_covered_uses = [&](IR::Inst* inst) {
        for (const auto& [user, operand] : inst->Uses()) {
            if (!covered.contains(user)) {
                return false;
            }
        }
        return true;
    };
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::GetAttribute &&
                IR::IsParam(inst.Arg(0).Attribute()) && !only_covered_uses(&inst)) {
                by_hand.insert(inst.Arg(0).Attribute());
            }
        }
    }
    for (const Match& match : matches) {
        IR::Inst* const first = match.result->Arg(2).TryInst();
        for (IR::Inst* const part :
             {first, match.result->Arg(0).TryInst(), first->Arg(0).TryInst()}) {
            // Half an interpolation that is a result of its own can't be one of these.
            if (results.contains(part) || !only_covered_uses(part)) {
                by_hand.insert(match.attribute);
            }
        }
    }

    for (const Match& match : matches) {
        if (by_hand.contains(match.attribute)) {
            continue;
        }
        const u32 index = u32(match.attribute) - u32(IR::Attribute::Param0);
        info.fs_interpolation[index] = *GpuInterpolation(match.place, sample_table);
        IR::IREmitter ir{*match.block, IR::Block::InstructionList::s_iterator_to(*match.result)};
        match.result->ReplaceUsesWithAndRemove(ir.GetAttribute(match.attribute, match.comp));
    }
    DeadCodeEliminationPass(program); // the vertices' values: a load of one counts as a read
}

void SnapWholeInputsPass(IR::Program& program) {
    // After driveclub-recomp's InterpolatedIntegerPass, which scales the value by 1 + 2^-16. That
    // makes a whole negative number the next one down when it is floored, so here only a value
    // within 2^-16 of a whole number, for its size, becomes that number. Zeros and NaNs stay.
    std::vector<std::pair<IR::Block*, IR::Inst*>> inputs;
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::GetAttribute ||
                !IR::IsParam(inst.Arg(0).Attribute())) {
                continue;
            }
            const u32 index = u32(inst.Arg(0).Attribute()) - u32(IR::Attribute::Param0);
            const Qualifier primary = program.info.fs_interpolation[index].primary;
            std::set<std::pair<IR::Inst*, bool>> seen;
            if ((primary == Qualifier::Smooth || primary == Qualifier::NoPerspective) &&
                NeedsExactValue(&inst, false, seen)) {
                inputs.emplace_back(block, &inst);
            }
        }
    }
    for (const auto& [block, inst] : inputs) {
        const std::vector<IR::Use> uses(inst->Uses().begin(), inst->Uses().end());
        IR::IREmitter ir{*block, std::next(IR::Block::InstructionList::s_iterator_to(*inst))};
        const IR::F32 value{inst};
        const IR::F32 whole{ir.FPRoundEven(value)};
        const IR::F32 off{ir.FPAbs(IR::F32{ir.FPSub(value, whole)})};
        const IR::F32 allowed{ir.FPMul(IR::F32{ir.FPAbs(whole)}, ir.Imm32(1.0f / 65536.0f))};
        const IR::Value snapped = ir.Select(ir.FPLessThanEqual(off, allowed), whole, value);
        for (const auto& [user, operand] : uses) {
            user->SetArg(operand, snapped);
        }
    }
}

} // namespace Shader::Optimization
