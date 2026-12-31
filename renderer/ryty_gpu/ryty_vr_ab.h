// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

/// DIAG-GT7-419: two ways of doing something compared within one run. Launches of the same build differ by
/// 6 % (Tokyo, 2026-12-21), so a change of a few percent can't be seen between two of them. With RYGT_VR_AB=1
/// Side() goes old, new, new, old in stretches of half a second in a race, and what a job and a picture took
/// on each side is written with its uncertainty. Without it, and in a release, Side() is always the new way.
namespace Vulkan::RytyVr::Ab {
#ifdef RYGT_VR_DEV
inline const bool g_on = std::getenv("RYGT_VR_AB") != nullptr;
alignas(64) inline std::atomic<bool> g_side{true};
alignas(64) inline std::atomic<std::uint64_t> g_pictures{0};
/// DIAG-GT7-751: RYGT_VR_AB=1 switches everything that asks, a letter only what has that letter. DIAG-GT7-844: several
/// letters take turns, four stretches each, so one race compares them all; what is not up goes the new way.
inline const std::string_view g_all = [] {
    const char* const env = std::getenv("RYGT_VR_AB");
    return std::string_view{env && *env ? env : "1"};
}();
inline std::atomic<char> g_what{g_all[0]};
inline std::atomic<bool> g_begun{false}; ///< the race's first RYGT_VR_AB_FROM seconds (0) go the new way, nothing hidden: the plain speed
/// Seconds of a stretch: RYGT_VR_AB_STRETCH, else a half. How even the pictures are shows only in long ones (DIAG-GT7-877).
inline double Stretch() noexcept {
    static const double seconds = [] {
        const char* const env = std::getenv("RYGT_VR_AB_STRETCH");
        const double value = env ? std::strtod(env, nullptr) : 0.0;
        return value >= 0.1 && value <= 120.0 ? value : 0.5;
    }();
    return seconds;
}
inline bool Side(char what = '1') noexcept {
    const char now = g_what.load(std::memory_order_relaxed);
    return (now != '1' && what != now) || g_side.load(std::memory_order_relaxed);
}
/// The capital letters A, B, .. hide the pixel programs of RYGT_VR_AB_HIDE=<hash>,<hash>.. in turn, on the new side:
/// what a program costs in truth, as the pictures it gives when it is gone.
/// DIAG-GT7-847: p<width>x<height> there leaves out the draws of all passes of that size, `sharp` those of the sharp view.
/// q9+8 the compute jobs of those two guest queues. DIAG-GT7-868: h1+2 every second one of the reflection cubes those queues make, j1+2 of
/// the relit ones alone (not the car's own, drawn anew each picture).
constexpr std::uint64_t PassBit = 1ull << 63, SharpBit = 1ull << 62, QueueBit = 1ull << 61, HalfBit = 1ull << 60, RelitBit = 1ull << 59;
inline std::uint64_t HiddenNow() noexcept {
    static const std::array<std::uint64_t, 26> programs = [] {
        std::array<std::uint64_t, 26> all{};
        const char* at = std::getenv("RYGT_VR_AB_HIDE");
        for (std::size_t i = 0; at && *at && i < all.size(); ++i) {
            char* end = nullptr;
            if (*at == 'p') {
                const std::uint64_t width = std::strtoul(at + 1, &end, 10);
                all[i] = PassBit | width << 16 | (*end == 'x' ? std::strtoul(end + 1, &end, 10) : width);
                at = *end == ',' ? end + 1 : end;
                continue;
            }
            if (*at == 'q' || *at == 'h' || *at == 'j') {
                all[i] = QueueBit | (*at != 'q' ? HalfBit : 0) | (*at == 'j' ? RelitBit : 0);
                do {
                    all[i] |= 1ull << (std::strtoul(at + 1, &end, 10) & 31), at = end;
                } while (*at == '+');
                at += *at == ',';
                continue;
            }
            if (std::strncmp(at, "sharp", 5) == 0) {
                all[i] = SharpBit, at += at[5] == ',' ? 6 : 5;
                continue;
            }
            all[i] = static_cast<std::uint32_t>(std::strtoul(at, &end, 16));
            if (end == at) break;
            at = *end == ',' ? end + 1 : end;
        }
        return all;
    }();
    const char now = g_what.load(std::memory_order_relaxed);
    return g_begun.load(std::memory_order_relaxed) && now >= 'A' && now <= 'Z' && g_side.load(std::memory_order_relaxed) ? programs[now - 'A'] : 0;
}
inline std::uint32_t Hidden() noexcept {
    const std::uint64_t what = HiddenNow();
    return what >> 61 ? 0 : static_cast<std::uint32_t>(what);
}
inline bool QueueHidden(std::uint32_t queue) noexcept {
    const std::uint64_t what = HiddenNow();
    return what >> 61 == 1 && !(what & HalfBit) && queue < 32 && (what >> queue & 1);
}
/// A cube is a run of jobs: a relit one starts with eaa446ae, the car's own with the first of six 34c21991f445e041.
inline bool CubeHidden(std::uint32_t queue, std::uint64_t program) noexcept {
    struct Run {
        std::uint64_t last{};
        std::uint32_t begun[2]{};
        bool own{}, skip{};
    };
    static thread_local std::array<Run, 32> runs;
    if (!g_on || queue >= 32) return false;
    Run& run = runs[queue];
    const bool own = program == 0x34c21991f445e041, begins = program == 0xeaa446ae || (own && run.last != program);
    run.last = program;
    const std::uint64_t what = HiddenNow();
    if (begins) {
        run.own = own;
        run.skip = (++run.begun[own] & 1) != 0;
    }
    return what >> 61 == 1 && (what & HalfBit) && (what >> queue & 1) && run.skip && !(run.own && (what & RelitBit));
}
inline bool PassHidden(std::uint32_t width, std::uint32_t height) noexcept {
    return HiddenNow() == (PassBit | std::uint64_t{width} << 16 | height);
}

/// DIAG-GT7-990 (SHADGT_VR_AB_CARD=1): the card's own time a picture for each side, for races near the headset's 90 pictures a second, where a
/// saving on the card no longer shows in them. How it is taken and what it cannot see: card_by_turns.h.
inline const bool g_card = g_on && [] {
    const char* const env = std::getenv("SHADGT_VR_AB_CARD");
    return env && env[0] == '1';
}();
/// What a submission belongs to: its picture and the stretch that picture was recorded in (0: not counted).
struct CardMark {
    std::uint64_t picture = ~0ull;
    std::uint32_t stretch = 0;
};
inline std::atomic<std::uint32_t> g_card_stretch{0}; ///< Step: the stretch that is up, 0 in its first quarter (2 s at most)
/// Whoever records a submission. A picture belongs as a whole to the stretch in which its first submission was recorded.
inline CardMark MarkForCard() noexcept {
    static std::mutex lock;
    static CardMark now;
    std::scoped_lock held{lock};
    if (const std::uint64_t picture = g_pictures.load(std::memory_order_relaxed); picture != now.picture) {
        now = {picture, g_card_stretch.load(std::memory_order_relaxed)};
    }
    return now;
}
struct CardSum {
    std::uint32_t stretch = 0, pictures = 0;
    double ms = 0;
};
struct CardBook {
    std::mutex lock;
    std::array<std::array<CardSum, 64>, 2> sums; ///< the graphics queue's, the compute queue's
    std::array<CardMark, 2> open;                ///< the picture whose submissions come in now
    std::array<double, 2> open_ms{};
};
inline CardBook g_card_book;
inline std::atomic<std::uint64_t> g_card_read{0}; ///< all pictures before this one are in
/// The threads that submit, as the card gets done with their work, in its order.
inline void AddCard(bool compute, CardMark mark, double ms) noexcept {
    CardBook& book = g_card_book;
    std::scoped_lock held{book.lock};
    CardMark& open = book.open[compute];
    if (mark.picture != open.picture) {
        // The last picture of a stretch saw the change of sides: it is left out.
        if (open.stretch != 0 && open.stretch == mark.stretch) {
            CardSum& sum = book.sums[compute][open.stretch % 64];
            if (sum.stretch != open.stretch) sum = {.stretch = open.stretch};
            sum.ms += book.open_ms[compute], ++sum.pictures;
        }
        open = mark, book.open_ms[compute] = 0;
        if (!compute) g_card_read.store(mark.picture, std::memory_order_relaxed);
    }
    book.open_ms[compute] += ms;
}
/// ms a picture in a stretch, 0 if there were not enough of them.
inline double CardOf(bool compute, std::uint32_t stretch) noexcept {
    std::scoped_lock held{g_card_book.lock};
    const CardSum& sum = g_card_book.sums[compute][stretch % 64];
    return sum.stretch == stretch && sum.pictures >= 3 ? sum.ms / sum.pictures : 0.0;
}
/// A letter's four stretches are over. Their last pictures are still with the card, so the line waits for them.
struct CardGroup {
    bool waits = false;
    char what = 0;
    std::uint64_t until = 0; ///< the picture at the group's end
    std::array<std::uint32_t, 4> stretch{};
    std::array<bool, 4> side{};
    std::string text; ///< what the recorder and the pictures gave; empty in the first two groups

    void Tell() {
        struct Sums {
            double n = 0, a = 0, b = 0, d1 = 0, d2 = 0;
        };
        static std::array<std::array<Sums, 128>, 2> all;
        if (!waits) return;
        waits = false;
        for (const bool compute : {false, true}) {
            Sums& s = all[compute][what & 127];
            double ms[2]{};
            bool whole = true;
            for (std::size_t i = 0; i < stretch.size(); ++i) {
                const double one = CardOf(compute, stretch[i]);
                whole &= one > 0, ms[side[i]] += one / 2;
            }
            if (whole) {
                const double d = ms[1] / ms[0] - 1;
                s.n += 1, s.a += ms[0], s.b += ms[1], s.d1 += d, s.d2 += d * d;
            }
            if (s.n < 3 || text.empty()) continue;
            char more[160];
            std::snprintf(more, sizeof(more), "; %s %.2f -> %.2f ms a picture, %+.2f %% (+-%.2f)", compute ? "compute queue" : "card", s.a / s.n,
                          s.b / s.n, 100 * s.d1 / s.n, 100 * std::sqrt((s.d2 / s.n - s.d1 / s.n * s.d1 / s.n) / (s.n - 1)));
            text += more;
        }
        if (!text.empty()) std::fprintf(stderr, "%s\n", text.c_str());
    }
};

/// The recorder's thread, after each batch: the jobs it ran and the time they took.
inline void Step(std::uint64_t now_ns, std::uint64_t jobs, std::uint64_t ns, bool race) {
    static std::uint64_t from = 0, all_jobs = 0, all_ns = 0, pictures = 0;
    static unsigned at = 0;
    static double cost[2], rate[2]; // this group of four's
    struct Sums {
        double n = 0, sum_a = 0, sum_b = 0, d1 = 0, d2 = 0, r1 = 0, r2 = 0, ra = 0;
    };
    static std::array<Sums, 128> all_sums;
    static std::size_t letter = 0;
    if (!g_on) {
        return;
    }
    static CardGroup card; // the group that waits for the card
    static std::array<std::uint32_t, 4> stretches{};
    static std::array<bool, 4> sides{};
    static std::uint32_t stretch = 0;
    if (card.waits && g_card_read.load(std::memory_order_relaxed) >= card.until + 3) card.Tell(); // (the compute queue's are read a little later)
    auto& [n, sum_a, sum_b, d1, d2, r1, r2, ra] = all_sums[g_all[letter] & 127];
    all_jobs += jobs, all_ns += ns;
    static std::uint64_t race_from = 0;
    if (!race) {
        card.Tell();
        g_card_stretch.store(0, std::memory_order_relaxed);
        from = race_from = 0;
        at = 0, cost[0] = cost[1] = rate[0] = rate[1] = 0;
        g_begun.store(false, std::memory_order_relaxed);
        g_side.store(true, std::memory_order_relaxed);
        return;
    }
    static const std::uint64_t wait = [] {
        const char* const env = std::getenv("RYGT_VR_AB_FROM");
        return env ? std::strtoull(env, nullptr, 10) * 1'000'000'000 : 0;
    }();
    if (race_from == 0) race_from = now_ns;
    if (now_ns - race_from < wait) return;
    g_begun.store(true, std::memory_order_relaxed);
    if (from != 0 && now_ns - from < std::uint64_t(Stretch() * 1e9)) {
        // DIAG-GT7-990: the pictures right after a change are left out of the card's time, as in SideNow
        if (g_card && now_ns - from >= std::uint64_t(std::fmin(2.0, Stretch() / 4) * 1e9)) g_card_stretch.store(stretch, std::memory_order_relaxed);
        return;
    }
    const std::uint64_t made = g_pictures.load(std::memory_order_relaxed);
    if (from != 0 && all_jobs != 0) {
        const bool side = g_side.load(std::memory_order_relaxed);
        cost[side] += double(all_ns) / double(all_jobs);
        rate[side] += double(made - pictures) * 1e9 / double(now_ns - from);
        stretches[at] = stretch, sides[at] = side;
        if (++at == 4) {
            const double a = cost[0] / 2, b = cost[1] / 2, d = b / a - 1, r = rate[1] / rate[0] - 1;
            if (rate[0] > 0) {
                n += 1, sum_a += a, sum_b += b, d1 += d, d2 += d * d, r1 += r, r2 += r * r, ra += rate[0] / 2;
            }
            const char what = g_all[letter];
            letter = (letter + 1) % g_all.size();
            g_what.store(g_all[letter], std::memory_order_relaxed);
            at = 0, cost[0] = cost[1] = rate[0] = rate[1] = 0;
            if (g_card) {
                card.Tell(); // (one still waiting: the card is three pictures behind at most, so never)
                card = {.waits = true, .what = what, .until = made, .stretch = stretches, .side = sides, .text = {}};
            }
            if (n >= 3) {
                const auto err = [&](double s, double q) { return 100 * std::sqrt((q / n - s / n * s / n) / (n - 1)); };
                char text[256];
                std::snprintf(text, sizeof(text),
                              "[ab] %c %d groups: a job %.0f -> %.0f ns, %+.2f %% (+-%.2f); pictures from %.1f/s, %+.2f %% (+-%.2f)",
                              what, int(n), sum_a / n, sum_b / n, 100 * d1 / n, err(d1, d2), ra / n, 100 * r1 / n, err(r1, r2));
                if (g_card) {
                    card.text = text;
                } else {
                    std::fprintf(stderr, "%s\n", text);
                }
            }
        }
    }
    // DIAG-GT7-968: with long stretches the turns fall on the same places of the track in every race, and a letter that switches nothing came out
    // 1.7 to 3.3 % slower (rainy Suzuka, stretches of 5 s). RYGT_VR_AB_FLIP=1 swaps the sides: the mean of a race with it and one without is right.
    static const bool flip = std::getenv("RYGT_VR_AB_FLIP") != nullptr;
    g_card_stretch.store(0, std::memory_order_relaxed);
    ++stretch;
    g_side.store((at == 1 || at == 2) != flip, std::memory_order_relaxed);
    from = now_ns, all_jobs = all_ns = 0, pictures = made;
}
#else
constexpr bool Side(char = '1') noexcept {
    return true;
}
#endif
} // namespace Vulkan::RytyVr::Ab
