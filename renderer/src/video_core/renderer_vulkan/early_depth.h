// SPDX-FileCopyrightText: Copyright 2026 RyGT contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// PERF-GT7-981 (SHADGT_EARLY_DEPTH): pixel shaders that may, with SPIR-V's EarlyFragmentTests.
//
// Without it the driver is free to test the depth before or after the shader. After a visit to GT7's garage it (or the card) tests
// late for the rest of the process: 20 to 23 million pixels shaded for the same 9 million seen. With the mode it has to test first.
//
// The stored SPIR-V stays as it is. CompileSPV hands over the words the driver gets, after all of our own patches, and a graphics
// pipeline that can takes a second module of the same words with the mode. The keys of the pipeline store are made of the words the
// driver gets, so both kinds lie in it side by side; without the switch every key is the one from before.
//
// The words decide, not Shader::Info: its has_discard is not kept in the shader store, so a stored shader that discards reads as one
// that does not (GT7's falling rain, ps 1448492e).
//
// 0 or not set: off. 1: every shader that may. Else a list of pixel shader hashes: only these.
// SHADGT_EARLY_DEPTH_DISCARD=<hashes>: these although they discard. Only right where every draw leaves depth and stencil alone.

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/shader_store_codec.h"

namespace Vulkan::EarlyDepth {

enum class Can : u8 { Yes, Discards, No, NotPixel };

struct Wanted {
    bool on = false, all = false;
    std::vector<u32> programs, discarding;
};

inline std::vector<u32> Hashes(const char* text) {
    std::vector<u32> out;
    while (text && *text) {
        char* end = nullptr;
        const unsigned long long value = std::strtoull(text, &end, 16);
        if (end == text) break;
        out.push_back(static_cast<u32>(value));
        text = *end == ',' ? end + 1 : end;
        if (*end != ',') break;
    }
    return out;
}

inline const Wanted& Want() {
    static const Wanted wanted = [] {
        Wanted w;
        const char* const env = std::getenv("SHADGT_EARLY_DEPTH");
        const std::string text{env ? env : ""};
        if (text.empty() || text == "0") return w;
        w.on = true;
        w.all = text == "1";
        if (!w.all) w.programs = Hashes(text.c_str());
        w.discarding = Hashes(std::getenv("SHADGT_EARLY_DEPTH_DISCARD"));
        return w;
    }();
    return wanted;
}

/// What a module's words allow, and where the mode goes. Anything not known to be harmless is No.
inline Can Look(std::span<const u32> code, u32& entry, size_t& place) {
    enum : u32 { EntryPoint = 15, ExecutionMode = 16, TypePointer = 32, FunctionParameter = 55, Variable = 59, Store = 62, CopyWhole = 63,
                 CopySized = 64, AccessChain = 65, InBoundsAccessChain = 66, Decorate = 71, CopyObject = 83, ImageWrite = 99,
                 AtomicStore = 228, AtomicXor = 242, Kill = 252, AtomicFlagTestAndSet = 318, AtomicFlagClear = 319,
                 TerminateInvocation = 4416, BeginInterlock = 5364, EndInterlock = 5365, Demote = 5380, AtomicFMin = 5614, AtomicFMax = 5615,
                 AtomicFAdd = 6035 };
    enum : u32 { StorageOutput = 3, StoragePrivate = 6, StorageFunction = 7 };
    if (code.size() < 6 || code[0] != 0x07230203u) return Can::No;
    std::unordered_map<u32, u32> pointers; // pointer type -> storage class
    std::vector<u32> own;                  // pointers to what only this invocation sees
    std::vector<u32> masks;                // decorated SampleMask
    bool discards = false;
    entry = 0, place = 0;
    for (size_t at = 5; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || at + words > code.size()) return Can::No;
        const u32* const a = &code[at] + 1;
        const u32 n = words - 1;
        switch (op) {
        case EntryPoint:
            if (n < 2 || a[0] != 4) return Can::NotPixel;
            if (entry != 0) return Can::No;
            entry = a[1], place = at + words;
            break;
        case ExecutionMode: // early already, the depth or the stencil value from the shader, coverage after the depth test, interlock
            if (n >= 2 && (a[1] == 9 || a[1] == 12 || (a[1] >= 14 && a[1] <= 16) || a[1] == 4446 || a[1] == 5027 || (a[1] >= 5366 && a[1] <= 5371)))
                return Can::No;
            break;
        case Decorate:
            if (n >= 3 && a[1] == 11) { // BuiltIn
                if (a[2] == 22 || a[2] == 5014) return Can::No; // FragDepth, FragStencilRef
                if (a[2] == 20) masks.push_back(a[0]);          // SampleMask, read or written
            }
            break;
        case TypePointer:
            if (n >= 2) pointers[a[0]] = a[1];
            break;
        case Variable:
        case AccessChain:
        case InBoundsAccessChain:
        case FunctionParameter:
        case CopyObject: {
            if (n < 2) return Can::No;
            const auto found = pointers.find(a[0]);
            if (found == pointers.end()) break;
            const u32 storage = found->second;
            if (op == Variable && storage == StorageOutput && std::ranges::find(masks, a[1]) != masks.end()) return Can::No;
            if (storage == StorageOutput || storage == StoragePrivate || storage == StorageFunction) own.push_back(a[1]);
            break;
        }
        case Store:
        case CopyWhole:
        case CopySized:
            if (n < 2 || std::ranges::find(own.rbegin(), own.rend(), a[0]) == own.rend()) return Can::No;
            break;
        case Kill:
        case TerminateInvocation:
        case Demote:
            discards = true;
            break;
        case ImageWrite:
        case AtomicFlagTestAndSet:
        case AtomicFlagClear:
        case BeginInterlock:
        case EndInterlock:
        case AtomicFMin:
        case AtomicFMax:
        case AtomicFAdd:
            return Can::No;
        default:
            if (op >= AtomicStore && op <= AtomicXor) return Can::No;
            break;
        }
        at += words;
    }
    if (entry == 0) return Can::NotPixel;
    return discards ? Can::Discards : Can::Yes;
}

struct Twin {
    std::vector<u8> words; ///< with the mode, packed (a module of GT7's has 116 KB on average); empty once its module is made
    vk::ShaderModule module;
    bool discards = false;
};
inline std::mutex g_mutex;
inline std::unordered_map<u64, Twin> g_twins; ///< by the hash of the words without the mode; kept until the program ends
inline std::atomic<u32> g_with{}, g_without{}, g_missed{}; ///< missed: named in the list, but refused or its words not seen
#ifdef RYGT_VR_DEV
inline std::unordered_map<u64, Can> g_kinds; ///< DIAG-GT7-980: of every pixel shader module, for the [look] lines

/// Whether a module's words discard (Shader::Info does not know it of a stored shader).
inline bool Discards(vk::ShaderModule module) {
    const u64 hash = ModuleHash(module);
    std::scoped_lock lock{g_mutex};
    const auto found = g_kinds.find(hash);
    return found != g_kinds.end() && found->second == Can::Discards;
}
#endif

inline bool Among(const std::vector<u32>& list, u64 program) {
    return std::ranges::find(list, static_cast<u32>(program)) != list.end();
}

/// CompileSPV: the words the driver got for a module. `program`: the game's shader; with a list only its shaders' words are kept.
inline void Note(std::span<const u32> code, u64 hash, u64 program) {
    const Wanted& want = Want();
#ifndef RYGT_VR_DEV
    if (!want.on) return;
#endif
    if (hash == 0) return;
    const bool wanted = want.on && (want.all || Among(want.programs, program) || Among(want.discarding, program));
#ifndef RYGT_VR_DEV
    if (!wanted) return;
#endif
    u32 entry = 0;
    size_t place = 0;
    const Can can = Look(code, entry, place);
#ifdef RYGT_VR_DEV
    if (can != Can::NotPixel) {
        std::scoped_lock lock{g_mutex};
        g_kinds.insert_or_assign(hash, can);
    }
#endif
    if (!wanted || (can != Can::Yes && !(can == Can::Discards && Among(want.discarding, program)))) return;
    {
        std::scoped_lock lock{g_mutex};
        if (g_twins.contains(hash)) return;
    }
    Twin twin;
    twin.discards = can == Can::Discards;
    std::vector<u32> words;
    words.reserve(code.size() + 3);
    words.assign(code.begin(), code.begin() + static_cast<std::ptrdiff_t>(place));
    words.insert(words.end(), {(3u << 16) | 16u, entry, 9u}); // OpExecutionMode EarlyFragmentTests
    words.insert(words.end(), code.begin() + static_cast<std::ptrdiff_t>(place), code.end());
    twin.words = Storage::Codec::Encode(words, 1);
    std::scoped_lock lock{g_mutex};
    g_twins.emplace(hash, std::move(twin));
}

/// The module a graphics pipeline takes for its pixel shader: `module`, or its twin with the mode.
/// `fits`: the pipeline has a depth picture and colours and no alpha to coverage.
inline vk::ShaderModule Choose(vk::Device device, vk::ShaderModule module, u64 program, bool fits) {
    const Wanted& want = Want();
    if (!want.on || !module) return module;
    const bool may_discard = Among(want.discarding, program), named = may_discard || Among(want.programs, program);
    vk::ShaderModule taken = module;
    if (fits && (want.all || named)) {
        const u64 hash = ModuleHash(module);
        std::scoped_lock lock{g_mutex};
        if (const auto found = g_twins.find(hash); found != g_twins.end() && (!found->second.discards || may_discard)) {
            Twin& twin = found->second;
            if (!twin.module && !twin.words.empty()) {
                std::vector<u8> plain;
                std::vector<u32> words;
                const bool packed = Storage::Codec::IsCompressed(twin.words); // SPIR-V never begins like a frame
                if (!packed || Storage::Codec::Decompress(twin.words, plain)) {
                    const std::vector<u8>& bytes = packed ? plain : twin.words;
                    words.resize(bytes.size() / sizeof(u32));
                    std::memcpy(words.data(), bytes.data(), words.size() * sizeof(u32));
                }
                if (!words.empty()) {
                    const vk::ShaderModuleCreateInfo info = {
                        .codeSize = words.size() * sizeof(u32),
                        .pCode = words.data(),
                    };
                    const auto [result, made] = device.createShaderModule(info);
                    if (result == vk::Result::eSuccess) {
                        RememberModuleHash(made, words); // the store's key (PipelineCacheFiles)
                        twin.module = made;
                    }
                }
                twin.words = {};
            }
            if (twin.module) taken = twin.module;
        }
    }
    const bool with = taken != module;
    if (fits && named && !with) g_missed.fetch_add(1, std::memory_order_relaxed);
    const u32 count = (with ? g_with : g_without).fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 1 || count % (with ? 50 : 500) == 0) {
        std::fprintf(stderr, "[early] PERF-GT7-981: %u pipelines with the depth test before the shader, %u without, %u named but not possible\n",
                     g_with.load(std::memory_order_relaxed), g_without.load(std::memory_order_relaxed), g_missed.load(std::memory_order_relaxed));
    }
    return taken;
}

} // namespace Vulkan::EarlyDepth
