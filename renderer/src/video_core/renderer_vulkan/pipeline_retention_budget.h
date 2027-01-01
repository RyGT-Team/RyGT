#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace Vulkan {
// Saturating subtraction also handles devices with a budget below the reserve.
// FIX-GTS-521: the reserve is an eighth of the budget, between 512 MB and 2 GB (2 GB flat before).
// On an 8 GB GPU (7.2 GB budget) GT7 passes budget - 2 GB with its textures alone after a few
// minutes, so the trim retired pipelines all session for little VRAM (pipelines are mostly in
// system RAM): the scenery of each lap lost its pipelines and popped back in.
constexpr std::uint64_t PipelineRetentionReserve(std::uint64_t budget) {
    constexpr std::uint64_t MiB = 1ull << 20;
    return budget / 8 < 512 * MiB ? 512 * MiB : budget / 8 > 2048 * MiB ? 2048 * MiB : budget / 8;
}

constexpr bool PipelineRetentionUnderPressure(std::uint64_t usage, std::uint64_t budget) {
    const std::uint64_t reserve = PipelineRetentionReserve(budget);
    return budget != 0 && usage > (budget > reserve ? budget - reserve : 0);
}

// FIX-GTS-468: driver pipeline memory is mostly system RAM. Retire unused pipelines too when
// free physical memory falls below an eighth of it, between 1 and 2 GB (2 GB at 16 GB).
// Unknown totals (0) never count as pressure.
constexpr bool SystemRamUnderPressure(std::uint64_t available, std::uint64_t total) {
    constexpr std::uint64_t GiB = 1ull << 30;
    if (total == 0) return false;
    const std::uint64_t reserve = std::clamp<std::uint64_t>(total / 8, GiB, 2 * GiB);
    return available < reserve;
}

// FIX-SGT-275: commit (RAM plus page file) counts too. Windows pages a big working set out, so
// free physical memory comes back while commit keeps growing, and with a small page file the
// commit limit is what ends the game. Pressure when the commit left falls below an eighth of the
// limit, between 2 and 4 GB. Unknown limits (0) never count as pressure.
constexpr std::uint64_t SystemCommitReserve(std::uint64_t limit) {
    constexpr std::uint64_t GiB = 1ull << 30;
    return std::clamp<std::uint64_t>(limit / 8, 2 * GiB, 4 * GiB);
}
constexpr bool SystemCommitUnderPressure(std::uint64_t available, std::uint64_t limit) {
    return limit != 0 && available < SystemCommitReserve(limit);
}
// FIX-SGT-524: half of that is left: nothing is spared any more.
constexpr bool SystemCommitNearlyGone(std::uint64_t available, std::uint64_t limit) {
    return limit != 0 && available < SystemCommitReserve(limit) / 2;
}

// FIX-SGT-572: whether shader modules nothing uses go back to the store (FIX-SGT-396). `setting` is
// the player's choice; without one they go only while RAM or commit runs low, and not in a race that
// still spares its pipelines (FIX-SGT-524).
constexpr bool ReleasesIdleModules(std::optional<bool> setting, bool system_pressure, bool race_spared) {
    return setting ? *setting : system_pressure && !race_spared;
}

// PERF-SGT-607: whether a shader module may go although pipelines made of it stay: they don't need it any more, only a build does.
// `building`: one of its builds isn't done. `asked`: when a draw last asked for the shader, or a pipeline of it was last drawn
// (nothing: never). What is on screen asks every frame, also while its build waits, so it stays.
template <typename Time>
constexpr bool ModuleMayGo(bool building, const std::optional<Time>& asked, Time now, typename Time::duration keep) {
    return !building && (!asked || now - *asked >= keep);
}

// FIX-SGT-524: the time a race is paused does not count as time a pipeline went unused. What was drawn when the pause began is
// drawn again when it ends; retired meanwhile, it was built anew while its draws were skipped.
class PausedRace {
public:
    using Time = std::chrono::steady_clock::time_point;
    /// The last use before which a pipeline is idle. A pause only counts once the session's race has run.
    constexpr Time Cutoff(Time now, std::chrono::steady_clock::duration idle, bool in_race, bool running) {
        if (!in_race) {
            *this = {};
            return now - idle;
        }
        if (!began) began = now;
        if (running) {
            if (paused) end = now;
            paused = false;
            ran = true;
        } else if (ran && !paused) {
            // A pause soon after the last one: what was spared then has not all been drawn again.
            begin = held && now - end < idle ? begin + (now - end) : now;
            paused = held = true;
        }
        if (!held) return now - idle;
        const Time spared = paused ? begin - idle : begin - idle + (now - end);
        if (!paused && now - end >= idle) held = false;
        return std::min(spared, now - idle);
    }

    /// What was used since the race's session began stays: a lap needs it again, later than any idle time.
    constexpr Time SinceRace(Time cutoff) const {
        return began ? std::min(cutoff, *began) : cutoff;
    }

private:
    std::optional<Time> began;
    Time begin{}, end{};
    bool ran{}, paused{}, held{};
};
// 16 GB with a 4 GB page file (20 GB limit): 2.5 GB reserve. 32 GB with 27 GB (62.5 GB): 4 GB.
static_assert(SystemCommitUnderPressure(2ull << 30, 20ull << 30));
static_assert(!SystemCommitUnderPressure(3ull << 30, 20ull << 30));
static_assert(SystemCommitUnderPressure(3ull << 30, 62ull << 30));
static_assert(!SystemCommitUnderPressure(5ull << 30, 62ull << 30));
static_assert(!SystemCommitUnderPressure(0, 0));
} // namespace Vulkan
