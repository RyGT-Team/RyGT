// FIX-RT-081: the handle-free mutexes behind the game's pthread mutexes and condition variables.
#include "prx/libkernel/Pthread/include/AddressMutex.hpp"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
static int failures = 0;
#define CHECK(c, msg) do { if (!(c)) { std::printf("FAIL: %s\n", msg); ++failures; } else std::printf("ok: %s\n", msg); } while (0)

static DWORD Handles() { DWORD n = 0; GetProcessHandleCount(GetCurrentProcess(), &n); return n; }

int main() {
    using RytyThreads::AddressMutex; using RytyThreads::AddressRecursiveMutex;
    { // mutual exclusion: 8 threads x 200,000 increments of a plain int
        AddressMutex m; long long counter = 0;
        std::vector<std::thread> t;
        for (int i = 0; i < 8; ++i) t.emplace_back([&] { for (int k = 0; k < 200000; ++k) { m.lock(); ++counter; m.unlock(); } });
        for (auto& x : t) x.join();
        CHECK(counter == 1600000, "8 threads x 200k locked increments add up");
    }
    { // recursive: depth, and another thread can't take it until fully released
        AddressRecursiveMutex r; r.lock(); r.lock(); CHECK(r.try_lock(), "owner locks again");
        std::atomic<bool> got{false};
        std::thread other([&] { got = r.try_lock(); if (got) r.unlock(); });
        other.join(); CHECK(!got, "another thread can't take a held recursive mutex");
        r.unlock(); r.unlock();
        std::thread other2([&] { got = r.try_lock(); if (got) r.unlock(); });
        other2.join(); CHECK(!got, "still held after 2 of 3 unlocks");
        r.unlock();
        std::thread other3([&] { got = r.try_lock(); if (got) r.unlock(); });
        other3.join(); CHECK(got, "free after the 3rd unlock");
    }
    { // recursive under contention: 6 threads, nested locks
        AddressRecursiveMutex r; long long counter = 0; std::vector<std::thread> t;
        for (int i = 0; i < 6; ++i) t.emplace_back([&] { for (int k = 0; k < 100000; ++k) { r.lock(); r.lock(); ++counter; r.unlock(); r.unlock(); } });
        for (auto& x : t) x.join();
        CHECK(counter == 600000, "6 threads x 100k nested recursive increments add up");
    }
    { // timeouts
        AddressMutex m; m.lock();
        bool got = true; auto start = std::chrono::steady_clock::now();
        std::thread other([&] { got = m.try_lock_for(50ms); });
        other.join();
        const auto took = std::chrono::steady_clock::now() - start;
        CHECK(!got && took >= 45ms && took < 1000ms, "try_lock_for times out after about 50 ms");
        std::thread waiter([&] { got = m.try_lock_until(std::chrono::system_clock::now() + 2s); if (got) m.unlock(); });
        std::this_thread::sleep_for(30ms); m.unlock(); waiter.join();
        CHECK(got, "try_lock_until (system clock) gets it once released");
        CHECK(m.try_lock(), "free again"); m.unlock();
    }
    { // the leak: 20,000 mutexes, each contended once, then dropped without anything else
        const DWORD before = Handles();
        for (int i = 0; i < 20000; ++i) {
            auto* m = new AddressMutex(); m->lock();
            std::thread t([m] { m->lock(); m->unlock(); });
            std::this_thread::sleep_for(std::chrono::microseconds(50)); // let it wait
            m->unlock(); t.join();
            if (i % 2 == 0) delete m; // half "destroyed", half dropped like the game's
        }
        const DWORD after = Handles();
        std::printf("handles %lu -> %lu\n", before, after);
        CHECK(after <= before + 16, "20,000 contended mutexes leave no handles behind");
    }
    std::printf(failures ? "FAILED: %d\n" : "ALL PASSED\n", failures);
    return failures ? 1 : 0;
}
