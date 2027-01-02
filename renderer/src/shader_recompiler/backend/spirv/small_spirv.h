// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include "common/types.h"
#include "common/vr_switch.h"

// PERF-SGT-606: shaders written out smaller, with the same meaning. GT7's had 97 KB each (1,017 of the preparation tour's, pixel shaders
// 157 KB in the middle), and the driver keeps a copy of every one that is loaded. Stored shaders stay valid beside them: no new store.
namespace Shader::Backend::SPIRV {

namespace SmallSpirv {
enum Part : u32 {
    Names = 1,       ///< no names for debuggers (1.3 %)
    Decorations = 2, ///< NoContraction through one group: a word a value, not three (7 %)
    Reads = 4,       ///< a checked read of a buffer is a function called: 8 words, not 58, some 93 times a shader
    Table = 8,       ///< the table's fixed places are worked out here, and a row's words share their sum
    Repeats = 16,    ///< a value worked out again is the first one, unused constants go (8.5 % of what is left; 0.7 ms a shader)
    ShortFma = 32,   ///< multiply-adds by OpFmaKHR: 6 words, not 9 with their mark; a fifth of GT7's words. Where the card has it
    Flat = 64,       ///< a word of the flattened user data is a function called: 6 words, not 12
    // PERF-SGT-610, quicker to build as well (small_spirv_maths.h):
    Rounding = 128,   ///< a pixel shader's sums may be rounded once where the PS4 rounded twice: last bits of a colour
    Decimals = 256,   ///< a word that is only ever a decimal is read and carried on as one
    HalfFloats = 512, ///< cutting a colour to half floats is left to the target (Translator::V_CVT_PKRTZ_F16_F32)
    OneCheck = 1024,  ///< neighbouring words of a buffer share one check
    BlockReads = 2048, ///< three or four neighbouring constants by one read (NVIDIA)
    Places = 4096,    ///< vertex and domain shaders: NoContraction only on what a position or a branch is made of
    HandOver = 8192,  ///< what a helper function works out from tables that don't change is worked out once and handed to it
    AllMaths = Rounding | Decimals | OneCheck | BlockReads | Places | HandOver,
    Meaning = 127, ///< the parts that change no result
    All = 16383,
};

/// PERF-SGT-610: whether the parts that may change a last bit are on by default. The pipeline cache sets it before any shader is
/// translated: in GT7, where they were tested.
inline std::atomic<bool> quick_default{false};

/// SHADGT_SMALL_SPIRV: the parts wanted, added up; 0: as before. None with a headset (FIX-SGT-612): VR's own
/// changes find their places in a shader by its names and sums (EyesPatch, FocusPatch, GlassPatch and others).
inline u32 Wanted() {
    static const u32 wanted = [] {
        if (Common::VrAsked()) return 0u;
        const char* const env = std::getenv("SHADGT_SMALL_SPIRV");
        return env && *env ? u32(std::strtoul(env, nullptr, 10)) & All : quick_default.load(std::memory_order_relaxed) ? u32(All) : u32(Meaning);
    }();
    return wanted;
}

/// FIX-SGT-612: a shader written out smaller says so in its generator's version, which means nothing to a driver. AMD's store is the same
/// with and without a headset: with one, such a shader is translated again (DataBase::Load).
constexpr u32 SmallMark = 0x5347;
inline void MarkSmall(std::vector<u32>& code) {
    if (code.size() > 5) code[2] = (code[2] & 0xffff0000u) | SmallMark;
}
inline bool IsSmall(std::span<const u32> code) {
    return code.size() > 5 && code[0] == 0x07230203u && (code[2] & 0xffffu) == SmallMark;
}

/// The parts for one program. RainPatch (ryty_vr_focus.cpp) knows GT7's rain (hull 11dde19e) by its words: left as it is.
inline u32 WantedFor(u64 pgm_hash) {
    return u32(pgm_hash) == 0x11dde19eu ? 0u : Wanted();
}

/// GLSL's Fma of 32-bit floats as OpFmaKHR (SPV_KHR_fma, Profile::short_fma): rounded once as well, so their NoContraction goes too.
inline bool ShortenFma(std::vector<u32>& code) {
    constexpr size_t Header = 5;
    constexpr u32 Capability = 17, ExtInstImport = 11, TypeFloat = 22, ExtInst = 12, Decorate = 71, Function = 54, Fma = 50, FmaKHR = 4427, CapabilityFma = 6030;
    if (code.size() <= Header || code[3] > code.size() * 4) return false;
    std::vector<unsigned char> shorter(code[3]);
    u32 glsl = 0, f32_type = 0, found = 0;
    size_t behind = Header; // the last capability
    bool code_begun = false;
    for (size_t at = Header; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at) return false;
        if (op == Capability) behind = at + words;
        if (op == ExtInstImport && words == 6 && std::memcmp(&code[at + 2], "GLSL.std.450", 13) == 0) glsl = code[at + 1];
        if (op == TypeFloat && words == 3 && code[at + 2] == 32) f32_type = code[at + 1];
        code_begun |= op == Function;
        if (code_begun && code[at] == (8u << 16 | ExtInst) && code[at + 1] == f32_type && code[at + 3] == glsl && code[at + 4] == Fma && code[at + 2] < shorter.size()) {
            shorter[code[at + 2]] = 1, ++found;
        }
        at += words;
    }
    if (found < 6) return false; // the capability and the extension take words too
    std::vector<u32> out(code.begin(), code.begin() + behind);
    out.reserve(code.size());
    out.insert(out.end(), {2u << 16 | Capability, CapabilityFma, 4u << 16 | 10u}); // OpExtension
    const char name[12] = "SPV_KHR_fma";
    u32 packed[3];
    std::memcpy(packed, name, sizeof(packed));
    out.insert(out.end(), packed, packed + 3);
    for (size_t at = behind; at < code.size();) {
        const u32 words = code[at] >> 16;
        if (code[at] == (8u << 16 | ExtInst) && code[at + 3] == glsl && code[at + 4] == Fma && shorter[code[at + 2]]) {
            out.insert(out.end(), {6u << 16 | FmaKHR, code[at + 1], code[at + 2], code[at + 5], code[at + 6], code[at + 7]});
        } else if (!(code[at] == (3u << 16 | Decorate) && code[at + 2] == 42 && code[at + 1] < shorter.size() && shorter[code[at + 1]])) {
            out.insert(out.end(), code.begin() + at, code.begin() + at + words);
        }
        at += words;
    }
    code = std::move(out);
    return true;
}

/// Every OpDecorate NoContraction of a module becomes a target of one decoration group. False (nothing changed) if there are too few
/// for it to be smaller, or the words are not a whole module.
inline bool GroupNoContraction(std::vector<u32>& code) {
    constexpr size_t Header = 5, MostWords = 0xffff;
    constexpr u32 OpFunction = 54, OpDecorate = 71, OpDecorationGroup = 73, OpGroupDecorate = 74, NoContraction = 42;
    constexpr u32 Decorated = 3u << 16 | OpDecorate;
    std::vector<u32> targets;
    size_t first = 0, end = 0; // from the first of them to behind the last
    for (size_t at = Header; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at) return false;
        if (op == OpFunction) break; // decorations come before
        if (code[at] == Decorated && code[at + 2] == NoContraction) {
            if (targets.empty()) first = at;
            targets.push_back(code[at + 1]);
            end = at + words;
        }
        at += words;
    }
    constexpr size_t MostTargets = MostWords - 2;
    const size_t lists = (targets.size() + MostTargets - 1) / MostTargets;
    if (targets.size() * 3 <= 5 + lists * 2 + targets.size()) return false;

    const u32 group = code[3]++;
    std::vector<u32> made{Decorated, group, NoContraction, 2u << 16 | OpDecorationGroup, group};
    made.reserve(end - first);
    for (size_t from = 0; from < targets.size(); from += MostTargets) {
        const size_t count = targets.size() - from < MostTargets ? targets.size() - from : MostTargets;
        made.push_back(u32(count + 2) << 16 | OpGroupDecorate);
        made.push_back(group);
        made.insert(made.end(), targets.begin() + from, targets.begin() + from + count);
    }
    for (size_t at = first; at < end;) { // the other decorations between them
        const u32 words = code[at] >> 16;
        if (code[at] != Decorated || code[at + 2] != NoContraction) made.insert(made.end(), code.begin() + at, code.begin() + at + words);
        at += words;
    }
    code.erase(code.begin() + first, code.begin() + end);
    code.insert(code.begin() + first, made.begin(), made.end());
    return true;
}
} // namespace SmallSpirv

} // namespace Shader::Backend::SPIRV
