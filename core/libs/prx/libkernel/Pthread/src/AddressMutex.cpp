// FIX-RT-081: see AddressMutex.hpp.
#include "prx/libkernel/Pthread/include/AddressMutex.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace RytyThreads::AddressWaitDetail {
namespace {
using WaitFn = BOOL(WINAPI*)(volatile VOID*, PVOID, SIZE_T, DWORD);
using WakeFn = VOID(WINAPI*)(PVOID);
struct Functions {
    WaitFn wait = nullptr;
    WakeFn wakeOne = nullptr;
};
// KernelBase exports them from Windows 8 on, Wine too; looked up once, so nothing to link.
const Functions& Get() {
    static const Functions functions = [] {
        Functions f;
        if (HMODULE module = GetModuleHandleW(L"KernelBase.dll")) {
            f.wait = reinterpret_cast<WaitFn>(reinterpret_cast<void*>(GetProcAddress(module, "WaitOnAddress")));
            f.wakeOne = reinterpret_cast<WakeFn>(reinterpret_cast<void*>(GetProcAddress(module, "WakeByAddressSingle")));
        }
        if (!f.wait || !f.wakeOne) f = Functions{};
        return f;
    }();
    return functions;
}
} // namespace

void Wait(std::atomic<std::uint32_t>& word, std::uint32_t expected, std::uint32_t milliseconds) {
    if (const auto& f = Get(); f.wait) {
        f.wait(reinterpret_cast<volatile VOID*>(&word), &expected, sizeof(expected), milliseconds);
        return;
    }
    // Without WaitOnAddress: correct, only coarser.
    if (word.load(std::memory_order_relaxed) == expected) Sleep(milliseconds == 0 ? 0 : 1);
}

void WakeOne(std::atomic<std::uint32_t>& word) {
    if (const auto& f = Get(); f.wakeOne) f.wakeOne(reinterpret_cast<PVOID>(&word));
}
} // namespace RytyThreads::AddressWaitDetail
#endif
