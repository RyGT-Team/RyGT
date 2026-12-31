// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <deque>
#include <unordered_map>

#include "common/types.h"

namespace Vulkan {

/// PERF-GT7-1199 (SHADGT_VR_WET_SKIP): which draws of a view gave no pixel lately. GT7 draws the scene once more for a wet road, and at
/// the end of Suzuka's second turn 85 % of those draws lie wholly behind others.
///
/// Draws are known again by what they draw (`key`), several of the same key only together. In every `Every`th picture, another one for each
/// key, all of a key are drawn and asked how many pixels passed. After `Agree` such looks without any, all are left out in the pictures
/// between, as long as there are as many of them as at the look. One pixel, another number or a gap: drawn again. So what comes into view
/// may be late by the pictures up to the next look and until its answer is read.
///
/// The recorder's thread only. The queries themselves are the caller's.
class HiddenDraws {
public:
    static constexpr u32 Slots = 4096, NoSlot = ~0u;
    static constexpr u64 Every = 4, Agree = 2, Gap = 3, Holds = 3 * Every;
    static constexpr size_t MostKeys = 8192;

    enum class Say { Draw, DrawAndAsk, LeaveOut };

    /// One draw of this picture; all of them have to come here, or a look is not whole. `may_skip` false: only learns.
    Say Next(u64 key, u64 frame, bool may_skip) {
        Kin& kin = Find(key);
        last = &kin, last_key = key;
        if (kin.frame != frame) NewPicture(kin, key, frame);
        ++kin.now;
        if (kin.looks) return Say::DrawAndAsk;
        const bool out = may_skip && kin.agreed >= Agree && frame - kin.agreed_frame <= Holds && kin.before == kin.known && kin.now <= kin.known;
        return out ? Say::LeaveOut : Say::Draw;
    }

    /// The draw Next() was asked about last went into the one before it (the other eye's): that one's answer holds for both.
    void Joined() {
        if (last && last->looks) ++last->answered;
    }

    /// The draw before was left out, and this one is its other eye's: so is this. False: ask Next().
    bool LeftOutToo(u64 frame) {
        if (!last || last->frame != frame || last->looks || last->now >= last->known) return false;
        ++last->now;
        return true;
    }

    /// The other eye's draw was joined without Next().
    void JoinedUnasked() {
        if (!last) return;
        ++last->now;
        Joined();
    }

    /// Nothing more belongs to the last draw.
    void Forget() {
        last = nullptr;
    }

    /// A query for the draw Next() was asked about last, NoSlot: none free. `tick`: the work it is part of.
    u32 Ask(u64 tick) {
        if (!last || !last->looks || asked.size() >= Slots) return NoSlot;
        const u32 slot = next_slot;
        next_slot = (next_slot + 1) % Slots;
        asked.push_back({last_key, last->frame, tick, slot});
        ++last->answered, ++last->asked;
        return slot;
    }

    /// Takes the answers of finished work. `pixels(first, count, into)`: how many passed (it makes the slots ready for the next ones, too).
    void Read(auto&& finished, auto&& pixels) {
        size_t count = 0;
        while (count < asked.size() && finished(asked[count].tick)) ++count;
        while (count != 0) { // slots in one stretch, up to the end of the pool
            const u32 first = asked.front().slot;
            const u32 some = static_cast<u32>(std::min<size_t>(count, Slots - first));
            pixels(first, some, answers.data());
            for (u32 i = 0; i < some; ++i) Take(asked[i], answers[i]);
            asked.erase(asked.begin(), asked.begin() + some);
            count -= some;
        }
    }

    u64 came_back = 0; ///< left out until then, and seen at the next look
    u64 back_pixels = 0, back_most = 0; ///< how many pixels those had then, in all and at most

private:
    struct Asked {
        u64 key, frame, tick;
        u32 slot;
    };
    void Take(const Asked& one, u64 pixels) {
        const bool seen = pixels != 0;
        const auto at = kins.find(one.key);
        if (at == kins.end()) return;
        Kin& kin = at->second;
        if (seen) {
            if (kin.agreed >= Agree) ++came_back, back_pixels += pixels, back_most = std::max(back_most, pixels);
            kin.agreed = 0;
        }
        if (kin.told_frame != one.frame) kin.told_frame = one.frame, kin.told = 0, kin.told_seen = false;
        ++kin.told;
        kin.told_seen |= seen;
    }

    struct Kin {
        u64 key = 0;
        Kin* next = nullptr; ///< the one after it, last time: the game draws in much the same order every picture
        u64 frame = 0;
        u32 now = 0, before = 0; ///< draws in this picture so far, and in the one before
        u32 answered = 0;        ///< of this look's draws, those with a query or in another one's
        u32 asked = 0;           ///< its queries
        u32 known = 0;           ///< how many the looks that agreed had
        u64 agreed = 0, agreed_frame = 0; ///< looks in a row without a pixel, and the last one's picture
        bool looks = false; ///< this picture is a look
        // The last whole look, and what is told of it.
        u64 look_frame = 0, told_frame = ~u64{0};
        u32 look_draws = 0, look_asked = 0, told = 0;
        bool look_whole = false, told_seen = false;
    };

    Kin& Find(u64 key) {
        if (chain && chain->next && chain->next->key == key) return *(chain = chain->next);
        if (kins.size() >= MostKeys && !kins.contains(key)) {
            kins.clear(); // (the answers still to come find nothing)
            last = chain = nullptr;
        }
        Kin& kin = kins[key];
        kin.key = key;
        if (chain) chain->next = &kin;
        return *(chain = &kin);
    }

    void NewPicture(Kin& kin, u64 key, u64 frame) {
        if (kin.looks) kin.look_frame = kin.frame, kin.look_draws = kin.now, kin.look_asked = kin.asked, kin.look_whole = kin.answered >= kin.now;
        if (kin.look_draws != 0 && kin.told_frame == kin.look_frame && kin.told == kin.look_asked) {
            if (!kin.told_seen && kin.look_whole) {
                kin.agreed = kin.known == kin.look_draws ? kin.agreed + 1 : 1;
                kin.known = kin.look_draws;
                kin.agreed_frame = kin.look_frame;
            } else {
                kin.agreed = 0;
            }
            kin.told = 0, kin.look_draws = 0;
        }
        const bool gap = frame - kin.frame > Gap;
        if (gap) kin.agreed = 0, kin.look_draws = 0, kin.told = 0;
        kin.before = gap ? 0 : kin.now;
        kin.frame = frame, kin.now = 0, kin.answered = 0, kin.asked = 0;
        // Its turn, or its turns fell into pictures without it: what is known grows old.
        kin.looks = (frame + (key >> 32)) % Every == 0 || (kin.agreed >= Agree && frame - kin.agreed_frame > Holds);
    }

    std::unordered_map<u64, Kin> kins;
    std::deque<Asked> asked;
    std::array<u64, Slots> answers{};
    Kin* last = nullptr;  ///< the draw Next() was asked about, until Forget()
    Kin* chain = nullptr; ///< the same, but kept: whose `next` is guessed
    u64 last_key = 0;
    u32 next_slot = 0;
};

} // namespace Vulkan
