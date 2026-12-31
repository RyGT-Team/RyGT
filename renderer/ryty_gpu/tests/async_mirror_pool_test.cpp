// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-GT7-917: several copies prepared at once, one after the other as before, and orders nobody comes for.
#undef NDEBUG
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <thread>
#include <vector>
#include "video_core/renderer_vulkan/async_mirror_pool.h"
#include "video_core/renderer_vulkan/optional_mirror_budget.h"
struct Bytes { std::uint64_t size; };
using Pool = Vulkan::AsyncMirrorPool<Bytes, 4>;
using Obs = Pool::Observation;
template <class F> void Until(F fn, int line = __builtin_LINE()) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!fn()) {
        if (std::chrono::steady_clock::now() > end) { std::fprintf(stderr, "waited in vain, line %d\n", line); std::abort(); }
        std::this_thread::yield();
    }
}
int main() {
    std::atomic<unsigned> made{};
    const auto prepare = [&](Pool::Request r) { ++made; return std::make_unique<Bytes>(r.end - r.begin); };
    const auto range = [](std::uint64_t i, std::uint64_t size = 8) { return Pool::Request{i * 1000, i * 1000 + size, 1}; };
    Obs obs{};
    const auto fetch = [&](Pool& pool, Pool::Request r, bool wide = true) {
        std::unique_ptr<Bytes> b;
        Until([&] { return pool.Bring(r); });
        Until([&] { b = pool.TryAcquire(r, &obs, wide); return bool(b); });
        assert(obs == Obs::Ready && b->size == r.end - r.begin);
    };
    { // wide: four at once, a fifth finds no room, each comes back for the one who asked
        Pool pool{prepare, [] {}};
        pool.BeginFrame(1, 1);
        for (std::uint64_t i = 1; i <= 4; ++i) Until([&] { pool.Bring(range(i, i)); return pool.Ordered(i * 1000, i * 1000 + i); });
        assert(!pool.Room() && !pool.Ordered(5000, 5001));
        assert(!pool.Bring(range(5)) && !pool.Ordered(5000, 5001));
        Until([&] { return made == 4; });
        for (std::uint64_t i = 4; i >= 1; --i) fetch(pool, range(i, i), false); // found by its order, narrow too
        assert(pool.Room() && made == 4);
        const auto large = Pool::MostBeside + 1; // through the first slot only
        Until([&] { pool.Bring(range(1000000, large)); return pool.Ordered(1000000000, 1000000001); });
        assert(!pool.Bring(range(2000000, large)) && !pool.Ordered(2000000000, 2000000001));
        const auto none = [&](std::uint64_t from, std::uint64_t to) {
            for (; from <= to; ++from) if (pool.Ordered(from * 1000, from * 1000 + 1)) return false;
            return true;
        };
        // orders nobody comes for are freed, by time and by a new mapping
        for (std::uint64_t i = 11; i <= 13; ++i) Until([&] { pool.Bring(range(i)); return pool.Ordered(i * 1000, i * 1000 + 8); });
        assert(!pool.Room());
        Until([&] { pool.BeginFrame(1 + Pool::StaleAfter + 1, 1); return !pool.Ordered(1000000000, 1000000001) && none(11, 13); });
        for (std::uint64_t i = 21; i <= 24; ++i) Until([&] { pool.Bring(range(i)); return pool.Ordered(i * 1000, i * 1000 + 8); });
        Until([&] { pool.BeginFrame(33, 2); return none(21, 24); });
        fetch(pool, {21000, 21008, 2});
        // a range that grew takes the place of what it was
        Until([&] { pool.Bring({30000, 30004, 2}); return pool.Ordered(30000, 30004); });
        fetch(pool, {30000, 30016, 2});
        assert(!pool.Ordered(30000, 30001) && pool.Room());
    }
    { // memory that can't be prepared gives its place away after some tries, and comes again later
        std::atomic<unsigned> tries{};
        Pool pool{[&](Pool::Request) { ++tries; return std::unique_ptr<Bytes>{}; }, [] {}};
        pool.BeginFrame(1, 1);
        const auto start = [] { return true; };
        Until([&] { pool.TryPrepare(range(1), start, true); return tries == 4 && !pool.Ordered(1000, 1001); });
        for (int i = 0; i < 100; ++i) assert(!pool.TryPrepare(range(1), start, true));
        assert(tries == 4);
        pool.BeginFrame(1 + 4 * Pool::StaleAfter, 1);
        Until([&] { pool.TryPrepare(range(1), start, true); return tries >= 5; });
    }
    { // narrow: one at a time
        Pool pool{prepare, [] {}};
        Until([&] { pool.TryAcquire(range(1), &obs, false); return obs == Obs::Queued; });
        assert(!pool.TryPrepare(range(2), [] { return true; }, false));
        assert(!pool.TryAcquire(range(2, 9), &obs, false) && obs != Obs::Queued);
    }
    { // a preparation that failed is asked again
        std::atomic<unsigned> tries{};
        Pool pool{[&](Pool::Request r) { return ++tries == 1 ? std::unique_ptr<Bytes>{} : std::make_unique<Bytes>(r.end - r.begin); }, [] {}};
        assert(pool.TryPrepare(range(1), [] { return true; }, true) || true);
        std::unique_ptr<Bytes> b;
        Until([&] { b = pool.TryAcquire(range(1), &obs, true); return bool(b); });
        assert(tries >= 2);
    }
    { // a slow picture has the share of several
        Vulkan::OptionalMirrorBudget budget{2, 100, std::chrono::seconds{1}};
        budget.BeginFrame(1);
        assert(budget.TryStart(60) && !budget.TryStart(60) && budget.TryStart(40) && !budget.Available());
        budget.BeginFrame(2, 3);
        assert(budget.TryStart(60) && budget.TryStart(60) && budget.TryStart(60) && !budget.TryStart(130) && budget.TryStart(60));
        budget.BeginFrame(3);
        assert(budget.TryStart(100) && !budget.Available());
    }
}
