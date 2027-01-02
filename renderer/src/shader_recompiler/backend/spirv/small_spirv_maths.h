// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/types.h"
#include "shader_recompiler/backend/spirv/small_spirv.h"
#include "shader_recompiler/backend/spirv/small_spirv_repeats.h"

// PERF-SGT-610: what makes a shader quicker to build for the driver, not only smaller. GT7's pixel shaders: 11 % less time on an RTX
// 4070, 17 % on a Radeon 610M. Last bits of a colour may be others than on the PS4; places and depths are not touched. Runs behind
// JoinRepeats, while NoContraction is still told value by value.
namespace Shader::Backend::SPIRV::SmallSpirv {

class Maths {
public:
    /// `nvidia`: reads of a buffer are joined the way that is quicker there; else the way AMD's compiler likes.
    static bool Run(std::vector<u32>& code, u32 parts, bool nvidia) {
        if (!(parts & AllMaths)) return false;
        Maths m;
        if (!m.Read(code)) return false;
        if (parts & HandOver) m.HandFixedOver();
        if (parts & Rounding) m.Fuse();
        if (parts & Decimals) m.ReturnDecimals();
        if ((parts & BlockReads) && nvidia) m.ReadBlocks();
        if ((parts & OneCheck) && m.stage != Compute) { // (nothing gained there, and slower to build on AMD)
            if (nvidia) m.ReadFromStart();
            else m.ReadTogether();
        }
        if (parts & Decimals) m.CarryDecimals();
        m.DropDead();
        if (parts & Rounding) m.LoseExact();
        if (parts & Places) m.LoosenOthers();
        m.DropDead();
        code = m.Write();
        return true;
    }

private:
    using In = std::vector<u32>;
    static constexpr u32 None = ~0u;
    static constexpr u32 Vertex = 0, Domain = 2, Fragment = 4, Compute = 5; // OpEntryPoint's
    std::array<u32, 5> head{};
    std::vector<In> globals, body; // all before the first function; the functions
    u32 glsl = 0, f32 = 0, u32_type = 0, stage = None;
    std::map<std::pair<u32, u32>, u32> constants; // (type, word)
    std::unordered_map<u32, std::pair<u32, u32>> numbers; // constant: (type, word)

    static u32 Op(const In& in) { return in[0] & 0xffff; }
    static In Make(u32 op, std::initializer_list<u32> words) {
        In in{u32(words.size() + 1) << 16 | op};
        in.insert(in.end(), words);
        return in;
    }
    static void Seal(In& in) { in[0] = u32(in.size()) << 16 | (in[0] & 0xffff); }
    u32 New() { return head[3]++; }

    /// Whether an instruction of a function gives a value: type and number in words 1 and 2.
    static bool Gives(const In& in) {
        const u32 op = Op(in);
        switch (op) {
        case 54: case 56: case 62: case 99: case 224: case 225: case 228: case 246: case 247: case 248: case 249: case 250: case 251: case 252:
        case 253: case 254: case 255: case 4416: case 5380: return false;
        default: return in.size() > 2 && (op == 1 || op == 55 || op == 59 || detail::ValuesOf(in).known);
        }
    }

    bool Read(const std::vector<u32>& code) {
        if (code.size() <= 5) return false;
        std::copy_n(code.begin(), 5, head.begin());
        bool inside = false;
        for (size_t at = 5; at < code.size();) {
            const u32 words = code[at] >> 16, op = code[at] & 0xffff;
            if (words == 0 || words > code.size() - at) return false;
            In in(code.begin() + at, code.begin() + at + words);
            at += words;
            inside |= op == 54;
            if (!inside) {
                if (op == 73 || op == 74 || op == 75) return false;
                if (op == 11 && std::string_view{reinterpret_cast<const char*>(&in[2])} == "GLSL.std.450") glsl = in[1];
                if (op == 15 && stage == None) stage = in[1];
                if (op == 22 && in[2] == 32) f32 = in[1];
                if (op == 21 && in[2] == 32 && in[3] == 0) u32_type = in[1];
                if (op == 43 && in.size() == 4) constants[{in[1], in[3]}] = in[2], numbers[in[2]] = {in[1], in[3]};
            }
            (inside ? body : globals).push_back(std::move(in));
        }
        return glsl != 0 && f32 != 0 && u32_type != 0 && !body.empty() && head[3] < code.size() * 4;
    }

    std::vector<u32> Write() const {
        std::vector<u32> out(head.begin(), head.end());
        for (const auto* const part : {&globals, &body}) {
            for (const In& in : *part) out.insert(out.end(), in.begin(), in.end());
        }
        return out;
    }

    u32 Number(u32 type, u32 word) {
        u32& id = constants[{type, word}];
        if (id == 0) id = New(), numbers[id] = {type, word}, globals.push_back(Make(43, {type, id, word}));
        return id;
    }
    u32 VectorType(u32 of, u32 count) {
        for (const In& in : globals) {
            if (Op(in) == 23 && in[2] == of && in[3] == count) return in[1];
        }
        const u32 id = New();
        globals.push_back(Make(23, {id, of, count}));
        return id;
    }
    u32 FunctionType(const In& wanted) { // result type and parameters
        for (const In& in : globals) {
            if (Op(in) == 33 && in.size() == wanted.size() + 2 && std::equal(wanted.begin(), wanted.end(), in.begin() + 2)) return in[1];
        }
        const u32 id = New();
        In in{33, id};
        in.insert(in.end(), wanted.begin(), wanted.end());
        Seal(in);
        globals.push_back(std::move(in));
        return id;
    }

    struct Facts {
        std::vector<u32> made, block, type, uses;      // by value: its instruction, its block's label, its type; how often it is named
        std::vector<u8> exact, keeps, global;          // NoContraction; decorated otherwise or named by what is not known; not of a function
        std::vector<std::vector<u32>> users;
    };
    Facts Look() {
        Facts f;
        const u32 bound = head[3];
        f.made.assign(bound, None), f.block.assign(bound, None), f.type.assign(bound, 0), f.uses.assign(bound, 0);
        f.exact.assign(bound, 0), f.keeps.assign(bound, 0), f.global.assign(bound, 0), f.users.resize(bound);
        for (const In& in : globals) {
            const u32 op = Op(in);
            if (op == 71) (in.size() == 3 && in[2] == 42 ? f.exact : f.keeps)[in[1]] = 1;
            if ((op >= 41 && op <= 52) || op == 59 || op == 1) f.type[in[2]] = in[1], f.global[in[2]] = 1;
        }
        u32 label = None;
        for (u32 i = 0; i < body.size(); ++i) {
            In& in = body[i];
            const u32 op = Op(in);
            if (op == 248) label = in[1];
            const auto of = detail::ValuesOf(in);
            if (!of.known) {
                for (size_t k = 1; k < in.size(); ++k) {
                    if (in[k] < bound) f.keeps[in[k]] = 1, ++f.uses[in[k]];
                }
                continue;
            }
            if (Gives(in)) f.made[in[2]] = i, f.type[in[2]] = in[1], f.block[in[2]] = label;
            detail::EachValue(in, of, [&](u32& id) {
                if (id < bound) ++f.uses[id], f.users[id].push_back(i);
            });
        }
        return f;
    }

    /// What nothing names any more and does nothing else goes, and the marks on it.
    void DropDead() {
        Facts f = Look();
        std::vector<u8> gone(body.size()), dead(head[3]);
        std::vector<u32> todo;
        const auto look = [&](u32 id) {
            if (id >= f.made.size() || f.made[id] == None || f.uses[id] != 0 || f.keeps[id] || dead[id]) return;
            const In& in = body[f.made[id]];
            const u32 op = Op(in);
            if (!detail::Pure(in, glsl) && op != 61 && op != 245 && op != 57 && op != 119) return;
            if (op == 57 && !reads.contains(in[3])) return;
            dead[id] = 1, gone[f.made[id]] = 1, todo.push_back(id);
        };
        for (u32 id = 0; id < head[3]; ++id) look(id);
        while (!todo.empty()) {
            In& in = body[f.made[todo.back()]];
            todo.pop_back();
            detail::EachValue(in, detail::ValuesOf(in), [&](u32& id) {
                if (id < f.uses.size()) --f.uses[id], look(id);
            });
        }
        std::vector<In> left;
        left.reserve(body.size());
        for (size_t i = 0; i < body.size(); ++i) {
            if (!gone[i]) left.push_back(std::move(body[i]));
        }
        body = std::move(left);
        std::erase_if(globals, [&](const In& in) { return Op(in) == 71 && dead[in[1]]; });
        // helper functions nobody calls
        std::unordered_set<u32> called;
        for (const In& in : body) {
            if (Op(in) == 57) called.insert(in[3]);
        }
        left.clear();
        bool out = false;
        for (In& in : body) {
            if (Op(in) == 54) out = reads.contains(in[2]) && !called.contains(in[2]);
            if (!out) left.push_back(std::move(in));
            else if (Op(in) == 55) std::erase_if(globals, [&](const In& mark) { return Op(mark) == 71 && mark[1] == in[2]; });
        }
        body = std::move(left);
    }

    /// Places and depths have to agree between shaders: only pixel shaders that write no depth may round otherwise.
    bool MayRound() const {
        return stage == Fragment && std::ranges::none_of(globals, [](const In& in) { return Op(in) == 16 && in.size() > 2 && in[2] == 12; });
    }

    /// a * b + c is rounded once.
    void Fuse() {
        if (!MayRound()) return;
        Facts f = Look();
        std::vector<u8> taken(head[3]);
        const auto single = [&](u32 id, u32 op) {
            return id < f.made.size() && f.made[id] != None && f.uses[id] == 1 && !f.keeps[id] && !taken[id] && Op(body[f.made[id]]) == op && body[f.made[id]][1] == f32;
        };
        for (In& in : body) {
            if (Op(in) != 129 || in[1] != f32) continue;
            for (const u32 k : {4u, 3u}) {
                if (!single(in[k], 133)) continue;
                const In& times = body[f.made[in[k]]];
                taken[in[k]] = 1;
                in = Make(12, {f32, in[2], glsl, 50, times[3], times[4], in[7 - k]});
                break;
            }
        }
    }

    /// A word that is only ever a decimal is carried on as one.
    void CarryDecimals() {
        Facts f = Look();
        const auto to_decimal = [&](u32 user) { return Op(body[user]) == 124 && body[user][1] == f32; };
        std::vector<u8> in_set(head[3]), gone(body.size());
        std::vector<u32> set;
        for (const In& in : body) {
            if (Op(in) == 245 && in[1] == u32_type && !f.keeps[in[2]]) in_set[in[2]] = 1, set.push_back(in[2]);
        }
        const auto word = [&](u32 id) { const auto it = numbers.find(id); return it != numbers.end() && it->second.first == u32_type; };
        const auto from_decimal = [&](u32 id) { return f.made[id] != None && Op(body[f.made[id]]) == 124 && f.type[body[f.made[id]][3]] == f32; };
        for (bool changed = true; changed;) {
            changed = false;
            for (const u32 id : set) {
                if (!in_set[id]) continue;
                const In& in = body[f.made[id]];
                bool good = !f.users[id].empty();
                for (size_t k = 3; k < in.size(); k += 2) good &= in_set[in[k]] || word(in[k]) || from_decimal(in[k]);
                for (const u32 user : f.users[id]) good &= to_decimal(user) || (Gives(body[user]) && in_set[body[user][2]]);
                if (!good) in_set[id] = 0, changed = true;
            }
        }
        std::unordered_map<u32, u32> same;
        for (const u32 id : set) {
            if (!in_set[id]) continue;
            In& in = body[f.made[id]];
            in[1] = f32;
            for (size_t k = 3; k < in.size(); k += 2) {
                if (in_set[in[k]]) continue;
                in[k] = word(in[k]) ? Number(f32, numbers.at(in[k]).second) : body[f.made[in[k]]][3];
            }
            for (const u32 user : f.users[id]) {
                if (to_decimal(user)) gone[user] = 1, same[body[user][2]] = id;
            }
        }
        // parts of a vector of words, all of them decimals: the vector is taken as decimals once
        std::vector<std::vector<In>> behind(body.size());
        for (u32 i = 0; i < body.size(); ++i) {
            const In& in = body[i];
            if (!Gives(in) || Op(in) == 245 || Op(in) == 55 || f.keeps[in[2]] || f.users[in[2]].size() < 2) continue;
            const auto type = std::ranges::find_if(globals, [&](const In& t) { return Op(t) == 23 && t[1] == in[1] && t[2] == u32_type; });
            if (type == globals.end()) continue;
            const u32 count = (*type)[3];
            const bool good = std::ranges::all_of(f.users[in[2]], [&](u32 user) {
                const In& part = body[user];
                return Op(part) == 81 && part.size() == 5 && !f.keeps[part[2]] && !f.users[part[2]].empty() && std::ranges::all_of(f.users[part[2]], to_decimal);
            });
            if (!good) continue;
            const u32 whole = New();
            behind[i].push_back(Make(124, {VectorType(f32, count), whole, in[2]}));
            for (const u32 user : f.users[in[2]]) {
                In& part = body[user];
                part[1] = f32, part[3] = whole;
                for (const u32 last : f.users[part[2]]) gone[last] = 1, same[body[last][2]] = part[2];
            }
        }
        std::vector<In> left;
        left.reserve(body.size());
        for (size_t i = 0; i < body.size(); ++i) {
            if (!gone[i]) left.push_back(std::move(body[i]));
            for (In& in : behind[i]) left.push_back(std::move(in));
        }
        const auto now = [&](u32 id) {
            for (auto it = same.find(id); it != same.end(); it = same.find(id)) id = it->second;
            return id;
        };
        for (In& in : left) detail::EachValue(in, detail::ValuesOf(in), [&](u32& id) { id = now(id); });
        body = std::move(left);
    }


    /// Pixel shaders without NoContraction: the driver may round once where the PS4 rounded twice. Not what becomes a whole number: one
    /// that falls the other way is another light, map or layer for a whole patch of the picture, not a slightly other colour (the
    /// ceiling of GT7's tunnels had dark wedges). That is 0.6 % of the marks.
    void LoseExact() {
        if (!MayRound()) return;
        Facts f = Look();
        std::vector<u32> todo;
        for (In& in : body) {
            if (Op(in) != 109 && Op(in) != 110) continue; // OpConvertFToU, OpConvertFToS
            detail::EachValue(in, detail::ValuesOf(in), [&](u32& id) { todo.push_back(id); });
        }
        std::vector<u8> strict(head[3]);
        while (!todo.empty()) {
            const u32 id = todo.back();
            todo.pop_back();
            if (id >= strict.size() || strict[id]) continue;
            strict[id] = 1;
            if (f.made[id] != None) detail::EachValue(body[f.made[id]], detail::ValuesOf(body[f.made[id]]), [&](u32& value) { todo.push_back(value); });
        }
        std::erase_if(globals, [&](const In& in) { return Op(in) == 71 && in.size() == 3 && in[2] == 42 && !(in[1] < strict.size() && strict[in[1]]); });
    }

    /// What a position, a clip distance or a branch is made of is rounded as on the PS4: depth and colour passes, and patches side by
    /// side, must agree to the last bit. What only the pixel shader gets (coordinates, normals, colours) need not. Only where the
    /// shader writes the position itself: another's outputs become one in the hull and domain shaders behind it.
    void LoosenOthers() {
        if (stage != Vertex && stage != Domain) return;
        std::unordered_set<u32> built_in, located, position, outputs;
        for (const In& in : globals) {
            const u32 op = Op(in);
            if (op == 71 && in.size() > 3 && in[2] == 11) { built_in.insert(in[1]); if (in[3] == 0) position.insert(in[1]); }
            if (op == 71 && in.size() > 3 && in[2] == 30) located.insert(in[1]);
            if (op == 59 && in[3] == 3) outputs.insert(in[2]);
        }
        Facts f = Look();
        const auto root = [&](u32 pointer) {
            while (pointer < f.made.size() && f.made[pointer] != None && Op(body[f.made[pointer]]) == 65) pointer = body[f.made[pointer]][3];
            return pointer;
        };
        std::vector<u32> todo;
        const auto all_of = [&](In& in) { detail::EachValue(in, detail::ValuesOf(in), [&](u32& id) { todo.push_back(id); }); };
        bool places = false;
        for (In& in : body) {
            const u32 op = Op(in);
            if (op == 62) {
                const u32 to = root(in[1]);
                places |= position.contains(to);
                if (outputs.contains(to) && located.contains(to) && !built_in.contains(to)) continue;
            } else if (Gives(in) && op != 57) {
                continue; // only as far as something below needs it
            }
            if (!detail::ValuesOf(in).known) return;
            all_of(in); // stores, branches, returns, and what a function is called with
        }
        if (!places) return;
        std::vector<u8> strict(head[3]);
        while (!todo.empty()) {
            const u32 id = todo.back();
            todo.pop_back();
            if (id >= strict.size() || strict[id]) continue;
            strict[id] = 1;
            if (f.made[id] != None) all_of(body[f.made[id]]);
        }
        std::erase_if(globals, [&](const In& in) { return Op(in) == 71 && in.size() == 3 && in[2] == 42 && in[1] < strict.size() && !strict[in[1]] && f.made[in[1]] != None; });
    }

    // ---- buffer reads
    struct ReadFunction {
        size_t first = 0, last = 0; // its instructions
        std::vector<u32> parameters;
        u32 words = 0, type = 0;
    };
    std::unordered_map<u32, ReadFunction> reads; // the small functions that only read

    void FindReads() {
        reads.clear();
        u32 name = 0;
        bool good = false;
        for (size_t i = 0; i < body.size(); ++i) {
            const In& in = body[i];
            const u32 op = Op(in);
            if (op == 54) name = in[2], good = true, reads[name] = {.first = i, .type = in[1]};
            auto& r = reads[name];
            r.words += u32(in.size());
            if (op == 55) r.parameters.push_back(in[2]);
            if (op != 54 && op != 55 && op != 56 && op != 248 && op != 61 && op != 254 && op != 57 && !detail::Pure(in, glsl)) good = false;
            if (op == 56) {
                r.last = i + 1;
                if (!good || r.parameters.empty() || r.words > 200) reads.erase(name);
            }
        }
    }

    /// Put in front of the function that is the shader, which is the last one.
    void AddFunction(std::vector<In> made) {
        size_t at = body.size();
        while (at > 0 && Op(body[at - 1]) != 54) --at;
        body.insert(body.begin() + (at - 1), std::make_move_iterator(made.begin()), std::make_move_iterator(made.end()));
    }

    /// A function that reads a word gives a decimal if more of its calls want one; the others take the word of it.
    void ReturnDecimals() {
        FindReads();
        Facts f = Look();
        const auto decimal = [&](u32 user) { return Op(body[user]) == 124 && body[user][1] == f32; };
        std::map<u32, int> better; // function: how many type changes fewer
        for (const In& in : body) {
            if (Op(in) != 57 || in[1] != u32_type || !reads.contains(in[3])) continue;
            if (f.keeps[in[2]]) { better[in[3]] = -100000; continue; }
            const auto& users = f.users[in[2]];
            const size_t decimals = std::ranges::count_if(users, decimal);
            better[in[3]] += int(decimals) - int(decimals != users.size());
        }
        std::vector<u8> gone(body.size());
        std::unordered_map<u32, u32> same;
        std::vector<std::vector<In>> behind(body.size());
        bool any = false;
        for (const auto& [function, gain] : better) {
            if (gain * 4 <= 12) continue; // a type of its own, a type change in it
            const ReadFunction& r = reads[function];
            if (r.type != u32_type) continue;
            any = true;
            In type{f32};
            for (size_t i = r.first; i < r.last; ++i) {
                In& in = body[i];
                if (Op(in) == 55) type.push_back(in[1]);
                if (Op(in) == 254) { // the value is taken as a decimal where it is given back
                    const u32 value = New();
                    behind[i - 1].push_back(Make(124, {f32, value, in[1]}));
                    in[1] = value;
                }
            }
            In& head_line = body[r.first];
            head_line[1] = f32, head_line[4] = FunctionType(type);
            for (u32 i = 0; i < body.size(); ++i) {
                In& in = body[i];
                if (Op(in) != 57 || in[3] != function) continue;
                const auto& users = f.users[in[2]];
                const u32 word = in[2], value = New();
                in[1] = f32, in[2] = value;
                bool words = false;
                for (const u32 user : users) {
                    if (decimal(user)) gone[user] = 1, same[body[user][2]] = value;
                    else words = true;
                }
                if (words) behind[i].push_back(Make(124, {u32_type, word, value}));
            }
        }
        if (!any) return;
        std::vector<In> left;
        left.reserve(body.size());
        for (size_t i = 0; i < body.size(); ++i) {
            if (!gone[i]) left.push_back(std::move(body[i]));
            for (In& in : behind[i]) left.push_back(std::move(in));
        }
        for (In& in : left) detail::EachValue(in, detail::ValuesOf(in), [&](u32& id) { if (const auto it = same.find(id); it != same.end()) id = it->second; });
        body = std::move(left);
        FindReads();
    }

    /// Three or four neighbouring constants are read from memory in one go. NVIDIA only: a Radeon 610M drew wrong pictures with it.
    void ReadBlocks() {
        FindReads();
        Facts f = Look();
        struct Call {
            u32 at, place;
        };
        std::map<std::vector<u32>, std::vector<Call>> groups; // block, function, pointer
        u32 label = 0;
        for (u32 i = 0; i < body.size(); ++i) {
            const In& in = body[i];
            if (Op(in) == 248) label = in[1];
            if (Op(in) != 57 || in.size() != 6 || !reads.contains(in[3]) || f.keeps[in[2]]) continue;
            if (const auto it = numbers.find(in[5]); it != numbers.end()) groups[{label, in[3], in[4]}].push_back({i, it->second.second});
        }
        std::map<std::pair<u32, u32>, std::vector<std::vector<Call>>> runs; // (function, how many)
        for (auto& [key, calls] : groups) {
            std::ranges::sort(calls, {}, &Call::place);
            for (size_t i = 0; i < calls.size();) {
                size_t n = 1;
                while (i + n < calls.size() && n < 4 && calls[i + n].place == calls[i].place + n) ++n;
                if (n >= 3) runs[{key[1], u32(n)}].push_back({calls.begin() + i, calls.begin() + i + n});
                i += n;
            }
        }
        std::vector<std::vector<In>> before(body.size());
        std::vector<u8> gone(body.size());
        std::vector<std::vector<In>> made;
        for (const auto& [kind, list] : runs) {
            const auto [function, n] = kind;
            if (list.size() < 3) continue;
            const ReadFunction r = reads[function];
            In chain, load;
            for (size_t i = r.first; i < r.last; ++i) {
                if (Op(body[i]) == 65) chain = body[i];
                if (Op(body[i]) == 61) load = body[i];
            }
            if (chain.size() != 6 || load.size() != 6 || load[4] != 2 || load[3] != chain[2]) continue; // as EmitContext::flat_read is made
            const u32 pointer = body[r.first + 1][1], words = VectorType(load[1], n), given = VectorType(r.type, n);
            u32 to = 0;
            for (const In& in : globals) {
                if (Op(in) == 32 && in[2] == 5349 && in[3] == words) to = in[1];
            }
            if (to == 0) to = New(), globals.push_back(Make(32, {to, 5349, words}));
            const u32 name = New(), from = New(), place = New(), first = New(), several = New(), value = New();
            std::vector<In> out;
            out.push_back(Make(54, {given, name, 0, FunctionType({given, pointer, u32_type})}));
            out.push_back(Make(55, {pointer, from}));
            out.push_back(Make(55, {u32_type, place}));
            out.push_back(Make(248, {New()}));
            out.push_back(Make(65, {chain[1], first, from, chain[4], place}));
            out.push_back(Make(124, {to, several, first}));
            out.push_back(Make(61, {words, value, several, 2, 4}));
            u32 result = value;
            if (given != words) out.push_back(Make(124, {given, result = New(), value}));
            out.push_back(Make(254, {result}));
            out.push_back(Make(56, {}));
            made.push_back(std::move(out));
            AddMarks({Make(71, {from, 20})}); // Aliased
            for (const auto& run : list) {
                const u32 at = std::ranges::min(run, {}, &Call::at).at, whole = New();
                before[at].push_back(Make(57, {given, whole, name, body[at][4], body[run[0].at][5]}));
                for (u32 k = 0; k < n; ++k) gone[run[k].at] = 1, before[at].push_back(Make(81, {r.type, body[run[k].at][2], whole, k}));
            }
        }
        if (made.empty()) return;
        std::vector<In> left;
        for (size_t i = 0; i < body.size(); ++i) {
            for (In& in : before[i]) left.push_back(std::move(in));
            if (!gone[i]) left.push_back(std::move(body[i]));
        }
        body = std::move(left);
        for (auto& function : made) AddFunction(std::move(function));
        FindReads();
    }

    struct Call {
        u32 at, offset;
    };
    struct Place {
        u32 from, offset; // the value it counts from, 0: nothing
    };
    Place PlaceOf(const Facts& f, u32 from) const {
        u32 offset = 0;
        for (bool more = true; more && f.made[from] != None && Op(body[f.made[from]]) == 128;) {
            const In& sum = body[f.made[from]];
            more = false;
            for (const u32 k : {3u, 4u}) {
                const auto it = numbers.find(sum[k]);
                if (it != numbers.end()) { from = sum[7 - k], offset += it->second.second, more = true; break; }
            }
        }
        if (const auto it = numbers.find(from); it != numbers.end()) offset += it->second.second, from = 0;
        return {from, offset};
    }

    /// Two to four neighbouring words of a guest buffer by one call, where each checked its place and worked out its address for itself:
    /// the first word's place decides for all of them.
    void ReadTogether() {
        FindReads();
        Facts f = Look();
        std::map<std::vector<u32>, std::vector<Call>> groups; // block, stretch without a write, function, slot, start, size, what the place counts from (0: nothing)
        u32 label = 0, stretch = 0;
        for (u32 i = 0; i < body.size(); ++i) {
            const In& in = body[i];
            const u32 op = Op(in);
            if (op == 248) label = in[1];
            if (op == 62 || op == 99 || (op >= 224 && op <= 242) || (op == 57 && !reads.contains(in[3]))) ++stretch;
            if (op != 57 || in.size() != 8 || !reads.contains(in[3]) || f.keeps[in[2]]) continue;
            const auto [from, offset] = PlaceOf(f, in[7]);
            groups[{label, stretch, in[3], in[4], in[5], in[6], from}].push_back({i, offset});
        }
        struct Run {
            std::vector<Call> calls;
            u32 from;
        };
        std::map<std::pair<u32, u32>, std::vector<Run>> runs; // (function, how many at once)
        for (auto& [key, calls] : groups) {
            std::ranges::sort(calls, {}, &Call::offset);
            for (size_t i = 0; i < calls.size();) {
                size_t n = 1;
                while (i + n < calls.size() && n < 4 && calls[i + n].offset == calls[i].offset + n) ++n;
                if (n > 1) runs[{key[2], u32(n)}].push_back({{calls.begin() + i, calls.begin() + i + n}, key[6]});
                i += n;
            }
        }
        std::vector<std::vector<In>> before(body.size());
        std::vector<u8> gone(body.size());
        std::vector<std::vector<In>> made;
        for (const auto& [kind, list] : runs) {
            const auto [function, n] = kind;
            if (list.size() < 2) continue;
            const ReadFunction r = reads[function];
            In chain, load;
            u32 bounds = 0, truth = 0;
            for (size_t i = r.first; i < r.last; ++i) {
                const u32 op = Op(body[i]);
                if (op == 65) chain = body[i];
                if (op == 61) load = body[i];
                if (op == 178) ++bounds, truth = body[i][1];
            }
            // as EmitContext::DefineBufferReads makes it
            if (r.parameters.size() != 4 || bounds != 1 || chain.size() != 7 || load.size() != 4 || load[3] != chain[2] || chain[4] != r.parameters[0]) continue;
            if (std::ranges::any_of(globals, [&](const In& in) { return Op(in) == 71 && (in[1] == chain[2] || in[1] == load[2]); })) continue;
            const u32 words = VectorType(load[1], n), given = VectorType(r.type, n), name = New();
            const auto sum = [&](std::vector<In>& out, u32 op, u32 type, u32 a, u32 b) { const u32 id = New(); out.push_back(Make(op, {type, id, a, b})); return id; };
            std::array<u32, 4> p; // slot, start, size, place of the first word
            std::vector<In> out;
            out.push_back(Make(54, {given, name, 0, FunctionType({given, u32_type, u32_type, u32_type, u32_type})}));
            for (u32& id : p) id = New(), out.push_back(Make(55, {u32_type, id}));
            out.push_back(Make(248, {New()}));
            const u32 two = Number(u32_type, 2), outside = Number(u32_type, 0xFFFFFFF0u); // past any buffer, and so are the three behind it
            const u32 byte = sum(out, 196, u32_type, p[3], two);
            const u32 element = sum(out, 194, u32_type, sum(out, 128, u32_type, p[1], byte), two);
            const u32 end = sum(out, 128, u32_type, byte, Number(u32_type, 4));
            const u32 no_wrap = sum(out, 174, truth, end, byte), fits = sum(out, 178, truth, end, p[2]), inside = sum(out, 167, truth, fits, no_wrap);
            In together{80, words, New()};
            for (u32 k = 0; k < n; ++k) {
                const u32 place = k != 0 ? sum(out, 128, u32_type, element, Number(u32_type, k)) : element, at = New();
                out.push_back(Make(169, {u32_type, at, inside, place, outside}));
                const u32 pointer = New(), value = New();
                out.push_back(Make(65, {chain[1], pointer, chain[3], p[0], chain[5], at}));
                out.push_back(Make(61, {load[1], value, pointer}));
                together.push_back(value);
            }
            u32 result = together[2];
            Seal(together);
            out.push_back(std::move(together));
            if (given != words) { const u32 value = result; out.push_back(Make(124, {given, result = New(), value})); }
            out.push_back(Make(254, {result}));
            out.push_back(Make(56, {}));
            made.push_back(std::move(out));
            for (const Run& run : list) {
                const u32 at = std::ranges::min(run.calls, {}, &Call::at).at, whole = New(), offset = run.calls[0].offset;
                const In in = body[at];
                u32 place = run.from;
                if (run.from == 0) place = Number(u32_type, offset);
                else if (offset != 0) place = sum(before[at], 128, u32_type, run.from, Number(u32_type, offset));
                before[at].push_back(Make(57, {given, whole, name, in[4], in[5], in[6], place}));
                for (u32 k = 0; k < n; ++k) gone[run.calls[k].at] = 1, before[at].push_back(Make(81, {r.type, body[run.calls[k].at][2], whole, k}));
            }
        }
        if (made.empty()) return;
        std::vector<In> left;
        for (size_t i = 0; i < body.size(); ++i) {
            for (In& in : before[i]) left.push_back(std::move(in));
            if (!gone[i]) left.push_back(std::move(body[i]));
        }
        body = std::move(left);
        for (auto& function : made) AddFunction(std::move(function));
        FindReads();
    }

    /// The page table walk (EmitContext::DefineDirectTranslate) read its table's address and the zero page's from the row
    /// table in every call, 246 times in GT7's largest compute shader. Push constants and uniform buffers don't change while a
    /// shader runs: what comes from nothing else is worked out at the shader's start and handed over.
    void HandFixedOver() {
        std::vector<size_t> starts;
        for (size_t i = 0; i < body.size(); ++i) {
            if (Op(body[i]) == 54) starts.push_back(i);
        }
        if (starts.size() < 2) return;
        std::unordered_set<u32> global, steady; // steady: variables of push constants and uniform buffers
        for (const In& in : globals) {
            const u32 op = Op(in);
            if ((op >= 41 && op <= 52) || op == 59) global.insert(in[2]);
            if (op == 59 && (in[3] == 9 || in[3] == 2)) steady.insert(in[2]);
        }
        std::unordered_map<u32, u32> called, elsewhere;
        for (size_t i = 0; i < body.size(); ++i) {
            if (Op(body[i]) == 57) ++(i >= starts.back() ? called : elsewhere)[body[i][3]];
        }
        std::vector<In> start;
        std::map<std::vector<u32>, u32> known;             // what is in `start` already
        std::unordered_map<u32, std::vector<u32>> handed;  // function: what its calls give it as well
        std::vector<u8> gone(body.size());
        std::vector<std::vector<In>> behind(body.size());
        for (size_t n = 0; n + 1 < starts.size(); ++n) {
            const u32 name = body[starts[n]][2];
            if (called[name] < 2 || elsewhere.contains(name)) continue;
            std::unordered_map<u32, size_t> fixed;
            std::unordered_set<u32> pointers;
            const auto all_fixed = [&](In& in) {
                bool yes = true;
                detail::EachValue(in, detail::ValuesOf(in), [&](u32& id) { yes &= global.contains(id) || fixed.contains(id); });
                return yes;
            };
            for (size_t i = starts[n]; i < starts[n + 1]; ++i) {
                In& in = body[i];
                const u32 op = Op(in);
                if (op == 65 ? (steady.contains(in[3]) && all_fixed(in)) : op == 61 ? (pointers.contains(in[3]) && in.size() == 4) : (Gives(in) && op != 55 && detail::Pure(in, glsl) && all_fixed(in))) {
                    fixed[in[2]] = i;
                    if (op == 65) pointers.insert(in[2]);
                }
            }
            std::vector<u32> need;
            bool good = true;
            size_t label = 0;
            for (size_t i = starts[n]; i < starts[n + 1]; ++i) {
                In& in = body[i];
                if (Op(in) == 248 && label == 0) label = i;
                if (Gives(in) && fixed.contains(in[2])) continue;
                const auto of = detail::ValuesOf(in);
                if (!of.known) { good &= Op(in) == 54 || Op(in) == 55 || Op(in) == 56 || Op(in) == 248; continue; }
                detail::EachValue(in, of, [&](u32& id) { if (fixed.contains(id) && std::ranges::find(need, id) == need.end()) need.push_back(id); });
            }
            if (!good || label == 0 || need.empty() || need.size() > 4 || std::ranges::any_of(need, [&](u32 id) { return pointers.contains(id); })) continue;
            std::unordered_map<u32, u32> now; // its value: the one in `start`
            In type{body[starts[n]][1]};
            for (size_t i = starts[n]; i < starts[n + 1]; ++i) {
                In& in = body[i];
                if (Op(in) == 55) type.push_back(in[1]);
                if (!Gives(in) || !fixed.contains(in[2])) continue;
                In copy = in;
                detail::EachValue(copy, detail::ValuesOf(copy), [&](u32& id) { if (const auto it = now.find(id); it != now.end()) id = it->second; });
                copy[2] = 0;
                u32& id = known[copy];
                if (id == 0) id = New(), copy[2] = id, start.push_back(std::move(copy));
                now[in[2]] = id;
                gone[i] = 1;
            }
            for (const u32 id : need) {
                const u32 kind = body[fixed[id]][1];
                type.push_back(kind), behind[label - 1].push_back(Make(55, {kind, id}));
                handed[name].push_back(now[id]);
            }
            body[starts[n]][4] = FunctionType(type);
        }
        if (handed.empty()) return;
        std::vector<In> left;
        left.reserve(body.size() + start.size());
        bool placed = false;
        for (size_t i = 0; i < body.size(); ++i) {
            if (i > starts.back() + 1 && !placed && Op(body[i]) != 59) { // behind the shader's own variables
                left.insert(left.end(), std::make_move_iterator(start.begin()), std::make_move_iterator(start.end()));
                placed = true;
            }
            if (gone[i]) continue;
            In& in = body[i];
            if (Op(in) == 57) {
                if (const auto it = handed.find(in[3]); it != handed.end()) in.insert(in.end(), it->second.begin(), it->second.end()), Seal(in);
            }
            left.push_back(std::move(in));
            for (In& more : behind[i]) left.push_back(std::move(more));
        }
        body = std::move(left);
    }

    /// The same for all words up to 16 behind the first, with gaps between them: the first one's place is worked out and checked by one
    /// call, each word is read from there by another.
    void ReadFromStart() {
        FindReads();
        Facts f = Look();
        std::map<std::vector<u32>, std::vector<Call>> groups; // function, block, stretch without a write, slot, start, size, what the place counts from
        u32 label = 0, stretch = 0;
        for (u32 i = 0; i < body.size(); ++i) {
            const In& in = body[i];
            const u32 op = Op(in);
            if (op == 248) label = in[1];
            if (op == 62 || op == 99 || (op >= 224 && op <= 242) || (op == 57 && !reads.contains(in[3]))) ++stretch;
            if (op != 57 || in.size() != 8 || !reads.contains(in[3])) continue;
            const auto [from, offset] = PlaceOf(f, in[7]);
            groups[{in[3], label, stretch, in[4], in[5], in[6], from}].push_back({i, offset});
        }
        std::vector<std::vector<In>> before(body.size());
        std::vector<std::vector<In>> made;
        const auto sum = [&](std::vector<In>& out, u32 op, u32 type, u32 a, u32 b) { const u32 id = New(); out.push_back(Make(op, {type, id, a, b})); return id; };
        u32 function = 0, first_part = 0, second_part = 0; // of `function`: what is shared, and a word read with it
        for (auto& [key, calls] : groups) {
            if (key[0] != function) {
                function = key[0], first_part = second_part = 0;
                const ReadFunction r = reads[function];
                In chain, load;
                u32 bounds = 0, truth = 0;
                for (size_t i = r.first; i < r.last; ++i) {
                    const u32 op = Op(body[i]);
                    if (op == 65) chain = body[i];
                    if (op == 61) load = body[i];
                    if (op == 178) ++bounds, truth = body[i][1];
                }
                if (r.parameters.size() == 4 && bounds == 1 && chain.size() == 7 && load.size() == 4 && load[3] == chain[2] && chain[4] == r.parameters[0] &&
                    std::ranges::none_of(globals, [&](const In& in) { return Op(in) == 71 && (in[1] == chain[2] || in[1] == load[2]); })) {
                    first_part = New(), second_part = New();
                    const u32 two = Number(u32_type, 2), outside = Number(u32_type, 0xFFFFFF00u); // past any buffer, and so are the 16 behind it
                    std::vector<In> out;
                    const u32 start = New(), size = New(), place = New();
                    out.push_back(Make(54, {u32_type, first_part, 0, FunctionType({u32_type, u32_type, u32_type, u32_type})}));
                    for (const u32 id : {start, size, place}) out.push_back(Make(55, {u32_type, id}));
                    out.push_back(Make(248, {New()}));
                    const u32 byte = sum(out, 196, u32_type, place, two), end = sum(out, 128, u32_type, byte, Number(u32_type, 4));
                    const u32 no_wrap = sum(out, 174, truth, end, byte), fits = sum(out, 178, truth, end, size), inside = sum(out, 167, truth, fits, no_wrap);
                    const u32 element = sum(out, 194, u32_type, sum(out, 128, u32_type, start, byte), two), given = New();
                    out.push_back(Make(169, {u32_type, given, inside, element, outside}));
                    out.push_back(Make(254, {given}));
                    out.push_back(Make(56, {}));
                    made.push_back(std::move(out));
                    out.clear();
                    const u32 slot = New(), index = New();
                    out.push_back(Make(54, {r.type, second_part, 0, FunctionType({r.type, u32_type, u32_type})}));
                    for (const u32 id : {slot, index}) out.push_back(Make(55, {u32_type, id}));
                    out.push_back(Make(248, {New()}));
                    const u32 pointer = New(), value = New();
                    u32 result = value;
                    out.push_back(Make(65, {chain[1], pointer, chain[3], slot, chain[5], index}));
                    out.push_back(Make(61, {load[1], value, pointer}));
                    if (r.type != load[1]) out.push_back(Make(124, {r.type, result = New(), value}));
                    out.push_back(Make(254, {result}));
                    out.push_back(Make(56, {}));
                    made.push_back(std::move(out));
                }
            }
            if (first_part == 0) continue;
            std::ranges::sort(calls, {}, &Call::offset);
            for (size_t i = 0; i < calls.size();) {
                size_t n = 1;
                while (i + n < calls.size() && calls[i + n].offset - calls[i].offset < 16) ++n;
                if (n > 1) {
                    const std::span<const Call> run{calls.data() + i, n};
                    const u32 at = std::ranges::min(run, {}, &Call::at).at, offset = run[0].offset, from = key[6], shared = New();
                    const In in = body[at];
                    u32 place = from;
                    if (from == 0) place = Number(u32_type, offset);
                    else if (offset != 0) place = sum(before[at], 128, u32_type, from, Number(u32_type, offset));
                    before[at].push_back(Make(57, {u32_type, shared, first_part, in[5], in[6], place}));
                    for (const Call& call : run) {
                        In& one = body[call.at];
                        const u32 more = call.offset - offset;
                        const u32 there = more == 0 ? shared : sum(before[call.at], 128, u32_type, shared, Number(u32_type, more));
                        one = Make(57, {one[1], one[2], second_part, one[4], there});
                    }
                }
                i += n;
            }
        }
        if (made.empty()) return;
        std::vector<In> left;
        for (size_t i = 0; i < body.size(); ++i) {
            for (In& in : before[i]) left.push_back(std::move(in));
            left.push_back(std::move(body[i]));
        }
        body = std::move(left);
        for (auto& function : made) AddFunction(std::move(function));
        FindReads();
    }

    void AddMarks(std::vector<In> marks) {
        const auto at = std::ranges::find_if(globals, [](const In& in) { const u32 op = Op(in); return op >= 19 && op != 71 && op != 72; });
        globals.insert(at, std::make_move_iterator(marks.begin()), std::make_move_iterator(marks.end()));
    }
};

} // namespace Shader::Backend::SPIRV::SmallSpirv
