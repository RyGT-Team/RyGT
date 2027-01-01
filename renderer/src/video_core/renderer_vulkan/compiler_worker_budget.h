// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <cstdlib>
#include <semaphore>
#include <new>
#include <system_error>
namespace Vulkan {
std::counting_semaphore<64>& HeavyPipelineGate();
// PERF-419-GTS (follows shadgt7 PERF-171/PERF-172): SHADGT_TESS_BUILDS tessellated pipelines
// (1..64; unset: 64, more than there are workers, so no limit of their own, PERF-SGT-605) build at once, under HeavyBuildGate's memory check. 1 keeps the shared
// one-at-a-time limit (HeavyPipelineGate and the build queue's heavy slot).
inline unsigned TessBuildsAsked() {
    static const unsigned asked = [] {
        if (const char* env = std::getenv("SHADGT_TESS_BUILDS"); env && *env) {
            return std::clamp(static_cast<unsigned>(std::strtoul(env, nullptr, 10)), 1u, 64u);
        }
        return 64u; // PERF-SGT-605 (16 since PERF-SGT-272)
    }();
    return asked;
}
// Extra catch-up workers are optional. Existing workers remain owned if a later creation fails.
template <typename Workers, typename Factory>
bool TryGrowCompileWorkers(Workers& workers, unsigned width, Factory&& factory) {
    try {
        while (workers.size() < width) factory();
        return true;
    } catch (const std::system_error&) {
        return false;
    } catch (const std::bad_alloc&) {
        return false;
    }
}
// FIX-SGT-585: whether one more build may run beside `running`. A catch-up, a backlog and the start screen's boost run more
// builds at once than usual, and each takes memory in the driver: every one above `usual` asks for `each_mb` of free RAM on
// top of `keep_mb`. The usual ones always run. keep_mb 0: no check.
constexpr bool ExtraBuildFits(unsigned running, unsigned usual, unsigned long long free_ram_mb, unsigned long long keep_mb,
                              unsigned long long each_mb = 256) {
    return keep_mb == 0 || running < usual || free_ram_mb >= keep_mb + (running + 1 - usual) * each_mb;
}
// PERF-SGT-605: whether one more build may run beside `running` with so much commit really free, whatever the page files can
// grow by: Windows grows them late, and a game that took all it gave lost the GPU (RTX 4070, 32 GB: 0.3 to 2 GB left for
// half an hour, all builds stuck in the driver). Below 4 GB only the `usual` ones run, below 2 GB one.
constexpr bool CommitLeavesRoom(unsigned running, unsigned usual, unsigned long long free_commit_mb) {
    return running == 0 || free_commit_mb >= 4096 || (free_commit_mb >= 2048 && running < usual);
}
// PERF-SGT-605: how many builds may wait with this much free commit (MB); more are not queued, and none is dropped. Each
// one waiting keeps its shaders, and its pipeline stays until a draw takes it or it goes (FIX-SGT-395): 2 MB are counted for
// both, not yet measured apart. 4 GB are kept: below that fewer build at once, below 2 GB one does, and
// then a race's own pipelines take minutes. 512 may always wait (FIX-SGT-585), so what is on screen gets its pipelines.
constexpr unsigned BuildsMayWait(unsigned long long free_commit_mb) {
    constexpr unsigned long long KeepMb = 4096, MbEach = 2, Least = 512, Most = 1u << 20;
    return static_cast<unsigned>(std::clamp(free_commit_mb > KeepMb ? (free_commit_mb - KeepMb) / MbEach : 0, Least, Most));
}
// PERF-SGT-605: below this much free commit (MB), finished builds no draw took go after 10 s (FIX-SGT-395).
constexpr unsigned DropUnclaimedBelowMb = 8192;
// PERF-SGT-605: how many tessellated pipelines build at once: `asked`, or two below 4 GB of free commit (PERF-172 went by RAM).
constexpr unsigned TessBuildsAtOnce(unsigned asked, unsigned long long free_commit_mb) {
    return asked <= 2 || free_commit_mb >= 4096 ? asked : 2;
}
struct CompilerWorkerBudget {
    // Concurrent tessellation compiles exhausted system commit in NVIDIA LLVM.
    // Share one admission limit between dispatch and direct driver calls.
    static constexpr unsigned HeavyPipelineLimit = 1;
    // PERF-SGT-271: how many queued heavy (tessellated) jobs a worker may hold at once: the
    // driver-call gate's own limit (SHADGT_TESS_BUILDS, default 16), so a worker never takes a
    // tessellated job only to wait at that gate while other jobs are queued.
    static unsigned HeavyQueueLimit() {
        return std::max(HeavyPipelineLimit, TessBuildsAsked());
    }
    // Splash-screen work may use every logical processor; gameplay stays bounded.
    static constexpr unsigned StartupPipelineWorkers(unsigned logical) {
        return std::max(1u, logical);
    }
    unsigned translation;
    unsigned pipeline;
    static constexpr CompilerWorkerBudget ForLogicalThreads(unsigned logical) {
        // Logical CPUs share execution and cache resources. Reserve half for game,
        // recording and the driver; do not start an almost machine-wide compile storm.
        // Bound large machines too: each driver compile can hold substantial memory.
        const unsigned total = logical > 2 ? std::min(8u, logical / 2) : 1;
        const unsigned translation = total > 1 ? std::max(1u, total / 4) : 0;
        return {translation, total - translation};
    }
};
} // namespace Vulkan
