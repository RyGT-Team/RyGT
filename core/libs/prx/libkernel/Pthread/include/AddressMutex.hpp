#ifndef CORE_LIBS_PRX_LIBKERNEL_PTHREAD_ADDRESSMUTEX_HPP
#define CORE_LIBS_PRX_LIBKERNEL_PTHREAD_ADDRESSMUTEX_HPP

// FIX-RT-081: mutexes for the game's pthread objects that own no Windows handle.
//
// The runtime is built with MinGW, so std::timed_mutex, std::recursive_timed_mutex, std::mutex and
// std::condition_variable_any are winpthreads objects, and those create Windows Events: a mutex the
// first time a thread has to wait for it, a condition variable when it is made. GT7 keeps getting
// pthread mutexes and condition variables and drops them without pthread_*_destroy (their memory
// freed with the object they sit in), which the runtime cannot see: every one kept its Events.
// 100 to 800 a second leaked (500,000 handles after 40 minutes, 1.2 GB of kernel pool). These
// wait on the lock word itself (WaitOnAddress), so a dropped one costs only its few bytes.
//
// Same interface as the std types (lock, try_lock, unlock, try_lock_for, try_lock_until), so
// std::unique_lock, std::lock_guard and std::condition_variable_any work with them unchanged.
// No windows.h here: this header reaches much of the runtime (TimedWait.hpp).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>

#ifdef _WIN32
#include <intrin.h>
#endif

namespace RytyThreads {

#ifdef _WIN32

namespace AddressWaitDetail {
constexpr std::uint32_t Forever = 0xFFFFFFFFu; // INFINITE
// In AddressMutex.cpp: WaitOnAddress / WakeByAddressSingle, looked up once from KernelBase.
// Wait returns once *word may differ from expected, or after `milliseconds`.
void Wait(std::atomic<std::uint32_t>& word, std::uint32_t expected, std::uint32_t milliseconds);
void WakeOne(std::atomic<std::uint32_t>& word);
// The calling thread's id, from its TEB (ClientId.UniqueThread on x64): never 0.
inline std::uint32_t CurrentThreadId() {
    return __readgsdword(0x48);
}
} // namespace AddressWaitDetail

// 0 free, 1 locked, 2 locked and maybe waited for (U. Drepper, "Futexes Are Tricky", mutex 3).
class AddressMutex {
public:
    AddressMutex() = default;
    AddressMutex(const AddressMutex&) = delete;
    AddressMutex& operator=(const AddressMutex&) = delete;

    bool try_lock() noexcept {
        std::uint32_t expected = 0;
        return state.compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed);
    }

    void lock() {
        if (try_lock()) return;
        std::uint32_t current = state.exchange(2, std::memory_order_acquire);
        while (current != 0) {
            AddressWaitDetail::Wait(state, 2, AddressWaitDetail::Forever);
            current = state.exchange(2, std::memory_order_acquire);
        }
    }

    void unlock() {
        if (state.exchange(0, std::memory_order_release) == 2) AddressWaitDetail::WakeOne(state);
    }

    template <class Rep, class Period>
    bool try_lock_for(const std::chrono::duration<Rep, Period>& timeout) {
        return try_lock_until(std::chrono::steady_clock::now() + timeout);
    }

    template <class Clock, class Duration>
    bool try_lock_until(const std::chrono::time_point<Clock, Duration>& deadline) {
        if (try_lock()) return true;
        std::uint32_t current = state.exchange(2, std::memory_order_acquire);
        while (current != 0) {
            const auto now = Clock::now();
            // Timed out with the word at 2: the next unlock wakes one waiter, maybe for nothing.
            if (now >= deadline) return false;
            const long long left = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
            const auto wait = left >= static_cast<long long>(AddressWaitDetail::Forever)
                                  ? AddressWaitDetail::Forever - 1
                                  : static_cast<std::uint32_t>(left);
            AddressWaitDetail::Wait(state, 2, wait);
            current = state.exchange(2, std::memory_order_acquire);
        }
        return true;
    }

private:
    std::atomic<std::uint32_t> state{0};
};

// The owner's thread id and how deep it locked; the inner mutex is taken once.
class AddressRecursiveMutex {
public:
    AddressRecursiveMutex() = default;
    AddressRecursiveMutex(const AddressRecursiveMutex&) = delete;
    AddressRecursiveMutex& operator=(const AddressRecursiveMutex&) = delete;

    bool try_lock() noexcept {
        if (Again()) return true;
        if (!inner.try_lock()) return false;
        Take();
        return true;
    }

    void lock() {
        if (Again()) return;
        inner.lock();
        Take();
    }

    void unlock() {
        if (--depth == 0) {
            owner.store(0, std::memory_order_relaxed);
            inner.unlock();
        }
    }

    template <class Rep, class Period>
    bool try_lock_for(const std::chrono::duration<Rep, Period>& timeout) {
        return try_lock_until(std::chrono::steady_clock::now() + timeout);
    }

    template <class Clock, class Duration>
    bool try_lock_until(const std::chrono::time_point<Clock, Duration>& deadline) {
        if (Again()) return true;
        if (!inner.try_lock_until(deadline)) return false;
        Take();
        return true;
    }

private:
    bool Again() noexcept {
        if (owner.load(std::memory_order_relaxed) != AddressWaitDetail::CurrentThreadId()) return false;
        ++depth;
        return true;
    }
    void Take() noexcept {
        owner.store(AddressWaitDetail::CurrentThreadId(), std::memory_order_relaxed);
        depth = 1;
    }

    AddressMutex inner;
    // Written only by the thread holding `inner`; a thread compares it with its own id, which no
    // other thread ever stores, so a stale value can never match.
    std::atomic<std::uint32_t> owner{0};
    unsigned depth = 0; // the owner's only
};

#else

using AddressMutex = std::timed_mutex;
using AddressRecursiveMutex = std::recursive_timed_mutex;

#endif

} // namespace RytyThreads

#endif
