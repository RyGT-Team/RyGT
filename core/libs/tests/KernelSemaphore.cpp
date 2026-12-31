// PERF-RT-186: the game's semaphores. No token is lost and nobody sleeps beside one, whoever is woken: with waiters that need one or
// several, with time limits, cancelled and deleted. And a signal wakes only as many as it has tokens for.
#include "prx/libkernel/Semaphore/include/Semaphore.hpp"
#include <windows.h>
#include <pthread.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <random>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
static int failures = 0;
#define CHECK(c, msg) do { if (!(c)) { std::printf("FAIL: %s\n", msg); ++failures; } else std::printf("ok: %s\n", msg); } while (0)

// Of libkernel's Time.cpp, which would bring half of the library along.
extern "C" void KernelTraceWait_nid_postfix(const char*, const void*, std::uint64_t, bool) {}
extern "C" int APS5_VABI sceKernelCancelSema(KernelSema sem, int count, int* threads);

static KernelSema Make(int init = 0, int max = 1 << 30) {
    KernelSema sem = nullptr;
    sceKernelCreateSema(&sem, "test", 1, init, max, nullptr);
    return sem;
}
static int Left(KernelSema sem) {
    int left = 0;
    while (sceKernelPollSema(sem, 1) == KERNEL_SEMA_OK) ++left;
    return left;
}
template <typename Ready>
static bool Within(std::chrono::milliseconds limit, Ready&& ready) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!ready()) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}
/// Threads that sleep on `sem`, and how many of them have run since they were counted last.
struct Sleepers {
    std::vector<std::thread> threads;
    std::vector<ULONG64> cycles;
    std::atomic<int> took{0};
    Sleepers(KernelSema sem, int count) : cycles(count) {
        for (int i = 0; i < count; ++i) threads.emplace_back([this, sem] { if (sceKernelWaitSema(sem, 1, nullptr) == KERNEL_SEMA_OK) ++took; });
        std::this_thread::sleep_for(50ms);
        Ran();
    }
    int Ran() {
        int ran = 0;
        for (size_t i = 0; i < threads.size(); ++i) {
            ULONG64 now = 0;
            QueryThreadCycleTime(reinterpret_cast<HANDLE>(pthread_gethandle(threads[i].native_handle())), &now);
            ran += now != cycles[i];
            cycles[i] = now;
        }
        return ran;
    }
    void Join() { for (auto& thread : threads) thread.join(); }
};

int main() {
    { // the tick, as the runtime raises it (Time.cpp)
        using SetResolution = LONG(WINAPI*)(ULONG, BOOLEAN, PULONG); ULONG before = 0;
        if (const auto set = reinterpret_cast<SetResolution>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetTimerResolution")))) set(5000, TRUE, &before);
    }
    { // one signal, one thread
        const KernelSema sem = Make();
        Sleepers sleepers(sem, 10);
        sceKernelSignalSema(sem, 1); std::this_thread::sleep_for(50ms);
        CHECK(sleepers.took == 1 && sleepers.Ran() == 1, "a signal of 1 wakes 1 of 10 sleepers and nobody else runs");
        sceKernelSignalSema(sem, 3); std::this_thread::sleep_for(50ms);
        CHECK(sleepers.took == 4 && sleepers.Ran() == 3, "a signal of 3 wakes 3 of the 9 left");
        sceKernelSignalSema(sem, 1); const int mine = sceKernelPollSema(sem, 1) == KERNEL_SEMA_OK; // (one may be woken in vain)
        sceKernelSignalSema(sem, 6); std::this_thread::sleep_for(50ms);
        CHECK(Within(5s, [&] { return sleepers.took >= 10; }) || Left(sem) == 0, "nobody sleeps beside a token");
        sceKernelSignalSema(sem, 10); sleepers.Join();
        CHECK(sleepers.took == 10 && Left(sem) == 1 + 3 + 1 + 6 + 10 - 10 - mine, "all tokens accounted for");
        sceKernelDeleteSema(sem);
    }
    for (const int largest : {1, 3}) { // tokens add up, with waiters that need one, or one to three
        const KernelSema sem = Make();
        constexpr int All = 300000;
        std::atomic<int> taken{0}; std::atomic<bool> done{false}; std::vector<std::thread> takers, givers;
        for (int i = 0; i < 10; ++i) takers.emplace_back([&, i] {
            std::minstd_rand random(i + 1);
            while (!done) {
                const int need = 1 + int(random() % largest);
                if (sceKernelWaitSema(sem, need, nullptr) != KERNEL_SEMA_OK) return;
                taken += need;
            }
        });
        for (int i = 0; i < 3; ++i) givers.emplace_back([&, i] {
            std::minstd_rand random(i + 77);
            for (int left = All / 3; left > 0;) { const int count = std::min(left, 1 + int(random() % 4)); sceKernelSignalSema(sem, count); left -= count; if (random() % 64 == 0) std::this_thread::yield(); }
        });
        for (auto& giver : givers) giver.join();
        // Those who need three may be left with two of them in the end.
        CHECK(Within(20s, [&] { return taken >= All - (largest - 1); }), largest == 1 ? "3 givers, 10 takers: 300,000 tokens taken" : "the same with takers of 1 to 3");
        done = true; sceKernelCancelSema(sem, 0, nullptr);
        std::this_thread::sleep_for(20ms); sceKernelCancelSema(sem, 0, nullptr);
        for (auto& taker : takers) taker.join();
        sceKernelDeleteSema(sem);
    }
    { // time limits beside signals: whoever gives up takes no token along
        const KernelSema sem = Make();
        std::atomic<int> taken{0}, late{0}; std::atomic<bool> done{false}; std::vector<std::thread> takers;
        for (int i = 0; i < 8; ++i) takers.emplace_back([&, i] {
            std::minstd_rand random(i + 5);
            while (!done) { KernelUseconds limit = 50 + random() % 1500; if (sceKernelWaitSema(sem, 1, &limit) == KERNEL_SEMA_OK) ++taken; else ++late; }
        });
        int given = 0; const auto until = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < until) { sceKernelSignalSema(sem, 1); ++given; if (given % 8 == 0) std::this_thread::sleep_for(1ms); }
        Within(5s, [&] { return taken >= given; });
        done = true; for (auto& taker : takers) taker.join();
        CHECK(taken + Left(sem) == given && late > 0, "3 s of waits with time limits: every token taken once or still there");
        sceKernelDeleteSema(sem);
    }
    { // cancel and delete reach everybody
        const KernelSema sem = Make();
        std::atomic<int> cancelled{0}, deleted{0}; std::vector<std::thread> threads;
        for (int i = 0; i < 6; ++i) threads.emplace_back([&, i] {
            if (sceKernelWaitSema(sem, 1 + i % 2, nullptr) == SCE_KERNEL_ERROR_ECANCELED) ++cancelled;
            if (sceKernelWaitSema(sem, 1 + i % 2, nullptr) == SCE_KERNEL_ERROR_EACCES) ++deleted;
        });
        std::this_thread::sleep_for(50ms);
        int waiting = 0; sceKernelCancelSema(sem, 0, &waiting); std::this_thread::sleep_for(50ms);
        CHECK(waiting == 6 && cancelled == 6, "a cancel ends all 6 waits and tells their number");
        sceKernelDeleteSema(sem); for (auto& thread : threads) thread.join();
        CHECK(deleted == 6, "a delete ends all 6 waits, and returns after the last");
    }
    { // what it is for (told, not checked): short jobs handed to 11 threads
        const KernelSema sem = Make(); std::atomic<int> jobs{0}; std::atomic<bool> done{false}; std::vector<std::thread> workers;
        for (int i = 0; i < 11; ++i) workers.emplace_back([&] {
            while (sceKernelWaitSema(sem, 1, nullptr) == KERNEL_SEMA_OK && !done) { for (int k = 0; k < 200; ++k) YieldProcessor(); ++jobs; }
        });
        std::this_thread::sleep_for(20ms);
        FILETIME made, ended, kernel0, user0, kernel1, user1; GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel0, &user0);
        const auto from = std::chrono::steady_clock::now(); constexpr int Jobs = 60000;
        for (int i = 0; i < Jobs; i += 3) { sceKernelSignalSema(sem, 3); while (jobs < i - 6) YieldProcessor(); }
        Within(20s, [&] { return jobs >= Jobs; });
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel1, &user1);
        const auto spent = [](FILETIME a, FILETIME b) { return double((ULONGLONG(b.dwHighDateTime) << 32 | b.dwLowDateTime) - (ULONGLONG(a.dwHighDateTime) << 32 | a.dwLowDateTime)) / 1e4; };
        std::printf("%d jobs in %.0f ms, %.0f ms of processor time in the kernel, %.0f outside\n", int(jobs), ms, spent(kernel0, kernel1), spent(user0, user1));
        CHECK(jobs == Jobs, "every job done once");
        done = true; sceKernelDeleteSema(sem); for (auto& worker : workers) worker.join();
    }
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures != 0;
}
