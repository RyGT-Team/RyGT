// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-SGT-536: runs the games' code on processors without BMI1, LZCNT or MOVBE (Intel Sandy Bridge
// and Ivy Bridge, AMD Bulldozer and Piledriver in part).
//
// Taken from DriveClub Recomp's gpu/shim/bbport_ivy_isa.cpp by alint77 (GPL-2.0-or-later),
// https://github.com/OverkillLabs3/driveclub-recomp, commit 67b72145b7d3. The PS4's processor has
// these instructions and the games' compiler used them. On a processor without them:
//   - MOVBE, ANDN, BEXTR, BLSI, BLSMSK and BLSR raise an illegal-instruction error;
//   - LZCNT and TZCNT raise nothing: they run as BSR and BSF, with other results.
// So the code is changed when the game starts: each such instruction becomes a jump to an equal
// sequence of older instructions. One too short for a jump is joined with what stands next to it, or
// gets there by short jumps through places made free near by. Where that cannot be done, LZCNT and TZCNT become UD2, and the exception handler carries out those and
// the instructions that raise the error by themselves (RytyOlderCpuEmulate).
//
// Changed for RyGT: several images (the game and its .guest.prx modules); the red-zone trampolines
// (FIX-074), which hold moved game instructions, are searched too; the search runs before the game
// patches and the change after them, leaving what they rewrote alone; jump tables are only followed
// within their own function, and their targets always count as branch targets.
//
// FIX-SGT-613: also EXTRQ and INSERTQ (SSE4a) where the processor lacks them: on every one from
// Intel. The runtime's exception handler can carry those out, but GT7 compresses a saved livery
// with them, 1.8 million for one large decal, and stood at "Rendering... 0 %" for five minutes.
#include "ryty_gpu/ryty_older_cpu.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <Zydis/Zydis.h>
#include <xbyak/xbyak.h>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory>
#include <span>
#include <vector>

#include <cpuid.h>

namespace {

constexpr uint64_t kRedZone = 128;
constexpr uint64_t kEflagsCf = 1ull << 0;
constexpr uint64_t kEflagsZf = 1ull << 6;
constexpr uint64_t kEflagsSf = 1ull << 7;
constexpr uint64_t kEflagsOf = 1ull << 11;

enum MnemonicSlot : size_t {
    kSlotLzcnt = 0,
    kSlotTzcnt,
    kSlotMovbe,
    kSlotAndn,
    kSlotBextr,
    kSlotBlsi,
    kSlotBlsmsk,
    kSlotBlsr,
    kSlotExtrq,
    kSlotInsertq,
    kSlotCount
};

const char* kSlotNames[kSlotCount] = {
    "LZCNT", "TZCNT", "MOVBE", "ANDN", "BEXTR", "BLSI", "BLSMSK", "BLSR", "EXTRQ", "INSERTQ",
};

struct TrappedSite {
    uintptr_t rip;
    uint8_t orig_len;
    uint8_t orig_bytes[15];
};

struct ExecRange {
    uint64_t start;
    uint64_t end;
};

// An instruction to change, as the search found it.
struct Site {
    uint64_t off;
    uint8_t len;
    uint8_t slot;
    bool has_bextr_const;
    uint32_t bextr_const_ctrl;
    uint64_t bextr_const_def_off;
};

} // namespace

struct RytyOlderCpuImage {
    uintptr_t image_base = 0;
    uint64_t image_size = 0;
    std::vector<ExecRange> ranges;

    uint8_t* arena = nullptr;
    size_t arena_size = 0;
    size_t arena_used = 0;

    std::vector<Site> sites;               // only between the search and the change
    std::vector<uint8_t> branch_targets;   // the same: one bit a byte
    std::vector<uint8_t> visited;          // the same: where instructions start
    std::vector<std::vector<uint8_t>> before; // the same: each range's code, to notice game patches
    std::vector<TrappedSite> trapped_sites; // sorted by rip; constant once published

    uint64_t rewritten_trampoline[kSlotCount]{};
    uint64_t rewritten_ud2[kSlotCount]{};
};

namespace {

using Image = RytyOlderCpuImage;

struct Features {
    bool need_bmi1 = false;
    bool need_movbe = false;
    bool need_lzcnt = false;
    bool need_sse4a = false;
    bool forced = false;
    ZydisDecoder decoder{};
};

// The images whose code was changed. The exception handler reads them without a lock: an entry is
// complete before the count includes it, and none is removed.
constexpr size_t kMaxImages = 128;
Image* g_images[kMaxImages]{};
std::atomic<size_t> g_image_count{0};
std::atomic<uint64_t> g_emulated{0};

void Cpuid(uint32_t leaf, uint32_t subleaf, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    __cpuid_count(leaf, subleaf, *a, *b, *c, *d);
}

void DetectFeatures(bool* need_bmi1, bool* need_movbe, bool* need_lzcnt, bool* need_sse4a) {
    uint32_t a = 0, b = 0, c = 0, d = 0;
    Cpuid(0, 0, &a, &b, &c, &d);
    const uint32_t max_basic = a;

    bool has_movbe = false;
    bool has_bmi1 = false;
    bool has_lzcnt = false;
    bool has_sse4a = false;

    if (max_basic >= 1) {
        Cpuid(1, 0, &a, &b, &c, &d);
        has_movbe = ((c >> 22) & 1u) != 0;
    }
    if (max_basic >= 7) {
        Cpuid(7, 0, &a, &b, &c, &d);
        has_bmi1 = ((b >> 3) & 1u) != 0;
    }
    Cpuid(0x80000000u, 0, &a, &b, &c, &d);
    if (a >= 0x80000001u) {
        Cpuid(0x80000001u, 0, &a, &b, &c, &d);
        has_lzcnt = ((c >> 5) & 1u) != 0;
        has_sse4a = ((c >> 6) & 1u) != 0;
    }

    *need_bmi1 = !has_bmi1;
    *need_movbe = !has_movbe;
    *need_lzcnt = !has_lzcnt;
    *need_sse4a = !has_sse4a;
}

const Features& GetFeatures() {
    static const Features features = [] {
        Features f;
        ZydisDecoderInit(&f.decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
        const char* setting = std::getenv("SHADGT_OLDER_CPU");
        if (setting && setting[0] == '0') return f;
        DetectFeatures(&f.need_bmi1, &f.need_movbe, &f.need_lzcnt, &f.need_sse4a);
        if (setting && setting[0] == '1') {
            f.forced = f.need_bmi1 = f.need_movbe = f.need_lzcnt = f.need_sse4a = true;
        } else if (setting && setting[0] == '2') {
            f.forced = f.need_sse4a = true;
        }
        return f;
    }();
    return features;
}

int ClassifyMnemonic(ZydisMnemonic m, bool need_bmi1, bool need_movbe, bool need_lzcnt,
                     bool need_sse4a) {
    switch (m) {
    case ZYDIS_MNEMONIC_LZCNT:
        return need_lzcnt ? int(kSlotLzcnt) : -1;
    case ZYDIS_MNEMONIC_TZCNT:
        return need_bmi1 ? int(kSlotTzcnt) : -1;
    case ZYDIS_MNEMONIC_MOVBE:
        return need_movbe ? int(kSlotMovbe) : -1;
    case ZYDIS_MNEMONIC_ANDN:
        return need_bmi1 ? int(kSlotAndn) : -1;
    case ZYDIS_MNEMONIC_BEXTR:
        return need_bmi1 ? int(kSlotBextr) : -1;
    case ZYDIS_MNEMONIC_BLSI:
        return need_bmi1 ? int(kSlotBlsi) : -1;
    case ZYDIS_MNEMONIC_BLSMSK:
        return need_bmi1 ? int(kSlotBlsmsk) : -1;
    case ZYDIS_MNEMONIC_BLSR:
        return need_bmi1 ? int(kSlotBlsr) : -1;
    case ZYDIS_MNEMONIC_EXTRQ:
        return need_sse4a ? int(kSlotExtrq) : -1;
    case ZYDIS_MNEMONIC_INSERTQ:
        return need_sse4a ? int(kSlotInsertq) : -1;
    default:
        return -1;
    }
}

// Map any Zydis GPR to its canonical x86-64 register index 0..15, or -1.
int ZydisRegToIdx(ZydisRegister r) {
    const ZydisRegister full = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
    switch (full) {
    case ZYDIS_REGISTER_RAX: return 0;
    case ZYDIS_REGISTER_RCX: return 1;
    case ZYDIS_REGISTER_RDX: return 2;
    case ZYDIS_REGISTER_RBX: return 3;
    case ZYDIS_REGISTER_RSP: return 4;
    case ZYDIS_REGISTER_RBP: return 5;
    case ZYDIS_REGISTER_RSI: return 6;
    case ZYDIS_REGISTER_RDI: return 7;
    case ZYDIS_REGISTER_R8:  return 8;
    case ZYDIS_REGISTER_R9:  return 9;
    case ZYDIS_REGISTER_R10: return 10;
    case ZYDIS_REGISTER_R11: return 11;
    case ZYDIS_REGISTER_R12: return 12;
    case ZYDIS_REGISTER_R13: return 13;
    case ZYDIS_REGISTER_R14: return 14;
    case ZYDIS_REGISTER_R15: return 15;
    default: return -1;
    }
}

bool IsGpr64(ZydisRegister r) {
    return r >= ZYDIS_REGISTER_RAX && r <= ZYDIS_REGISTER_R15;
}

DWORD64* ContextGprPtr(CONTEXT* c, int idx) {
    switch (idx) {
    case 0:  return &c->Rax;
    case 1:  return &c->Rcx;
    case 2:  return &c->Rdx;
    case 3:  return &c->Rbx;
    case 4:  return &c->Rsp;
    case 5:  return &c->Rbp;
    case 6:  return &c->Rsi;
    case 7:  return &c->Rdi;
    case 8:  return &c->R8;
    case 9:  return &c->R9;
    case 10: return &c->R10;
    case 11: return &c->R11;
    case 12: return &c->R12;
    case 13: return &c->R13;
    case 14: return &c->R14;
    case 15: return &c->R15;
    default: return nullptr;
    }
}

uint64_t WidthMask(uint32_t bits) {
    if (bits == 64) return ~UINT64_C(0);
    return (UINT64_C(1) << bits) - 1;
}

uint64_t ReadRegValue(const CONTEXT* c, ZydisRegister r, uint32_t bits) {
    const int idx = ZydisRegToIdx(r);
    if (idx < 0) return 0;
    const DWORD64* p = ContextGprPtr(const_cast<CONTEXT*>(c), idx);
    return (*p) & WidthMask(bits);
}

void WriteRegValue(CONTEXT* c, ZydisRegister r, uint32_t bits, uint64_t val) {
    const int idx = ZydisRegToIdx(r);
    if (idx < 0) return;
    DWORD64* p = ContextGprPtr(c, idx);
    if (bits == 64) {
        *p = val;
    } else if (bits == 32) {
        // 32-bit GPR writes zero-extend to 64 bits on x86-64.
        *p = static_cast<uint32_t>(val);
    } else if (bits == 16) {
        // 16-bit GPR writes preserve upper 48 bits.
        *p = (*p & ~UINT64_C(0xFFFF)) | (val & 0xFFFFu);
    }
}

uint64_t ByteSwap(uint64_t v, uint32_t bits) {
    if (bits == 16) return ((v & 0x00FFu) << 8) | ((v & 0xFF00u) >> 8);
    if (bits == 32) return __builtin_bswap32(static_cast<uint32_t>(v));
    return __builtin_bswap64(v);
}

uint32_t CountLz(uint64_t v, uint32_t bits) {
    v &= WidthMask(bits);
    if (v == 0) return bits;
    uint32_t lz64 = static_cast<uint32_t>(__builtin_clzll(v));
    return lz64 - (64u - bits);
}

uint32_t CountTz(uint64_t v, uint32_t bits) {
    v &= WidthMask(bits);
    if (v == 0) return bits;
    return static_cast<uint32_t>(__builtin_ctzll(v));
}

bool CalcMemEa(const CONTEXT* c, const ZydisDecodedInstruction& inst, const ZydisDecodedOperand& op,
               uintptr_t rip, uint64_t* out_ea) {
    if (op.mem.segment == ZYDIS_REGISTER_FS || op.mem.segment == ZYDIS_REGISTER_GS) {
        return false;
    }
    static constexpr ZydisRegister kGprs[16] = {
        ZYDIS_REGISTER_RAX, ZYDIS_REGISTER_RCX, ZYDIS_REGISTER_RDX, ZYDIS_REGISTER_RBX,
        ZYDIS_REGISTER_RSP, ZYDIS_REGISTER_RBP, ZYDIS_REGISTER_RSI, ZYDIS_REGISTER_RDI,
        ZYDIS_REGISTER_R8,  ZYDIS_REGISTER_R9,  ZYDIS_REGISTER_R10, ZYDIS_REGISTER_R11,
        ZYDIS_REGISTER_R12, ZYDIS_REGISTER_R13, ZYDIS_REGISTER_R14, ZYDIS_REGISTER_R15,
    };
    ZydisRegisterContext ctx{};
    for (int i = 0; i < 16; ++i) {
        ctx.values[kGprs[i]] = *ContextGprPtr(const_cast<CONTEXT*>(c), i);
    }
    ZyanU64 ea = 0;
    if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddressEx(&inst, &op, rip, &ctx, &ea))) {
        return false;
    }
    *out_ea = ea;
    return true;
}

bool ReadOperandValue(const CONTEXT* c, const ZydisDecodedInstruction& inst, const ZydisDecodedOperand& op,
                      uintptr_t rip, uint32_t bits, uint64_t* out_val) {
    if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        *out_val = ReadRegValue(c, op.reg.value, bits);
        return true;
    }
    if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
        uint64_t ea = 0;
        if (!CalcMemEa(c, inst, op, rip, &ea)) return false;
        uint64_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(ea), bits / 8);
        *out_val = v & WidthMask(bits);
        return true;
    }
    return false;
}

// ============================================================================
// Xbyak Trampoline Emission
// ============================================================================

inline Xbyak::Reg64 R64(int idx) { return Xbyak::Reg64(idx); }
inline Xbyak::Reg32 R32(int idx) { return Xbyak::Reg32(idx); }
inline Xbyak::Reg16 R16(int idx) { return Xbyak::Reg16(idx); }

bool FitsRel32(uintptr_t from_end, uintptr_t to) {
    const int64_t d = static_cast<int64_t>(to) - static_cast<int64_t>(from_end);
    return d >= INT32_MIN && d <= INT32_MAX;
}

void EmitJmpRel32(Xbyak::CodeGenerator& c, uintptr_t target) {
    const uintptr_t from_end = reinterpret_cast<uintptr_t>(c.getCurr()) + 5;
    const int32_t rel = static_cast<int32_t>(static_cast<int64_t>(target) - static_cast<int64_t>(from_end));
    c.db(0xE9);
    c.dd(static_cast<uint32_t>(rel));
}

void EmitJccRel32(Xbyak::CodeGenerator& c, uint8_t cc, uintptr_t target) {
    const uintptr_t from_end = reinterpret_cast<uintptr_t>(c.getCurr()) + 6;
    const int32_t rel = static_cast<int32_t>(static_cast<int64_t>(target) - static_cast<int64_t>(from_end));
    c.db(0x0F);
    c.db(static_cast<uint8_t>(0x80u | (cc & 0x0Fu)));
    c.dd(static_cast<uint32_t>(rel));
}

enum class FuseTailKind { None, Moved, Ret, JmpRel, JccRel };

// An instruction to carry out elsewhere, as it is.
struct MovedInstruction {
    const uint8_t* bytes;
    const ZydisDecodedInstruction* inst;
    const ZydisDecodedOperand* ops;
    uintptr_t rip;
};

struct FuseTail {
    FuseTailKind kind = FuseTailKind::None;
    MovedInstruction moved{};
    size_t orig_extra_len = 0;
    uint8_t jcc_cc = 0;
    uintptr_t branch_target = 0;
};

bool EmitMoved(Xbyak::CodeGenerator& c, const MovedInstruction& moved) {
    const ZydisDecodedInstruction& inst = *moved.inst;
    bool relative = false;
    for (uint8_t i = 0; i < inst.operand_count_visible; ++i) {
        relative |= moved.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY && moved.ops[i].mem.base == ZYDIS_REGISTER_RIP;
    }
    if (!relative) {
        for (size_t i = 0; i < inst.length; ++i) c.db(moved.bytes[i]);
        return true;
    }
    ZydisEncoderRequest request;
    if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(&inst, moved.ops, inst.operand_count_visible, &request))) {
        return false;
    }
    for (uint8_t i = 0; i < inst.operand_count_visible; ++i) {
        const ZydisDecodedOperand& op = moved.ops[i];
        if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || op.mem.base != ZYDIS_REGISTER_RIP) continue;
        ZyanU64 address = 0;
        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&inst, &op, moved.rip, &address))) return false;
        request.operands[i].mem.displacement = static_cast<ZyanI64>(address);
    }
    uint8_t encoded[ZYDIS_MAX_INSTRUCTION_LENGTH];
    ZyanUSize size = sizeof(encoded);
    if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstructionAbsolute(&request, encoded, &size, reinterpret_cast<ZyanU64>(c.getCurr())))) {
        return false;
    }
    c.db(encoded, size);
    return true;
}

uint16_t OperandRegMask(const ZydisDecodedOperand& op) {
    uint16_t mask = 0;
    if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        const int idx = ZydisRegToIdx(op.reg.value);
        if (idx >= 0) mask |= static_cast<uint16_t>(1u << idx);
    } else if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
        const int b = ZydisRegToIdx(op.mem.base);
        const int x = ZydisRegToIdx(op.mem.index);
        if (b >= 0) mask |= static_cast<uint16_t>(1u << b);
        if (x >= 0) mask |= static_cast<uint16_t>(1u << x);
    }
    return mask;
}

int PickScratch(uint16_t& used_mask) {
    // Prefer caller-saved regs (r11, r10, r9, r8, rax, rdx, rcx, rsi, rdi...) though we always save/restore.
    static constexpr int kOrder[15] = {11, 10, 9, 8, 0, 2, 1, 6, 7, 3, 5, 12, 13, 14, 15};
    for (int r : kOrder) {
        if ((used_mask & (1u << r)) == 0) {
            used_mask |= static_cast<uint16_t>(1u << r);
            return r;
        }
    }
    return -1;
}

// Validate that a memory operand can be emitted cleanly by Xbyak in 64-bit mode.
bool MemOperandSupported(const ZydisDecodedOperand& op) {
    if (op.type != ZYDIS_OPERAND_TYPE_MEMORY) return true;
    if (op.mem.segment == ZYDIS_REGISTER_FS || op.mem.segment == ZYDIS_REGISTER_GS) return false;
    if (op.mem.base != ZYDIS_REGISTER_NONE && op.mem.base != ZYDIS_REGISTER_RIP && !IsGpr64(op.mem.base)) {
        return false; // 32-bit address-size override
    }
    if (op.mem.index != ZYDIS_REGISTER_NONE && !IsGpr64(op.mem.index)) {
        return false;
    }
    return true;
}

struct PreparedMem {
    bool is_mem = false;
    bool uses_rip_or_abs = false;
    uint64_t abs_ea = 0;
    Xbyak::RegExp re;
};

bool PrepareMemOperand(const ZydisDecodedInstruction& inst, const ZydisDecodedOperand& op,
                       uintptr_t orig_rip, int64_t rsp_delta, PreparedMem* out) {
    out->is_mem = (op.type == ZYDIS_OPERAND_TYPE_MEMORY);
    if (!out->is_mem) return true;
    if (!MemOperandSupported(op)) return false;

    const int64_t raw_disp = op.mem.disp.value;

    if (op.mem.base == ZYDIS_REGISTER_RIP) {
        out->uses_rip_or_abs = true;
        out->abs_ea = orig_rip + inst.length + static_cast<uint64_t>(raw_disp);
        return true;
    }
    if (op.mem.base == ZYDIS_REGISTER_NONE && op.mem.index == ZYDIS_REGISTER_NONE) {
        out->uses_rip_or_abs = true;
        out->abs_ea = static_cast<uint64_t>(raw_disp);
        return true;
    }

    int64_t disp = raw_disp;
    Xbyak::RegExp re;
    if (op.mem.base != ZYDIS_REGISTER_NONE) {
        const int b = ZydisRegToIdx(op.mem.base);
        if (b < 0) return false;
        if (b == 4) disp += rsp_delta; // RSP shifted down by rsp_delta
        re = re + R64(b);
    }
    if (op.mem.index != ZYDIS_REGISTER_NONE) {
        const int x = ZydisRegToIdx(op.mem.index);
        if (x < 0) return false;
        const uint8_t scale = op.mem.scale ? op.mem.scale : 1;
        re = re + R64(x) * scale;
    }
    if (disp < INT32_MIN || disp > INT32_MAX) return false;
    if (disp != 0) {
        re = re + static_cast<int32_t>(disp);
    }
    out->uses_rip_or_abs = false;
    out->re = re;
    return true;
}

Xbyak::Address SizedAddr(const PreparedMem& pm, int addr_reg, uint32_t bits) {
    const Xbyak::RegExp expr = pm.uses_rip_or_abs ? Xbyak::RegExp(R64(addr_reg)) : pm.re;
    if (bits == 16) return Xbyak::util::word[expr];
    if (bits == 32) return Xbyak::util::dword[expr];
    return Xbyak::util::qword[expr];
}

void EmitLoadFromOp(Xbyak::CodeGenerator& c, int dst_idx, const ZydisDecodedOperand& op,
                    const PreparedMem& pm, int addr_reg, uint32_t bits) {
    if (!pm.is_mem) {
        const int src_idx = ZydisRegToIdx(op.reg.value);
        if (dst_idx == src_idx && bits != 32) return;
        if (bits == 16) c.mov(R16(dst_idx), R16(src_idx));
        else if (bits == 32) c.mov(R32(dst_idx), R32(src_idx));
        else c.mov(R64(dst_idx), R64(src_idx));
        return;
    }
    if (pm.uses_rip_or_abs) {
        c.mov(R64(addr_reg), pm.abs_ea);
    }
    const Xbyak::Address addr = SizedAddr(pm, addr_reg, bits);
    if (bits == 16) c.mov(R16(dst_idx), addr);
    else if (bits == 32) c.mov(R32(dst_idx), addr);
    else c.mov(R64(dst_idx), addr);
}

struct LowerOpDesc {
    const ZydisDecodedInstruction* inst;
    const ZydisDecodedOperand* ops;
    uintptr_t orig_rip;
    bool has_bextr_const = false;
    uint32_t bextr_const_ctrl = 0;
};

// EXTRQ and INSERTQ (SSE4a, which only AMD processors have) with the field's length and place in the
// instruction. The forms that take them from a register are left to the exception handler. Legacy SSE
// instructions, because like the originals they leave the upper half of a YMM register alone.
bool EmitSse4a(Xbyak::CodeGenerator& c, const ZydisDecodedInstruction& inst, const ZydisDecodedOperand* ops) {
    const bool insert = inst.mnemonic == ZYDIS_MNEMONIC_INSERTQ;
    const int first_imm = insert ? 2 : 1;
    if (inst.operand_count_visible != first_imm + 2) return false;
    for (int i = 0; i < first_imm + 2; ++i) {
        if (ops[i].type != (i < first_imm ? ZYDIS_OPERAND_TYPE_REGISTER : ZYDIS_OPERAND_TYPE_IMMEDIATE)) return false;
    }
    int length = static_cast<int>(ops[first_imm].imm.value.u & 63);
    const int index = static_cast<int>(ops[first_imm + 1].imm.value.u & 63);
    if (length == 0) length = 64;
    const int above = 64 - length - index;
    if (above < 0) return false; // undefined
    const int dst = ops[0].reg.value - ZYDIS_REGISTER_XMM0;
    if (dst < 0 || dst > 15) return false;
    const Xbyak::Xmm d(dst);
    if (!insert) {
        if (above != 0) c.psllq(d, above);
        if (length != 64) c.psrlq(d, 64 - length);
        return true;
    }
    const int src = ops[1].reg.value - ZYDIS_REGISTER_XMM0;
    if (src < 0 || src > 15) return false;
    int spare = 0;
    while (spare == dst || spare == src) ++spare;
    const Xbyak::Xmm t(spare);
    constexpr int32_t frame = kRedZone + 16;
    c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp - frame]);
    c.movdqu(Xbyak::util::xword[Xbyak::util::rsp], t);
    // The bits of the field that change, and only those.
    c.movq(t, Xbyak::Xmm(src));
    if (index != 0) c.psllq(t, index);
    c.pxor(t, d);
    c.movq(t, t);
    if (above != 0) c.psllq(t, above);
    if (length != 64) c.psrlq(t, 64 - length);
    if (index != 0) c.psllq(t, index);
    c.pxor(d, t);
    c.movdqu(t, Xbyak::util::xword[Xbyak::util::rsp]);
    c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp + frame]);
    return true;
}

// Emits the lowered x86-64 sequence for ONE guest instruction into `c` (leaves RSP restored and
// exact architectural result + EFLAGS intact, ready for either another lowered op or return jump).
bool EmitLoweredOp(Xbyak::CodeGenerator& c, const LowerOpDesc& op) {
    const ZydisDecodedInstruction& inst = *op.inst;
    const ZydisDecodedOperand* ops = op.ops;
    if (inst.mnemonic == ZYDIS_MNEMONIC_EXTRQ || inst.mnemonic == ZYDIS_MNEMONIC_INSERTQ) {
        return EmitSse4a(c, inst, ops);
    }
    const uintptr_t orig_rip = op.orig_rip;
    const bool has_bextr_const = op.has_bextr_const;
    const uint32_t bextr_const_ctrl = op.bextr_const_ctrl;

    // Mask of registers used by the guest instruction (plus RSP=4 always reserved).
    uint16_t used = (1u << 4);
    for (uint8_t i = 0; i < inst.operand_count_visible; ++i) {
        used |= OperandRegMask(ops[i]);
    }

    const auto m = inst.mnemonic;
    if (m == ZYDIS_MNEMONIC_LZCNT || m == ZYDIS_MNEMONIC_TZCNT) {
        if (inst.operand_count_visible < 2 || ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;
        const uint32_t bits = ops[0].size;
        if (bits != 16 && bits != 32 && bits != 64) return false;
        if (!MemOperandSupported(ops[1])) return false;
        const int dst = ZydisRegToIdx(ops[0].reg.value);
        if (dst < 0) return false;

        uint16_t alloc = used;
        const int tmp = PickScratch(alloc);
        if (tmp < 0) return false;
        const int64_t frame = kRedZone + 8;

        PreparedMem pm{};
        if (!PrepareMemOperand(inst, ops[1], orig_rip, frame, &pm)) return false;

        int addr_reg = -1;
        int64_t actual_frame = frame;
        if (pm.uses_rip_or_abs) {
            addr_reg = PickScratch(alloc);
            if (addr_reg < 0) return false;
            actual_frame = kRedZone + 16;
            if (!PrepareMemOperand(inst, ops[1], orig_rip, actual_frame, &pm)) return false;
        }

        c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp - static_cast<int32_t>(actual_frame)]);
        c.mov(Xbyak::util::qword[Xbyak::util::rsp], R64(tmp));
        if (addr_reg >= 0) {
            c.mov(Xbyak::util::qword[Xbyak::util::rsp + 8], R64(addr_reg));
            c.mov(R64(addr_reg), pm.abs_ea);
        }

        const uint32_t bit_for_cf = (bits == 64) ? 6u : (bits == 32 ? 5u : 4u);
        if (m == ZYDIS_MNEMONIC_LZCNT) {
            const uint32_t zero_pre_xor = (bits * 2u) - 1u;
            const uint32_t xor_imm = bits - 1u;
            if (bits == 16) {
                c.mov(R16(tmp), static_cast<uint16_t>(zero_pre_xor));
                if (pm.is_mem) c.bsr(R16(dst), SizedAddr(pm, addr_reg, 16));
                else c.bsr(R16(dst), R16(ZydisRegToIdx(ops[1].reg.value)));
                c.cmovz(R16(dst), R16(tmp));
                c.xor_(R16(dst), static_cast<uint8_t>(xor_imm));
                c.bt(R16(dst), static_cast<uint8_t>(bit_for_cf));
            } else if (bits == 32) {
                c.mov(R32(tmp), zero_pre_xor);
                if (pm.is_mem) c.bsr(R32(dst), SizedAddr(pm, addr_reg, 32));
                else c.bsr(R32(dst), R32(ZydisRegToIdx(ops[1].reg.value)));
                c.cmovz(R32(dst), R32(tmp));
                c.xor_(R32(dst), static_cast<uint8_t>(xor_imm));
                c.bt(R32(dst), static_cast<uint8_t>(bit_for_cf));
            } else {
                c.mov(R32(tmp), zero_pre_xor);
                if (pm.is_mem) c.bsr(R64(dst), SizedAddr(pm, addr_reg, 64));
                else c.bsr(R64(dst), R64(ZydisRegToIdx(ops[1].reg.value)));
                c.cmovz(R64(dst), R64(tmp));
                c.xor_(R64(dst), static_cast<uint8_t>(xor_imm));
                c.bt(R64(dst), static_cast<uint8_t>(bit_for_cf));
            }
        } else { // TZCNT
            if (bits == 16) {
                c.mov(R16(tmp), static_cast<uint16_t>(bits));
                if (pm.is_mem) c.bsf(R16(dst), SizedAddr(pm, addr_reg, 16));
                else c.bsf(R16(dst), R16(ZydisRegToIdx(ops[1].reg.value)));
                c.cmovz(R16(dst), R16(tmp));
                c.test(R16(dst), R16(dst));
                c.bt(R16(dst), static_cast<uint8_t>(bit_for_cf));
            } else if (bits == 32) {
                c.mov(R32(tmp), bits);
                if (pm.is_mem) c.bsf(R32(dst), SizedAddr(pm, addr_reg, 32));
                else c.bsf(R32(dst), R32(ZydisRegToIdx(ops[1].reg.value)));
                c.cmovz(R32(dst), R32(tmp));
                c.test(R32(dst), R32(dst));
                c.bt(R32(dst), static_cast<uint8_t>(bit_for_cf));
            } else {
                c.mov(R32(tmp), bits);
                if (pm.is_mem) c.bsf(R64(dst), SizedAddr(pm, addr_reg, 64));
                else c.bsf(R64(dst), R64(ZydisRegToIdx(ops[1].reg.value)));
                c.cmovz(R64(dst), R64(tmp));
                c.test(R64(dst), R64(dst));
                c.bt(R64(dst), static_cast<uint8_t>(bit_for_cf));
            }
        }

        if (addr_reg >= 0) c.mov(R64(addr_reg), Xbyak::util::qword[Xbyak::util::rsp + 8]);
        c.mov(R64(tmp), Xbyak::util::qword[Xbyak::util::rsp]);
        c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp + static_cast<int32_t>(actual_frame)]);
        return true;
    }

    if (m == ZYDIS_MNEMONIC_MOVBE) {
        if (inst.operand_count_visible < 2) return false;
        const uint32_t bits = ops[0].size;
        if (bits != 16 && bits != 32 && bits != 64) return false;

        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const int dst = ZydisRegToIdx(ops[0].reg.value);
            if (dst < 0 || !MemOperandSupported(ops[1])) return false;
            PreparedMem pm{};
            if (!PrepareMemOperand(inst, ops[1], orig_rip, 0, &pm)) return false;

            if (bits == 32 || bits == 64) {
                if (!pm.uses_rip_or_abs) {
                    if (bits == 32) {
                        c.mov(R32(dst), SizedAddr(pm, -1, 32));
                        c.bswap(R32(dst));
                    } else {
                        c.mov(R64(dst), SizedAddr(pm, -1, 64));
                        c.bswap(R64(dst));
                    }
                } else {
                    c.mov(R64(dst), pm.abs_ea);
                    if (bits == 32) {
                        c.mov(R32(dst), Xbyak::util::dword[R64(dst)]);
                        c.bswap(R32(dst));
                    } else {
                        c.mov(R64(dst), Xbyak::util::qword[R64(dst)]);
                        c.bswap(R64(dst));
                    }
                }
            } else {
                const bool save_rax = (dst != 0);
                uint16_t alloc = used | 1u;
                const int addr_reg = pm.uses_rip_or_abs ? PickScratch(alloc) : -1;
                if (pm.uses_rip_or_abs && addr_reg < 0) return false;
                const int slots = (save_rax ? 1 : 0) + (addr_reg >= 0 ? 1 : 0);
                const int64_t frame = slots ? static_cast<int64_t>(kRedZone + 8 * slots) : 0;
                if (!PrepareMemOperand(inst, ops[1], orig_rip, frame, &pm)) return false;

                if (frame) c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp - static_cast<int32_t>(frame)]);
                int off = 0;
                if (save_rax) { c.mov(Xbyak::util::qword[Xbyak::util::rsp + off], Xbyak::util::rax); off += 8; }
                if (addr_reg >= 0) {
                    c.mov(Xbyak::util::qword[Xbyak::util::rsp + off], R64(addr_reg));
                    c.mov(R64(addr_reg), pm.abs_ea);
                }
                c.mov(Xbyak::util::ax, SizedAddr(pm, addr_reg, 16));
                c.xchg(Xbyak::util::al, Xbyak::util::ah);
                if (dst != 0) c.mov(R16(dst), Xbyak::util::ax);
                off = 0;
                if (save_rax) { c.mov(Xbyak::util::rax, Xbyak::util::qword[Xbyak::util::rsp + off]); off += 8; }
                if (addr_reg >= 0) c.mov(R64(addr_reg), Xbyak::util::qword[Xbyak::util::rsp + off]);
                if (frame) c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp + static_cast<int32_t>(frame)]);
            }
            return true;
        }
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const int src = ZydisRegToIdx(ops[1].reg.value);
            if (src < 0 || !MemOperandSupported(ops[0])) return false;
            const uint16_t mem_regs = OperandRegMask(ops[0]);

            PreparedMem pm{};
            if (!PrepareMemOperand(inst, ops[0], orig_rip, 0, &pm)) return false;

            if (bits == 64 && !pm.uses_rip_or_abs && ((mem_regs & (1u << src)) == 0)) {
                c.bswap(R64(src));
                c.mov(SizedAddr(pm, -1, 64), R64(src));
                c.bswap(R64(src));
            } else if (bits == 32 || bits == 64) {
                uint16_t alloc = used;
                const int tmp = PickScratch(alloc);
                const int addr_reg = pm.uses_rip_or_abs ? PickScratch(alloc) : -1;
                if (tmp < 0 || (pm.uses_rip_or_abs && addr_reg < 0)) return false;
                const int64_t frame = static_cast<int64_t>(kRedZone + (addr_reg >= 0 ? 16 : 8));
                if (!PrepareMemOperand(inst, ops[0], orig_rip, frame, &pm)) return false;

                c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp - static_cast<int32_t>(frame)]);
                c.mov(Xbyak::util::qword[Xbyak::util::rsp], R64(tmp));
                if (addr_reg >= 0) {
                    c.mov(Xbyak::util::qword[Xbyak::util::rsp + 8], R64(addr_reg));
                    c.mov(R64(addr_reg), pm.abs_ea);
                }
                if (bits == 32) {
                    c.mov(R32(tmp), R32(src));
                    c.bswap(R32(tmp));
                    c.mov(SizedAddr(pm, addr_reg, 32), R32(tmp));
                } else {
                    c.mov(R64(tmp), R64(src));
                    c.bswap(R64(tmp));
                    c.mov(SizedAddr(pm, addr_reg, 64), R64(tmp));
                }
                if (addr_reg >= 0) c.mov(R64(addr_reg), Xbyak::util::qword[Xbyak::util::rsp + 8]);
                c.mov(R64(tmp), Xbyak::util::qword[Xbyak::util::rsp]);
                c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp + static_cast<int32_t>(frame)]);
            } else {
                uint16_t alloc = used | 1u;
                const int addr_reg = pm.uses_rip_or_abs ? PickScratch(alloc) : -1;
                const bool mem_uses_rax = (mem_regs & 1u) != 0;
                const int ea_reg = (addr_reg >= 0) ? addr_reg : (mem_uses_rax ? PickScratch(alloc) : -1);
                if ((pm.uses_rip_or_abs || mem_uses_rax) && ea_reg < 0) return false;

                const int64_t frame = static_cast<int64_t>(kRedZone + (ea_reg >= 0 ? 16 : 8));
                if (!PrepareMemOperand(inst, ops[0], orig_rip, frame, &pm)) return false;

                c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp - static_cast<int32_t>(frame)]);
                c.mov(Xbyak::util::qword[Xbyak::util::rsp], Xbyak::util::rax);
                if (ea_reg >= 0) {
                    c.mov(Xbyak::util::qword[Xbyak::util::rsp + 8], R64(ea_reg));
                    if (pm.uses_rip_or_abs) c.mov(R64(ea_reg), pm.abs_ea);
                    else c.lea(R64(ea_reg), Xbyak::util::ptr[pm.re]);
                }
                if (src != 0) c.mov(Xbyak::util::ax, R16(src));
                c.xchg(Xbyak::util::al, Xbyak::util::ah);
                if (ea_reg >= 0) c.mov(Xbyak::util::word[R64(ea_reg)], Xbyak::util::ax);
                else c.mov(SizedAddr(pm, -1, 16), Xbyak::util::ax);
                if (ea_reg >= 0) c.mov(R64(ea_reg), Xbyak::util::qword[Xbyak::util::rsp + 8]);
                c.mov(Xbyak::util::rax, Xbyak::util::qword[Xbyak::util::rsp]);
                c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp + static_cast<int32_t>(frame)]);
            }
            return true;
        }
        return false;
    }

    if (m == ZYDIS_MNEMONIC_ANDN) {
        if (inst.operand_count_visible < 3 || ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            ops[1].type != ZYDIS_OPERAND_TYPE_REGISTER) {
            return false;
        }
        const uint32_t bits = ops[0].size;
        if (bits != 32 && bits != 64) return false;
        if (!MemOperandSupported(ops[2])) return false;
        const int dst = ZydisRegToIdx(ops[0].reg.value);
        const int src1 = ZydisRegToIdx(ops[1].reg.value);
        if (dst < 0 || src1 < 0) return false;
        const uint16_t src2_regs = OperandRegMask(ops[2]);

        PreparedMem pm{};
        if (!PrepareMemOperand(inst, ops[2], orig_rip, 0, &pm)) return false;

        if (((src2_regs & (1u << dst)) == 0) && !pm.uses_rip_or_abs) {
            if (bits == 32) {
                c.mov(R32(dst), R32(src1));
                c.not_(R32(dst));
                if (pm.is_mem) c.and_(R32(dst), SizedAddr(pm, -1, 32));
                else c.and_(R32(dst), R32(ZydisRegToIdx(ops[2].reg.value)));
            } else {
                if (dst != src1) c.mov(R64(dst), R64(src1));
                c.not_(R64(dst));
                if (pm.is_mem) c.and_(R64(dst), SizedAddr(pm, -1, 64));
                else c.and_(R64(dst), R64(ZydisRegToIdx(ops[2].reg.value)));
            }
        } else {
            uint16_t alloc = used;
            const int tmp = PickScratch(alloc);
            const int addr_reg = pm.uses_rip_or_abs ? PickScratch(alloc) : -1;
            if (tmp < 0 || (pm.uses_rip_or_abs && addr_reg < 0)) return false;
            const int64_t frame = static_cast<int64_t>(kRedZone + (addr_reg >= 0 ? 16 : 8));
            if (!PrepareMemOperand(inst, ops[2], orig_rip, frame, &pm)) return false;

            c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp - static_cast<int32_t>(frame)]);
            c.mov(Xbyak::util::qword[Xbyak::util::rsp], R64(tmp));
            if (addr_reg >= 0) {
                c.mov(Xbyak::util::qword[Xbyak::util::rsp + 8], R64(addr_reg));
                c.mov(R64(addr_reg), pm.abs_ea);
            }
            if (bits == 32) {
                c.mov(R32(tmp), R32(src1));
                c.not_(R32(tmp));
                if (pm.is_mem) c.and_(R32(tmp), SizedAddr(pm, addr_reg, 32));
                else c.and_(R32(tmp), R32(ZydisRegToIdx(ops[2].reg.value)));
                c.mov(R32(dst), R32(tmp));
            } else {
                c.mov(R64(tmp), R64(src1));
                c.not_(R64(tmp));
                if (pm.is_mem) c.and_(R64(tmp), SizedAddr(pm, addr_reg, 64));
                else c.and_(R64(tmp), R64(ZydisRegToIdx(ops[2].reg.value)));
                c.mov(R64(dst), R64(tmp));
            }
            if (addr_reg >= 0) c.mov(R64(addr_reg), Xbyak::util::qword[Xbyak::util::rsp + 8]);
            c.mov(R64(tmp), Xbyak::util::qword[Xbyak::util::rsp]);
            c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp + static_cast<int32_t>(frame)]);
        }
        return true;
    }

    if (m == ZYDIS_MNEMONIC_BLSR || m == ZYDIS_MNEMONIC_BLSI || m == ZYDIS_MNEMONIC_BLSMSK) {
        if (inst.operand_count_visible < 2 || ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;
        const uint32_t bits = ops[0].size;
        if (bits != 32 && bits != 64) return false;
        if (!MemOperandSupported(ops[1])) return false;
        const int dst = ZydisRegToIdx(ops[0].reg.value);
        if (dst < 0) return false;

        uint16_t alloc = used;
        const int tmp = PickScratch(alloc);
        if (tmp < 0) return false;

        PreparedMem pm{};
        if (!PrepareMemOperand(inst, ops[1], orig_rip, 0, &pm)) return false;
        const int addr_reg = pm.uses_rip_or_abs ? PickScratch(alloc) : -1;
        if (pm.uses_rip_or_abs && addr_reg < 0) return false;

        const int64_t frame = static_cast<int64_t>(kRedZone + (addr_reg >= 0 ? 16 : 8));
        if (!PrepareMemOperand(inst, ops[1], orig_rip, frame, &pm)) return false;

        c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp - static_cast<int32_t>(frame)]);
        c.mov(Xbyak::util::qword[Xbyak::util::rsp], R64(tmp));
        if (addr_reg >= 0) c.mov(Xbyak::util::qword[Xbyak::util::rsp + 8], R64(addr_reg));

        EmitLoadFromOp(c, tmp, ops[1], pm, addr_reg, bits);

        Xbyak::Label lbl_zero, lbl_done;
        if (m == ZYDIS_MNEMONIC_BLSR) {
            if (bits == 32) {
                c.test(R32(tmp), R32(tmp));
                c.jz(lbl_zero);
                c.lea(R32(dst), Xbyak::util::ptr[R64(tmp) - 1]);
                c.and_(R32(dst), R32(tmp));
                c.jmp(lbl_done);
                c.L(lbl_zero);
                c.xor_(R32(dst), R32(dst));
                c.stc();
                c.L(lbl_done);
            } else {
                c.test(R64(tmp), R64(tmp));
                c.jz(lbl_zero);
                c.lea(R64(dst), Xbyak::util::ptr[R64(tmp) - 1]);
                c.and_(R64(dst), R64(tmp));
                c.jmp(lbl_done);
                c.L(lbl_zero);
                c.xor_(R32(dst), R32(dst));
                c.stc();
                c.L(lbl_done);
            }
        } else if (m == ZYDIS_MNEMONIC_BLSI) {
            if (bits == 32) {
                c.mov(R32(dst), R32(tmp));
                c.neg(R32(dst));
                c.and_(R32(dst), R32(tmp));
                c.jz(lbl_done);
                c.stc();
                c.L(lbl_done);
            } else {
                c.mov(R64(dst), R64(tmp));
                c.neg(R64(dst));
                c.and_(R64(dst), R64(tmp));
                c.jz(lbl_done);
                c.stc();
                c.L(lbl_done);
            }
        } else {
            if (bits == 32) {
                c.test(R32(tmp), R32(tmp));
                c.jz(lbl_zero);
                c.lea(R32(dst), Xbyak::util::ptr[R64(tmp) - 1]);
                c.xor_(R32(dst), R32(tmp));
                c.jmp(lbl_done);
                c.L(lbl_zero);
                c.mov(R32(dst), 0xFFFFFFFFu);
                c.or_(R32(dst), R32(dst));
                c.stc();
                c.L(lbl_done);
            } else {
                c.test(R64(tmp), R64(tmp));
                c.jz(lbl_zero);
                c.lea(R64(dst), Xbyak::util::ptr[R64(tmp) - 1]);
                c.xor_(R64(dst), R64(tmp));
                c.jmp(lbl_done);
                c.L(lbl_zero);
                c.mov(R64(dst), -1);
                c.or_(R64(dst), R64(dst));
                c.stc();
                c.L(lbl_done);
            }
        }

        if (addr_reg >= 0) c.mov(R64(addr_reg), Xbyak::util::qword[Xbyak::util::rsp + 8]);
        c.mov(R64(tmp), Xbyak::util::qword[Xbyak::util::rsp]);
        c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp + static_cast<int32_t>(frame)]);
        return true;
    }

    if (m == ZYDIS_MNEMONIC_BEXTR) {
        if (inst.operand_count_visible < 3 || ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            ops[2].type != ZYDIS_OPERAND_TYPE_REGISTER) {
            return false;
        }
        const uint32_t bits = ops[0].size;
        if (bits != 32 && bits != 64) return false;
        if (!MemOperandSupported(ops[1])) return false;
        const int dst = ZydisRegToIdx(ops[0].reg.value);
        const int src2 = ZydisRegToIdx(ops[2].reg.value);
        if (dst < 0 || src2 < 0) return false;

        PreparedMem fast_pm{};
        if (has_bextr_const && PrepareMemOperand(inst, ops[1], orig_rip, 0, &fast_pm) && !fast_pm.uses_rip_or_abs) {
            const uint32_t start = bextr_const_ctrl & 0xFFu;
            const uint32_t len = (bextr_const_ctrl >> 8) & 0xFFu;
            if (start >= bits || len == 0) {
                c.xor_(R32(dst), R32(dst));
            } else {
                EmitLoadFromOp(c, dst, ops[1], fast_pm, -1, bits);
                if (bits == 32) {
                    if (start > 0) c.shr(R32(dst), static_cast<uint8_t>(start));
                    if (len < 32) c.and_(R32(dst), (1u << len) - 1u);
                    else c.test(R32(dst), R32(dst));
                } else {
                    if (start > 0) c.shr(R64(dst), static_cast<uint8_t>(start));
                    if (len < 31) {
                        c.and_(R64(dst), static_cast<uint32_t>((1u << len) - 1u));
                    } else if (len < 64) {
                        const uint8_t trim = static_cast<uint8_t>(64u - len);
                        c.shl(R64(dst), trim);
                        c.shr(R64(dst), trim);
                        c.test(R64(dst), R64(dst));
                    } else {
                        c.test(R64(dst), R64(dst));
                    }
                }
            }
            return true;
        }

        uint16_t alloc = used | (1u << 1);
        const int tmp0 = PickScratch(alloc);
        const int tmp1 = PickScratch(alloc);
        if (tmp0 < 0 || tmp1 < 0) return false;

        const int64_t frame = kRedZone + 24;
        PreparedMem pm{};
        if (!PrepareMemOperand(inst, ops[1], orig_rip, frame, &pm)) return false;

        c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp - static_cast<int32_t>(frame)]);
        c.mov(Xbyak::util::qword[Xbyak::util::rsp + 0], Xbyak::util::rcx);
        c.mov(Xbyak::util::qword[Xbyak::util::rsp + 8], R64(tmp0));
        c.mov(Xbyak::util::qword[Xbyak::util::rsp + 16], R64(tmp1));

        EmitLoadFromOp(c, tmp0, ops[1], pm, tmp1, bits);
        c.mov(R32(tmp1), R32(src2));

        Xbyak::Label lbl_zero, lbl_store;
        c.movzx(Xbyak::util::ecx, R16(tmp1));
        c.and_(Xbyak::util::ecx, 0xFF);
        c.cmp(Xbyak::util::ecx, bits);
        c.jae(lbl_zero);
        if (bits == 32) c.shr(R32(tmp0), Xbyak::util::cl);
        else c.shr(R64(tmp0), Xbyak::util::cl);

        c.shr(R32(tmp1), 8);
        c.and_(R32(tmp1), 0xFF);
        c.test(R32(tmp1), R32(tmp1));
        c.jz(lbl_zero);
        c.cmp(R32(tmp1), bits);
        c.jae(lbl_store);

        c.mov(Xbyak::util::ecx, R32(tmp1));
        if (bits == 32) {
            c.mov(R32(tmp1), 1);
            c.shl(R32(tmp1), Xbyak::util::cl);
            c.dec(R32(tmp1));
            c.and_(R32(tmp0), R32(tmp1));
        } else {
            c.mov(R64(tmp1), 1);
            c.shl(R64(tmp1), Xbyak::util::cl);
            c.dec(R64(tmp1));
            c.and_(R64(tmp0), R64(tmp1));
        }
        c.jmp(lbl_store);

        c.L(lbl_zero);
        c.xor_(R32(tmp0), R32(tmp0));

        c.L(lbl_store);
        c.mov(Xbyak::util::rcx, Xbyak::util::qword[Xbyak::util::rsp + 0]);
        if (bits == 32) {
            c.mov(R32(dst), R32(tmp0));
            c.test(R32(dst), R32(dst));
        } else {
            c.mov(R64(dst), R64(tmp0));
            c.test(R64(dst), R64(dst));
        }
        c.mov(R64(tmp0), Xbyak::util::qword[Xbyak::util::rsp + 8]);
        c.mov(R64(tmp1), Xbyak::util::qword[Xbyak::util::rsp + 16]);
        c.lea(Xbyak::util::rsp, Xbyak::util::ptr[Xbyak::util::rsp + static_cast<int32_t>(frame)]);
        return true;
    }

    return false;
}

// Emits, near the image, the moved instructions of `before`, then the lowered ones of `run`, then
// `tail`, and a jump to `ret_addr`. 0 if that cannot be done.
uintptr_t EmitStub(Image& image, std::span<const MovedInstruction> before, std::span<const LowerOpDesc> run,
                   const FuseTail& tail, uintptr_t ret_addr) {
    const size_t max_buf = 512 * run.size() + 32 * before.size() + 64;
    const size_t aligned = (image.arena_used + 15u) & ~size_t(15u);
    if (image.arena == nullptr || aligned + max_buf > image.arena_size) return 0;
    uint8_t* const stub = image.arena + aligned;
    if (!FitsRel32(ret_addr, reinterpret_cast<uintptr_t>(stub)) ||
        !FitsRel32(ret_addr, reinterpret_cast<uintptr_t>(stub) + max_buf)) {
        return 0;
    }
    try {
        Xbyak::CodeGenerator c(max_buf, stub);
        for (const auto& moved : before) {
            if (!EmitMoved(c, moved)) return 0;
        }
        for (const auto& op : run) {
            if (!EmitLoweredOp(c, op)) return 0;
        }
        const auto reaches = [&](uintptr_t target) {
            return FitsRel32(reinterpret_cast<uintptr_t>(c.getCurr()) + 6, target);
        };
        if (tail.kind == FuseTailKind::Moved && !EmitMoved(c, tail.moved)) return 0;
        if (tail.kind == FuseTailKind::Ret) {
            c.ret();
        } else if (tail.kind == FuseTailKind::JmpRel) {
            if (!reaches(tail.branch_target)) return 0;
            EmitJmpRel32(c, tail.branch_target);
        } else {
            if (tail.kind == FuseTailKind::JccRel) {
                if (!reaches(tail.branch_target)) return 0;
                EmitJccRel32(c, tail.jcc_cc, tail.branch_target);
            }
            if (!reaches(ret_addr)) return 0;
            EmitJmpRel32(c, ret_addr);
        }
        c.ready();
        image.arena_used = aligned + c.getSize();
        return reinterpret_cast<uintptr_t>(stub);
    } catch (...) {
        return 0;
    }
}

// ============================================================================
// Trampoline Arena Allocation within +-2 GiB of Guest Image
// ============================================================================

uint8_t* AllocNearImage(uintptr_t image_base, uint64_t image_size, size_t want_size) {
    const uintptr_t gran = 65536;
    const uintptr_t max_dist = 0x70000000ull; // stay well inside +-2 GiB

    auto try_range = [&](uintptr_t lo, uintptr_t hi) -> uint8_t* {
        uintptr_t cur = (lo + gran - 1) & ~(gran - 1);
        while (cur + want_size <= hi) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<void*>(cur), &mbi, sizeof(mbi))) break;
            if (mbi.State == MEM_FREE) {
                const uintptr_t reg_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                const uintptr_t aligned = (cur + gran - 1) & ~(gran - 1);
                if (aligned + want_size <= reg_end && aligned + want_size <= hi) {
                    void* p = VirtualAlloc(reinterpret_cast<void*>(aligned), want_size,
                                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                    if (p) return static_cast<uint8_t*>(p);
                }
            }
            const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            if (next <= cur) break;
            cur = (next + gran - 1) & ~(gran - 1);
        }
        return nullptr;
    };

    // Prefer right after the guest image (keeps everything below 1 TiB too).
    const uintptr_t after = image_base + image_size;
    if (after < UINTPTR_MAX - max_dist) {
        if (uint8_t* p = try_range(after, after + max_dist)) return p;
    }
    // Otherwise search below the guest image.
    const uintptr_t min_addr = 0x10000000ull;
    const uintptr_t lo = (image_base > max_dist + min_addr) ? (image_base - max_dist) : min_addr;
    if (image_base > lo + want_size) {
        if (uint8_t* p = try_range(lo, image_base)) return p;
    }
    return nullptr;
}

// ============================================================================
// CFG-Guided Disassembly & Rewriting
// ============================================================================

bool InExecRanges(const std::vector<ExecRange>& ranges, uint64_t off) {
    for (const auto& r : ranges) {
        if (off >= r.start && off < r.end) return true;
    }
    return false;
}

bool IsPrivilegedOrInvalid(const ZydisDecodedInstruction& inst) {
    if (inst.mnemonic == ZYDIS_MNEMONIC_RDTSC || inst.mnemonic == ZYDIS_MNEMONIC_RDTSCP ||
        inst.mnemonic == ZYDIS_MNEMONIC_XGETBV) {
        return false; // ordinary code goes on after them
    }
    switch (inst.meta.category) {
    case ZYDIS_CATEGORY_SYSTEM:
    case ZYDIS_CATEGORY_IO:
    case ZYDIS_CATEGORY_IOSTRINGOP:
    case ZYDIS_CATEGORY_INTERRUPT:
    case ZYDIS_CATEGORY_SEGOP:
        return true;
    default:
        break;
    }
    switch (inst.mnemonic) {
    case ZYDIS_MNEMONIC_HLT:
    case ZYDIS_MNEMONIC_CLI:
    case ZYDIS_MNEMONIC_STI:
    case ZYDIS_MNEMONIC_IN:
    case ZYDIS_MNEMONIC_OUT:
    case ZYDIS_MNEMONIC_INSB:
    case ZYDIS_MNEMONIC_INSW:
    case ZYDIS_MNEMONIC_INSD:
    case ZYDIS_MNEMONIC_OUTSB:
    case ZYDIS_MNEMONIC_OUTSW:
    case ZYDIS_MNEMONIC_OUTSD:
    case ZYDIS_MNEMONIC_ARPL:
    case ZYDIS_MNEMONIC_BOUND:
    case ZYDIS_MNEMONIC_INTO:
    case ZYDIS_MNEMONIC_IRET:
    case ZYDIS_MNEMONIC_IRETD:
    case ZYDIS_MNEMONIC_IRETQ:
        return true;
    default:
        return false;
    }
}

// How many bytes from `off` on may be decoded: none beyond its range (ranges need not touch).
size_t DecodableBytes(const std::vector<ExecRange>& ranges, uint64_t off) {
    for (const auto& r : ranges) {
        if (off >= r.start && off < r.end) return std::min<size_t>(15, static_cast<size_t>(r.end - off));
    }
    return 0;
}

// Validates that `off` begins a plausible x86-64 basic block (used only for speculative LEA targets).
bool ValidateCodeTarget(const ZydisDecoder& dec, const unsigned char* image,
                        const std::vector<ExecRange>& ranges, uint64_t off) {
    if (!InExecRanges(ranges, off)) return false;
    uint64_t cur = off;
    ZydisDecodedInstruction inst{};
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
    for (int steps = 0; steps < 6; ++steps) {
        if (!InExecRanges(ranges, cur)) return false;
        const size_t avail = DecodableBytes(ranges, cur);
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, image + cur, avail, &inst, ops))) return false;
        if (IsPrivilegedOrInvalid(inst)) return false;
        if (inst.mnemonic == ZYDIS_MNEMONIC_INT3 || inst.mnemonic == ZYDIS_MNEMONIC_UD2) return false;
        if (inst.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE || inst.mnemonic == ZYDIS_MNEMONIC_RET) {
            return steps >= 1; // short valid thunk/stub
        }
        cur += inst.length;
    }
    return true;
}

bool CanMove(const ZydisDecodedInstruction& next,
                        bool need_bmi1, bool need_movbe, bool need_lzcnt, bool need_sse4a) {
    if (next.length == 0 || next.length > 15) return false;
    if (IsPrivilegedOrInvalid(next)) return false;
    if (next.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE) return false;
    if (next.mnemonic == ZYDIS_MNEMONIC_RET || next.mnemonic == ZYDIS_MNEMONIC_CALL ||
        next.mnemonic == ZYDIS_MNEMONIC_JMP || next.mnemonic == ZYDIS_MNEMONIC_UD2 ||
        next.mnemonic == ZYDIS_MNEMONIC_INT3 || next.mnemonic == ZYDIS_MNEMONIC_SYSCALL) {
        return false;
    }
    // Never fuse another unsupported instruction or SSE4a instruction.
    if (ClassifyMnemonic(next.mnemonic, need_bmi1, need_movbe, need_lzcnt, need_sse4a) >= 0) return false;
    if (next.meta.isa_set == ZYDIS_ISA_SET_SSE4A) return false;
    return true;
}

// ============================================================================
// VEH #UD Emulation
// ============================================================================

bool EmulateInstruction(CONTEXT* c, const ZydisDecodedInstruction& inst,
                        const ZydisDecodedOperand* ops, uintptr_t rip) {
    const auto m = inst.mnemonic;
    const int slot = ClassifyMnemonic(m, true, true, true, false); // the runtime has EXTRQ and INSERTQ
    if (slot < 0) return false;

    if (m == ZYDIS_MNEMONIC_LZCNT || m == ZYDIS_MNEMONIC_TZCNT) {
        if (inst.operand_count_visible < 2 || ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;
        const uint32_t bits = ops[0].size;
        uint64_t src = 0;
        if (!ReadOperandValue(c, inst, ops[1], rip, bits, &src)) return false;
        const uint32_t res = (m == ZYDIS_MNEMONIC_LZCNT) ? CountLz(src, bits) : CountTz(src, bits);
        WriteRegValue(c, ops[0].reg.value, bits, res);
        uint64_t fl = c->EFlags & ~(kEflagsCf | kEflagsZf);
        if (src == 0) fl |= kEflagsCf;
        if (res == 0) fl |= kEflagsZf;
        c->EFlags = static_cast<DWORD>(fl);
    } else if (m == ZYDIS_MNEMONIC_MOVBE) {
        if (inst.operand_count_visible < 2) return false;
        const uint32_t bits = ops[0].size;
        if (bits != 16 && bits != 32 && bits != 64) return false;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t v = 0;
            if (!ReadOperandValue(c, inst, ops[1], rip, bits, &v)) return false;
            WriteRegValue(c, ops[0].reg.value, bits, ByteSwap(v, bits));
        } else if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            uint64_t ea = 0;
            if (!CalcMemEa(c, inst, ops[0], rip, &ea)) return false;
            const uint64_t swapped = ByteSwap(ReadRegValue(c, ops[1].reg.value, bits), bits);
            std::memcpy(reinterpret_cast<void*>(ea), &swapped, bits / 8);
        } else {
            return false;
        }
        // MOVBE does not modify EFLAGS.
    } else if (m == ZYDIS_MNEMONIC_ANDN) {
        if (inst.operand_count_visible < 3 || ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            ops[1].type != ZYDIS_OPERAND_TYPE_REGISTER) {
            return false;
        }
        const uint32_t bits = ops[0].size;
        const uint64_t mask = WidthMask(bits);
        const uint64_t s1 = ReadRegValue(c, ops[1].reg.value, bits);
        uint64_t s2 = 0;
        if (!ReadOperandValue(c, inst, ops[2], rip, bits, &s2)) return false;
        const uint64_t res = ((~s1) & s2) & mask;
        WriteRegValue(c, ops[0].reg.value, bits, res);
        uint64_t fl = c->EFlags & ~(kEflagsCf | kEflagsOf | kEflagsZf | kEflagsSf);
        if (res == 0) fl |= kEflagsZf;
        if ((res >> (bits - 1)) & 1u) fl |= kEflagsSf;
        c->EFlags = static_cast<DWORD>(fl);
    } else if (m == ZYDIS_MNEMONIC_BLSR || m == ZYDIS_MNEMONIC_BLSI || m == ZYDIS_MNEMONIC_BLSMSK) {
        if (inst.operand_count_visible < 2 || ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;
        const uint32_t bits = ops[0].size;
        const uint64_t mask = WidthMask(bits);
        uint64_t src = 0;
        if (!ReadOperandValue(c, inst, ops[1], rip, bits, &src)) return false;
        src &= mask;
        uint64_t res = 0;
        bool cf = false;
        if (m == ZYDIS_MNEMONIC_BLSR) {
            res = (src & (src - 1)) & mask;
            cf = (src == 0);
        } else if (m == ZYDIS_MNEMONIC_BLSI) {
            res = (src & (0 - src)) & mask;
            cf = (src != 0);
        } else {
            res = (src ^ (src - 1)) & mask;
            cf = (src == 0);
        }
        WriteRegValue(c, ops[0].reg.value, bits, res);
        uint64_t fl = c->EFlags & ~(kEflagsCf | kEflagsOf | kEflagsZf | kEflagsSf);
        if (cf) fl |= kEflagsCf;
        if (res == 0) fl |= kEflagsZf;
        if ((res >> (bits - 1)) & 1u) fl |= kEflagsSf;
        c->EFlags = static_cast<DWORD>(fl);
    } else if (m == ZYDIS_MNEMONIC_BEXTR) {
        if (inst.operand_count_visible < 3 || ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            ops[2].type != ZYDIS_OPERAND_TYPE_REGISTER) {
            return false;
        }
        const uint32_t bits = ops[0].size;
        const uint64_t mask = WidthMask(bits);
        uint64_t src1 = 0;
        if (!ReadOperandValue(c, inst, ops[1], rip, bits, &src1)) return false;
        src1 &= mask;
        const uint64_t ctrl = ReadRegValue(c, ops[2].reg.value, bits);
        const uint32_t start = static_cast<uint32_t>(ctrl & 0xFFu);
        const uint32_t len = static_cast<uint32_t>((ctrl >> 8) & 0xFFu);
        uint64_t res = 0;
        if (start < bits && len > 0) {
            const uint64_t shifted = src1 >> start;
            if (len >= bits) res = shifted & mask;
            else res = shifted & ((UINT64_C(1) << len) - 1);
        }
        WriteRegValue(c, ops[0].reg.value, bits, res);
        uint64_t fl = c->EFlags & ~(kEflagsCf | kEflagsOf | kEflagsZf);
        if (res == 0) fl |= kEflagsZf;
        c->EFlags = static_cast<DWORD>(fl);
    } else {
        return false;
    }

    c->Rip += inst.length;
    g_emulated.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool GetBit(const std::vector<uint8_t>& bits, uint64_t off) {
    return (off >> 3) < bits.size() && (bits[off >> 3] & (1u << (off & 7))) != 0;
}

void SetBit(std::vector<uint8_t>& bits, uint64_t off) {
    if ((off >> 3) < bits.size()) bits[off >> 3] |= static_cast<uint8_t>(1u << (off & 7));
}

bool Decode(const uint8_t* at, size_t available, ZydisDecodedInstruction* inst, ZydisDecodedOperand* ops) {
    return available != 0 &&
           ZYAN_SUCCESS(ZydisDecoderDecodeFull(&GetFeatures().decoder, at, available, inst, ops));
}

bool EndsCode(const ZydisDecodedInstruction& inst) {
    return inst.mnemonic == ZYDIS_MNEMONIC_RET || inst.mnemonic == ZYDIS_MNEMONIC_JMP ||
           inst.mnemonic == ZYDIS_MNEMONIC_UD2;
}

} // namespace

bool RytyOlderCpuNeeded() {
    const Features& f = GetFeatures();
    return f.need_bmi1 || f.need_movbe || f.need_lzcnt || f.need_sse4a;
}

RytyOlderCpuImage* RytyOlderCpuScan(uint8_t* base, std::span<const RytyOlderCpuRange> ranges,
                                    std::span<const uint64_t> functions) {
    if (!RytyOlderCpuNeeded() || ranges.empty() || functions.empty()) return nullptr;
    const Features& f = GetFeatures();
    auto result = std::make_unique<Image>();
    Image& image = *result;
    image.image_base = reinterpret_cast<uintptr_t>(base);
    for (const auto& range : ranges) {
        image.ranges.push_back({range.start, range.end});
        image.image_size = std::max(image.image_size, range.end);
    }
    const auto& exec_ranges = image.ranges;
    for (const auto& range : exec_ranges) image.before.emplace_back(base + range.start, base + range.end);
    image.visited.assign((image.image_size + 7) / 8, 0);
    image.branch_targets.assign((image.image_size + 7) / 8, 0);

    std::deque<uint64_t> queue;
    const auto enqueue = [&](uint64_t off) {
        if (!InExecRanges(exec_ranges, off)) return;
        SetBit(image.branch_targets, off);
        if (!GetBit(image.visited, off)) {
            SetBit(image.visited, off);
            queue.push_back(off);
        }
    };

    // Clang's relative jump tables: 4-byte distances from the table to places in the function that
    // jumps through it. Numbers that point anywhere else end the table, so data is not followed.
    std::vector<uint64_t> tables; // the functions with a table that was followed
    const auto scan_jump_table = [&](uint64_t table, uint64_t pc) {
        if ((table & 3u) != 0) return;
        const auto next = std::upper_bound(functions.begin(), functions.end(), pc);
        if (next == functions.begin()) return;
        const uint64_t first = *std::prev(next);
        const uint64_t last = next != functions.end() ? *next : image.image_size;
        std::vector<uint64_t> targets;
        for (size_t i = 0; i < 4096; ++i) {
            const uint64_t entry = table + i * 4;
            if (DecodableBytes(exec_ranges, entry) < 4) break;
            int32_t distance = 0;
            std::memcpy(&distance, base + entry, 4);
            const int64_t target = static_cast<int64_t>(table) + distance;
            if (target < static_cast<int64_t>(first) || target >= static_cast<int64_t>(last)) break;
            targets.push_back(static_cast<uint64_t>(target));
        }
        if (targets.size() < 2) return;
        tables.push_back(first);
        for (const uint64_t target : targets) {
            if (GetBit(image.visited, target) || ValidateCodeTarget(f.decoder, base, exec_ranges, target)) {
                enqueue(target);
            }
        }
    };

    struct AddressLoad {
        uint64_t pc;
        uint64_t target;
    };
    std::vector<AddressLoad> loads;
    std::vector<uint64_t> indirect_jumps;

    const auto drain_queue = [&] {
        while (!queue.empty()) {
            uint64_t pc = queue.front();
            queue.pop_front();

            // `mov r32/r64, imm` in this stretch of code, for a BEXTR whose control is constant.
            uint16_t const_known = 0;
            uint32_t const_val[16] = {};
            uint64_t const_def_off[16] = {};

            for (;;) {
                if (GetBit(image.branch_targets, pc)) const_known = 0;
                ZydisDecodedInstruction inst;
                ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
                if (!Decode(base + pc, DecodableBytes(exec_ranges, pc), &inst, ops)) break;
                if (IsPrivilegedOrInvalid(inst)) break;

                const int slot = ClassifyMnemonic(inst.mnemonic, f.need_bmi1, f.need_movbe, f.need_lzcnt, f.need_sse4a);
                if (slot >= 0) {
                    Site site{};
                    site.off = pc;
                    site.len = inst.length;
                    site.slot = static_cast<uint8_t>(slot);
                    if (inst.mnemonic == ZYDIS_MNEMONIC_BEXTR && ops[2].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                        const int control = ZydisRegToIdx(ops[2].reg.value);
                        if (control >= 0 && (const_known & (1u << control)) != 0) {
                            site.has_bextr_const = true;
                            site.bextr_const_ctrl = const_val[control];
                            site.bextr_const_def_off = const_def_off[control];
                        }
                    }
                    image.sites.push_back(site);
                }

                if (inst.mnemonic == ZYDIS_MNEMONIC_CALL || inst.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE) {
                    const_known = 0;
                } else if (inst.mnemonic == ZYDIS_MNEMONIC_MOV && ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                           ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && (ops[0].size == 32 || ops[0].size == 64)) {
                    const int r = ZydisRegToIdx(ops[0].reg.value);
                    if (r >= 0) {
                        const_val[r] = static_cast<uint32_t>(ops[1].imm.value.u);
                        const_def_off[r] = pc;
                        const_known |= static_cast<uint16_t>(1u << r);
                    }
                } else {
                    for (uint8_t i = 0; i < inst.operand_count; ++i) {
                        if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                            (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0) {
                            const int r = ZydisRegToIdx(ops[i].reg.value);
                            if (r >= 0) const_known &= static_cast<uint16_t>(~(1u << r));
                        }
                    }
                }

                if (inst.mnemonic == ZYDIS_MNEMONIC_LEA && ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                    ops[1].mem.base == ZYDIS_REGISTER_RIP) {
                    const uint64_t target = pc + inst.length + static_cast<uint64_t>(ops[1].mem.disp.value);
                    if (InExecRanges(exec_ranges, target)) loads.push_back({pc, target});
                }

                if (inst.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE && ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                    ops[0].imm.is_relative) {
                    const uint64_t target = pc + inst.length + static_cast<uint64_t>(ops[0].imm.value.s);
                    enqueue(target);
                    // The converter's jumps out of the code (thread storage is read there) come back
                    // to the instruction after them.
                    if (inst.mnemonic == ZYDIS_MNEMONIC_JMP && !InExecRanges(exec_ranges, target)) {
                        enqueue(pc + inst.length);
                    }
                }

                if (inst.mnemonic == ZYDIS_MNEMONIC_JMP && (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER ||
                                                            (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                                                             ops[0].mem.index != ZYDIS_REGISTER_NONE))) {
                    indirect_jumps.push_back(pc);
                }
                if (inst.mnemonic == ZYDIS_MNEMONIC_RET || inst.mnemonic == ZYDIS_MNEMONIC_JMP ||
                    inst.mnemonic == ZYDIS_MNEMONIC_UD2 || inst.mnemonic == ZYDIS_MNEMONIC_INT3) {
                    break;
                }
                pc += inst.length;
                if (!InExecRanges(exec_ranges, pc) || GetBit(image.visited, pc)) break;
                SetBit(image.visited, pc);
            }
        }
    };

    for (const uint64_t function : functions) enqueue(function);
    drain_queue();
    // Addresses the code loads: a jump table, or a function that is only called through a pointer.
    // Past the last function there is only data. Following one may add more to the list.
    for (size_t i = 0; i < loads.size(); ++i) {
        const AddressLoad load = loads[i];
        scan_jump_table(load.target, load.pc);
        if (load.target <= functions.back() &&
            (GetBit(image.visited, load.target) || ValidateCodeTarget(f.decoder, base, exec_ranges, load.target))) {
            enqueue(load.target);
        }
        drain_queue();
    }

    // Some code has no branch leading to it: the cases of a jump table that was not recognised, and
    // the handlers of C++ exceptions. A function's instructions follow each other, so those the
    // search did not reach are found by decoding it in order. What enters them is unknown: each
    // counts as a branch target, and in a function with an indirect jump all the others do too.
    std::sort(indirect_jumps.begin(), indirect_jumps.end());
    std::sort(tables.begin(), tables.end());
    std::vector<uint64_t> starts;
    for (size_t i = 0; i + 1 < functions.size(); ++i) {
        const uint64_t first = functions[i];
        const uint64_t last = functions[i + 1];
        bool missed = false;
        bool ended = false; // after a jump or return: what only fills the space up to the next code
        uint64_t at = first;
        starts.clear();
        while (at < last) {
            ZydisDecodedInstruction inst;
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(&f.decoder, nullptr, base + at,
                                                            DecodableBytes(exec_ranges, at), &inst))) {
                break;
            }
            const bool filling = inst.mnemonic == ZYDIS_MNEMONIC_NOP || inst.mnemonic == ZYDIS_MNEMONIC_INT3;
            ended = EndsCode(inst) || (ended && filling);
            if (!filling || !ended) starts.push_back(at);
            missed |= !GetBit(image.visited, at) && !filling;
            at += inst.length;
        }
        if (at != last) continue;
        const auto jump = std::lower_bound(indirect_jumps.begin(), indirect_jumps.end(), first);
        const bool jumps = jump != indirect_jumps.end() && *jump < last;
        const bool jumps_anywhere = jumps && (missed || !std::binary_search(tables.begin(), tables.end(), first));
        if (!missed && !jumps_anywhere) continue;
        std::erase_if(starts, [&](uint64_t start) { return !jumps_anywhere && GetBit(image.visited, start); });
        for (const uint64_t start : starts) enqueue(start);
        drain_queue();
    }

    std::sort(image.sites.begin(), image.sites.end(), [](const Site& a, const Site& b) { return a.off < b.off; });
    return result.release();
}

RytyOlderCpuResult RytyOlderCpuRewrite(RytyOlderCpuImage* found) {
    RytyOlderCpuResult result{};
    if (found == nullptr) return result;
    Image& image = *found;
    const Features& f = GetFeatures();
    uint8_t* const base = reinterpret_cast<uint8_t*>(image.image_base);
    const auto& sites = image.sites;

    const size_t slot = g_image_count.load(std::memory_order_relaxed);
    if (slot >= kMaxImages) {
        std::fprintf(stderr, "[ryty_gpu] FEAT-SGT-536: too many modules; this one keeps its code\n");
        delete found;
        return result;
    }

    const size_t want = std::clamp<size_t>(sites.size() * 128, 64 * 1024, 64 * 1024 * 1024);
    if (!sites.empty()) {
        image.arena = AllocNearImage(image.image_base, image.image_size, want);
        if (image.arena != nullptr) image.arena_size = want;
        else std::fprintf(stderr, "[ryty_gpu] FEAT-SGT-536: no memory near the code; every such instruction goes through an exception\n");
    }

    const auto is_target = [&](uint64_t off) { return GetBit(image.branch_targets, off); };
    // Whether no game patch has written there since the search.
    const auto unchanged = [&](uint64_t off, size_t bytes) {
        for (size_t i = 0; i < image.ranges.size(); ++i) {
            const ExecRange& range = image.ranges[i];
            if (off >= range.start && off + bytes <= range.end) {
                return std::memcmp(base + off, image.before[i].data() + (off - range.start), bytes) == 0;
            }
        }
        return false;
    };
    // Whether the constant still reaches the BEXTR: nothing jumps in between, and it is still there.
    const auto constant_holds = [&](const Site& site) {
        const uint64_t from = site.bextr_const_def_off;
        if (!site.has_bextr_const || site.off - from > 64) return false;
        for (uint64_t p = from + 1; p <= site.off; ++p) {
            if (is_target(p)) return false;
        }
        ZydisDecodedInstruction inst;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        return Decode(base + from, DecodableBytes(image.ranges, from), &inst, ops) &&
               inst.mnemonic == ZYDIS_MNEMONIC_MOV && ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
               static_cast<uint32_t>(ops[1].imm.value.u) == site.bextr_const_ctrl;
    };
    // Places of five bytes and more that no code uses any more, for the way of a short jump.
    std::vector<uint64_t> free_places;
    std::vector<uint64_t> short_places; // and of two bytes, for another short jump
    // The parts already changed, in order.
    std::vector<ExecRange> changed;
    const auto is_changed = [&](uint64_t start, uint64_t end) {
        const auto next = std::lower_bound(changed.begin(), changed.end(), end,
                                           [](const ExecRange& r, uint64_t key) { return r.start < key; });
        return next != changed.begin() && std::prev(next)->end > start;
    };
    const auto put_jump = [&](uint64_t off, uintptr_t target) {
        const int32_t distance =
            static_cast<int32_t>(static_cast<int64_t>(target) - static_cast<int64_t>(image.image_base + off + 5));
        base[off] = 0xE9;
        std::memcpy(base + off + 1, &distance, 4);
    };
    const auto write_jump = [&](uint64_t off, uintptr_t stub, size_t bytes) {
        std::memset(base + off, 0x90, bytes);
        put_jump(off, stub);
        const ExecRange range{off, off + bytes};
        changed.insert(std::upper_bound(changed.begin(), changed.end(), range,
                                        [](const ExecRange& a, const ExecRange& b) { return a.start < b.start; }),
                       range);
        size_t at = 5;
        for (; at + 5 <= bytes; at += 5) free_places.push_back(off + at);
        for (; at + 2 <= bytes; at += 2) short_places.push_back(off + at);
    };

    constexpr size_t kMaxRun = 8;
    struct Decoded {
        ZydisDecodedInstruction inst;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    };
    static Decoded decoded[kMaxRun + 2]; // large; the loader's lock keeps this to one thread
    const auto decode_at = [&](uint64_t off, Decoded& out) {
        return Decode(base + off, DecodableBytes(image.ranges, off), &out.inst, out.ops) && unchanged(off, out.inst.length);
    };
    const auto can_move = [&](const Decoded& d) {
        return CanMove(d.inst, f.need_bmi1, f.need_movbe, f.need_lzcnt, f.need_sse4a);
    };
    const auto moved = [&](uint64_t off, const Decoded& d) {
        return MovedInstruction{base + off, &d.inst, d.ops, image.image_base + off};
    };

    std::vector<size_t> left; // too short for a jump, with nothing next to them that can move
    for (size_t index = 0; index < sites.size();) {
        const Site& site = sites[index];
        if (!unchanged(site.off, site.len)) {
            ++result.changed;
            ++index;
            continue;
        }

        // The instructions of this kind that follow each other directly go into one sequence.
        LowerOpDesc run[kMaxRun];
        size_t count = 0;
        size_t bytes = 0;
        while (count < kMaxRun && index + count < sites.size()) {
            const Site& next = sites[index + count];
            const uint64_t off = site.off + bytes;
            if (next.off != off || (count != 0 && (is_target(off) || !unchanged(off, next.len))) ||
                !Decode(base + off, next.len, &decoded[count].inst, decoded[count].ops)) {
                break;
            }
            run[count] = {&decoded[count].inst, decoded[count].ops, image.image_base + off, constant_holds(next),
                          next.bextr_const_ctrl};
            bytes += next.len;
            ++count;
        }
        if (count == 0) {
            ++index;
            continue;
        }

        const uint64_t end = site.off + bytes;
        const uintptr_t after = image.image_base + end;
        size_t done = 0;
        if (bytes >= 5) {
            if (const uintptr_t stub = EmitStub(image, {}, {run, count}, {}, after)) {
                write_jump(site.off, stub, bytes);
                done = count;
            } else if (count > 1 && site.len >= 5) {
                if (const uintptr_t single = EmitStub(image, {}, {run, 1}, {}, image.image_base + site.off + site.len)) {
                    write_jump(site.off, single, site.len);
                    done = 1;
                }
            }
        }
        // Too short for a jump: take the next instruction along.
        Decoded& next = decoded[kMaxRun];
        if (done == 0 && bytes < 5 && !is_target(end) && decode_at(end, next) && bytes + next.inst.length >= 5) {
            const uint8_t* const raw = base + end;
            const bool relative = next.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && next.ops[0].imm.is_relative;
            FuseTail tail{};
            tail.orig_extra_len = next.inst.length;
            tail.branch_target = relative ? after + next.inst.length + static_cast<uintptr_t>(next.ops[0].imm.value.s) : 0;
            if (can_move(next)) {
                tail.kind = FuseTailKind::Moved;
                tail.moved = moved(end, next);
            } else if (next.inst.mnemonic == ZYDIS_MNEMONIC_RET && raw[0] == 0xC3) {
                tail.kind = FuseTailKind::Ret;
            } else if (next.inst.mnemonic == ZYDIS_MNEMONIC_JMP && relative) {
                tail.kind = FuseTailKind::JmpRel;
            } else if (relative && raw[0] >= 0x70 && raw[0] <= 0x7F) {
                tail.kind = FuseTailKind::JccRel;
                tail.jcc_cc = raw[0] & 0x0F;
            } else if (relative && raw[0] == 0x0F && raw[1] >= 0x80 && raw[1] <= 0x8F) {
                tail.kind = FuseTailKind::JccRel;
                tail.jcc_cc = raw[1] & 0x0F;
            }
            if (tail.kind != FuseTailKind::None) {
                if (const uintptr_t stub = EmitStub(image, {}, {run, count}, tail, after + next.inst.length)) {
                    write_jump(site.off, stub, bytes + next.inst.length);
                    done = count;
                }
            }
        }
        // Or the one before it.
        if (done == 0 && bytes < 5 && !is_target(site.off)) {
            Decoded& previous = decoded[kMaxRun + 1];
            for (uint64_t start = site.off; start-- > 0 && site.off - start <= 15;) {
                if (!GetBit(image.visited, start)) continue;
                const size_t length = static_cast<size_t>(site.off - start);
                if (length + bytes >= 5 && decode_at(start, previous) && previous.inst.length == length &&
                    can_move(previous) && !is_changed(start, site.off)) {
                    const MovedInstruction first = moved(start, previous);
                    if (const uintptr_t stub = EmitStub(image, {&first, 1}, {run, count}, {}, after)) {
                        write_jump(start, stub, length + bytes);
                        done = count;
                    }
                }
                break;
            }
        }
        if (done == 0) {
            left.push_back(index);
            ++index;
            continue;
        }
        for (size_t i = 0; i < done; ++i) ++image.rewritten_trampoline[sites[index + i].slot];
        result.rewritten += done;
        index += done;
    }

    // The rest: a jump of two bytes to a free place near by, and from there on. If there is none,
    // instructions near by are moved to make one, or the way goes on with a second short jump.
    const auto in_reach = [](uint64_t from, uint64_t place) {
        const int64_t distance = static_cast<int64_t>(place) - static_cast<int64_t>(from + 2);
        return distance >= -128 && distance <= 127;
    };
    const auto make_place = [&](uint64_t from, size_t wanted) {
        const uint64_t lowest = from > 160 ? from - 160 : 0;
        for (uint64_t start = lowest; start < from + 130; ++start) {
            if (!GetBit(image.visited, start) || !InExecRanges(image.ranges, start)) continue;
            // Never run: the filling after a jump or return.
            Decoded& first = decoded[1];
            if (decode_at(start, first) && EndsCode(first.inst)) {
                const uint64_t filling = start + first.inst.length;
                uint64_t at = filling;
                Decoded& d = decoded[2];
                while (at < filling + 16 && !GetBit(image.visited, at) && decode_at(at, d) &&
                       (d.inst.mnemonic == ZYDIS_MNEMONIC_NOP || d.inst.mnemonic == ZYDIS_MNEMONIC_INT3)) {
                    at += d.inst.length;
                }
                if (at - filling >= 5 && in_reach(from, filling) && !is_changed(filling, at)) {
                    changed.insert(std::upper_bound(changed.begin(), changed.end(), filling,
                                                    [](uint64_t key, const ExecRange& r) { return key < r.start; }),
                                   {filling, at});
                    free_places.push_back(filling);
                    return true;
                }
            }
            if (!in_reach(from, start + 5)) continue;
            MovedInstruction host[4];
            size_t count = 0;
            uint64_t at = start;
            while (count < 4 && at - start < wanted && (count == 0 || !is_target(at)) && GetBit(image.visited, at) &&
                   decode_at(at, decoded[1 + count]) && can_move(decoded[1 + count])) {
                host[count] = moved(at, decoded[1 + count]);
                at += decoded[1 + count].inst.length;
                ++count;
            }
            if (at - start < wanted || is_changed(start, at)) continue;
            // None of the instructions still to be changed may be moved: can_move refuses them.
            if (const uintptr_t stub = EmitStub(image, {host, count}, {}, {}, image.image_base + at)) {
                write_jump(start, stub, static_cast<size_t>(at - start));
                return true;
            }
        }
        return false;
    };
    const auto short_jump = [&](uint64_t from, uint64_t to) {
        base[from] = 0xEB;
        base[from + 1] = static_cast<uint8_t>(static_cast<int8_t>(static_cast<int64_t>(to) - static_cast<int64_t>(from + 2)));
    };
    // Where a short jump at `from` has to go to reach the stub; 0 if there is no way.
    const auto find_way = [&](const auto& self, uint64_t from, uintptr_t stub, int hops) -> uint64_t {
        const auto reachable = [&](uint64_t place) { return in_reach(from, place); };
        auto place = std::find_if(free_places.begin(), free_places.end(), reachable);
        if (place == free_places.end() && make_place(from, 10)) {
            place = std::find_if(free_places.begin(), free_places.end(), reachable);
        }
        if (place != free_places.end()) {
            const uint64_t found = *place;
            free_places.erase(place);
            put_jump(found, stub);
            return found;
        }
        if (hops == 0) return 0;
        while (make_place(from, 7)) {
        }
        std::vector<uint64_t> next;
        std::copy_if(short_places.begin(), short_places.end(), std::back_inserter(next), reachable);
        std::sort(next.begin(), next.end());
        // The furthest ones first, either way.
        for (size_t i = 0; i < next.size(); ++i) {
            const uint64_t through = i % 2 == 0 ? next[next.size() - 1 - i / 2] : next[i / 2];
            const auto taken = std::find(short_places.begin(), short_places.end(), through);
            if (taken == short_places.end()) continue;
            short_places.erase(taken);
            if (const uint64_t to = self(self, through, stub, hops - 1)) {
                short_jump(through, to);
                return through;
            }
        }
        return 0;
    };
    for (const size_t index : left) {
        const Site& site = sites[index];
        LowerOpDesc run{&decoded[0].inst, decoded[0].ops, image.image_base + site.off, false, 0};
        changed.insert(std::upper_bound(changed.begin(), changed.end(), site.off,
                                        [](uint64_t key, const ExecRange& r) { return key < r.start; }),
                       {site.off, site.off + site.len});
        bool done = false;
        if (Decode(base + site.off, site.len, &decoded[0].inst, decoded[0].ops)) {
            if (const uintptr_t stub = EmitStub(image, {}, {&run, 1}, {}, image.image_base + site.off + site.len)) {
                if (const uint64_t to = find_way(find_way, site.off, stub, 16)) {
                    std::memset(base + site.off, 0x90, site.len);
                    short_jump(site.off, to);
                    done = true;
                }
            }
        }
        if (done) {
            ++image.rewritten_trampoline[site.slot];
            ++result.rewritten;
        } else if (site.slot == kSlotLzcnt || site.slot == kSlotTzcnt) {
            uint8_t* const at = base + site.off;
            TrappedSite trapped{};
            trapped.rip = image.image_base + site.off;
            trapped.orig_len = site.len;
            std::memcpy(trapped.orig_bytes, at, site.len);
            image.trapped_sites.push_back(trapped);
            at[0] = 0x0F; // ud2
            at[1] = 0x0B;
            std::memset(at + 2, 0x90, site.len - 2u);
            ++image.rewritten_ud2[site.slot];
            ++result.trapped;
        } else {
            ++result.raising;
        }
    }

    if (image.arena != nullptr) {
        DWORD old = 0;
        VirtualProtect(image.arena, image.arena_size, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), image.arena, image.arena_used);
    }
    if (GetFeatures().forced || result.trapped + result.raising + result.changed != 0) {
        std::fprintf(stderr, "[ryty_gpu] FEAT-SGT-536:   ");
        for (size_t i = 0; i < kSlotCount; ++i) {
            std::fprintf(stderr, " %s %" PRIu64 " (%" PRIu64 " trapped)", kSlotNames[i], image.rewritten_trampoline[i],
                         image.rewritten_ud2[i]);
        }
        std::fprintf(stderr, ", %zu KB\n", image.arena_used / 1024);
    }
    std::vector<Site>().swap(image.sites);
    std::vector<uint8_t>().swap(image.visited);
    std::vector<std::vector<uint8_t>>().swap(image.before);
    std::vector<uint8_t>().swap(image.branch_targets);
    g_images[slot] = found;
    g_image_count.store(slot + 1, std::memory_order_release);
    return result;
}

bool RytyOlderCpuEmulate(void* exception_pointers) {
    auto* const info = static_cast<EXCEPTION_POINTERS*>(exception_pointers);
    const size_t count = g_image_count.load(std::memory_order_acquire);
    if (info == nullptr || count == 0 || info->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) {
        return false;
    }
    CONTEXT* const context = info->ContextRecord;
    const auto rip = static_cast<uintptr_t>(context->Rip);
    for (size_t i = 0; i < count; ++i) {
        const Image& image = *g_images[i];
        if (rip < image.image_base || rip - image.image_base >= image.image_size) continue;
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(rip);
        size_t length = DecodableBytes(image.ranges, rip - image.image_base);
        const auto trapped = std::lower_bound(image.trapped_sites.begin(), image.trapped_sites.end(), rip,
                                              [](const TrappedSite& s, uintptr_t key) { return s.rip < key; });
        if (trapped != image.trapped_sites.end() && trapped->rip == rip) {
            bytes = trapped->orig_bytes;
            length = trapped->orig_len;
        }
        ZydisDecodedInstruction inst;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        return Decode(bytes, length, &inst, ops) && EmulateInstruction(context, inst, ops, rip);
    }
    return false;
}

// Called by RytyGpuHandleIllegalInstruction (ryty_fault_xstate.cpp), which keeps the AVX state.
extern "C" int RytyGpuHandleIllegalInstructionBody(void* exception_pointers) {
    return RytyOlderCpuEmulate(exception_pointers) ? 1 : 0;
}
