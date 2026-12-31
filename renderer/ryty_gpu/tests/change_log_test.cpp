// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>
#include "video_core/renderer_vulkan/freshness_range_search.h"

using u64 = std::uint64_t;
using VAddr = u64;
using Vulkan::FreshnessRangeSearch;
#include "change-log-under-test.inc"

int main() {
    using Ranges = std::vector<std::pair<VAddr, VAddr>>;
    ChangeLog log;
    const Ranges ranges{{100, 200}, {400, 500}};
    u64 since = log.Seq();
    assert(log.Untouched(since, ranges));
    log.Note(200, 400); // between them: the ends are not part of a range
    assert(log.Untouched(since, ranges));
    log.Note(499, 600);
    assert(!log.Untouched(since, ranges));
    assert(log.Untouched(log.Seq(), ranges)); // what changed before the check does not count
    since = log.Seq();
    log.Note(0, 1000); // around both
    assert(!log.Untouched(since, ranges));
    assert(log.Untouched(since, Ranges{}));
    // As many changes as the log holds are looked through; one more, and it says no.
    since = log.Seq();
    for (int i = 0; i < 1024; ++i) log.Note(10000 + i, 10001 + i);
    assert(log.Untouched(since, ranges));
    log.Note(20000, 20001);
    assert(!log.Untouched(since, ranges));
}
