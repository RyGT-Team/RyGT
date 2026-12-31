#include "video_core/renderer_vulkan/pipeline_retention_budget.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
int main() {
    using Vulkan::PipelineRetentionUnderPressure;
    constexpr std::uint64_t GiB = 1ull << 30;
    std::uint64_t cases = 0;
    for (std::uint64_t mib = 0; mib <= 32768; ++mib) {
        const auto budget = mib << 20;
        // FIX-GTS-521: the reserve is an eighth of the budget, between 512 MiB and 2 GiB.
        const auto reserve = std::clamp<std::uint64_t>(budget / 8, GiB / 2, 2 * GiB);
        const auto threshold = budget > reserve ? budget - reserve : 0;
        assert(!PipelineRetentionUnderPressure(0, budget));
        assert(!PipelineRetentionUnderPressure(threshold, budget));
        assert(PipelineRetentionUnderPressure(threshold + 1, budget) == (budget != 0));
        if (threshold) assert(!PipelineRetentionUnderPressure(threshold - 1, budget));
        cases += 4;
    }
    assert(!PipelineRetentionUnderPressure(UINT64_MAX, 0));
    assert(PipelineRetentionUnderPressure(UINT64_MAX, UINT64_MAX));
    assert(!PipelineRetentionUnderPressure(UINT64_MAX - 2 * GiB, UINT64_MAX));
    // FIX-GTS-468: the system RAM reserve is total/8, clamped to 1..2 GiB.
    using Vulkan::SystemRamUnderPressure;
    assert(!SystemRamUnderPressure(0, 0));
    assert(SystemRamUnderPressure(2 * GiB - 1, 16 * GiB));
    assert(!SystemRamUnderPressure(2 * GiB, 16 * GiB));
    assert(SystemRamUnderPressure(2 * GiB - 1, 64 * GiB));
    assert(!SystemRamUnderPressure(2 * GiB, 64 * GiB));
    assert(SystemRamUnderPressure(GiB - 1, 4 * GiB));
    assert(!SystemRamUnderPressure(GiB, 4 * GiB));
    assert(SystemRamUnderPressure(GiB + GiB / 2 - 1, 12 * GiB));
    assert(!SystemRamUnderPressure(GiB + GiB / 2, 12 * GiB));
    // FIX-SGT-524: half of the commit reserve left (4 GiB of a 45 GiB limit): nothing is spared.
    using Vulkan::SystemCommitNearlyGone;
    assert(!SystemCommitNearlyGone(2 * GiB, 45 * GiB));
    assert(SystemCommitNearlyGone(2 * GiB - 1, 45 * GiB));
    assert(!SystemCommitNearlyGone(0, 0));
    // FIX-SGT-572: the player's setting decides; without one, only while memory is short outside a spared race.
    using Vulkan::ReleasesIdleModules;
    assert(ReleasesIdleModules(true, false, true));
    assert(!ReleasesIdleModules(false, true, false));
    assert(ReleasesIdleModules(std::nullopt, true, false));
    assert(!ReleasesIdleModules(std::nullopt, true, true));
    assert(!ReleasesIdleModules(std::nullopt, false, false));
    // FIX-SGT-524: a race's pause is not time unused.
    {
        using namespace std::chrono;
        const auto at = [](int s) { return steady_clock::time_point{seconds{s}}; };
        constexpr auto idle = seconds{10};
        Vulkan::PausedRace race;
        assert(race.SinceRace(at(5)) == at(5)); // no race
        assert(race.Cutoff(at(50), idle, true, false) == at(40)); // loading: no race has run yet
        assert(race.SinceRace(at(40)) == at(40));
        assert(race.Cutoff(at(100), idle, true, true) == at(90));
        assert(race.Cutoff(at(110), idle, true, false) == at(100)); // paused
        assert(race.Cutoff(at(500), idle, true, false) == at(100));
        assert(race.Cutoff(at(501), idle, true, true) == at(100)); // goes on
        assert(race.Cutoff(at(504), idle, true, true) == at(103));
        assert(race.Cutoff(at(505), idle, true, false) == at(104)); // paused again at once
        assert(race.Cutoff(at(600), idle, true, false) == at(104));
        assert(race.Cutoff(at(601), idle, true, true) == at(104));
        assert(race.Cutoff(at(611), idle, true, true) == at(114));
        assert(race.Cutoff(at(612), idle, true, true) == at(602)); // as without a pause
        assert(race.Cutoff(at(620), idle, true, false) == at(610));
        assert(race.SinceRace(at(610)) == at(50)); // used since its loading began
        assert(race.Cutoff(at(700), idle, false, false) == at(690)); // the session is over
        assert(race.SinceRace(at(690)) == at(690));
        assert(race.Cutoff(at(710), idle, true, false) == at(700));
    }
    printf("PASS %llu pipeline budget boundary cases\n", (unsigned long long)(cases + 12));
}
