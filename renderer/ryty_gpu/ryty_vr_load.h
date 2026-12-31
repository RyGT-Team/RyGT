// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <optional>
#include <vector>

#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <tlhelp32.h>

#include "common/types.h"
#include "ryty_gpu/ryty_vr_stats.h"

/// DIAG-GT7-959 (SHADGT_VR_LOAD_LOG=0: off): how busy the computer is during a race, as the same race is slower on some days than on others.
/// Every ten seconds a line: the graphics card's load, clock, heat and what holds it back, its share by program, and the processor's by
/// program. A thread of its own at low priority asks for all of it; the game and the headset's thread wait for nothing here.
namespace Vulkan::RytyVr::Load {

inline std::atomic<bool> g_racing{};     ///< eye pictures are shown
inline std::atomic<int> g_cars{-1};      ///< in the race's list of cars
inline std::atomic<bool> g_stop{};
inline std::atomic<u32> g_pictures{};     ///< new ones of the game shown in the headset, so far
inline std::atomic<u32> g_eye{}, g_sharp{}; ///< pixels an eye picture and its sharp part are wide

/// DIAG-GT7-963: the game's window. Windows puts the screen together anew for each of its pictures: over a large screen with a high
/// refresh rate that takes more of the card than over a smaller one.
inline std::string Window() {
    HWND found{};
    EnumWindows([](HWND window, LPARAM to) -> BOOL {
        DWORD of = 0;
        RECT at{};
        GetWindowThreadProcessId(window, &of);
        if (of != GetCurrentProcessId() || !IsWindowVisible(window)) return TRUE;
        if (!IsIconic(window) && (!GetWindowRect(window, &at) || at.right - at.left < 600)) return TRUE;
        *reinterpret_cast<HWND*>(to) = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&found));
    if (!found) return "no window";
    RECT inside{};
    GetClientRect(found, &inside);
    MONITORINFOEXW screen{};
    screen.cbSize = sizeof(screen);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!GetMonitorInfoW(MonitorFromWindow(found, MONITOR_DEFAULTTONEAREST), &screen) || !EnumDisplaySettingsW(screen.szDevice, ENUM_CURRENT_SETTINGS, &mode)) return "no screen";
    char line[200];
    std::snprintf(line, sizeof(line), "window %ldx%ld%s on the %s screen, %lux%lu at %lu Hz", inside.right, inside.bottom, IsIconic(found) ? " minimised" : IsZoomed(found) ? " maximised" : "",
                  screen.dwFlags & MONITORINFOF_PRIMARY ? "main" : "other", mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency);
    return line;
}

/// NVIDIA's library, loaded by name: without it the card's part is left out.
class Card {
    struct Rates {
        unsigned card, memory;
    };
    using Init = int (*)();
    using ByIndex = int (*)(unsigned, void**);
    using GetRates = int (*)(void*, Rates*);
    using GetOne = int (*)(void*, int, unsigned*);
    using GetPower = int (*)(void*, unsigned*);
    using GetWhy = int (*)(void*, unsigned long long*);
    void* card = nullptr;
    GetRates rates = nullptr;
    GetOne clock = nullptr, heat = nullptr;
    GetPower power = nullptr;
    GetWhy why = nullptr;

public:
    double load = 0, mhz = 0, watts = 0;
    unsigned degrees = 0, asked = 0;
    unsigned long long held = 0; ///< bits: 0x4 power limit, 0x20 and 0x40 heat, 0x80 power brake

    Card() {
        const HMODULE dll = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) return;
        const auto get = [&]<typename T>(T& to, const char* name) { to = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(dll, name))); };
        Init init = nullptr;
        ByIndex by_index = nullptr;
        get(init, "nvmlInit_v2"), get(by_index, "nvmlDeviceGetHandleByIndex_v2"), get(rates, "nvmlDeviceGetUtilizationRates");
        get(clock, "nvmlDeviceGetClockInfo"), get(heat, "nvmlDeviceGetTemperature"), get(power, "nvmlDeviceGetPowerUsage");
        get(why, "nvmlDeviceGetCurrentClocksThrottleReasons");
        if (!init || !by_index || init() != 0 || by_index(0, &card) != 0) card = nullptr;
    }
    void Ask() {
        if (!card) return;
        ++asked;
        if (Rates r{}; rates && rates(card, &r) == 0) load += r.card;
        if (unsigned v = 0; clock && clock(card, 0, &v) == 0) mhz += v;
        if (unsigned v = 0; heat && heat(card, 0, &v) == 0) degrees = std::max(degrees, v);
        if (unsigned v = 0; power && power(card, &v) == 0) watts += v / 1000.0;
        if (unsigned long long v = 0; why && why(card, &v) == 0) held |= v;
    }
    /// FEAT-GT7-1198: the load and the clock now.
    void Show() {
        if (!card) return;
        if (Rates r{}; rates && rates(card, &r) == 0) Stats::g_card_load.store(r.card, std::memory_order_relaxed);
        if (unsigned v = 0; clock && clock(card, 0, &v) == 0) Stats::g_card_mhz.store(v, std::memory_order_relaxed);
    }
    void Clear() {
        load = mhz = watts = 0, degrees = asked = 0, held = 0;
    }
};

/// The card's time by program, as the Task Manager has it: its 3D and compute queues.
class Shares {
    using Open = PDH_STATUS(WINAPI*)(LPCWSTR, DWORD_PTR, PDH_HQUERY*);
    using Add = PDH_STATUS(WINAPI*)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER*);
    using Collect = PDH_STATUS(WINAPI*)(PDH_HQUERY);
    using Values = PDH_STATUS(WINAPI*)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_W);
    PDH_HQUERY query = nullptr;
    std::array<PDH_HCOUNTER, 2> counters{};
    Collect collect = nullptr;
    Values values = nullptr;

public:
    Shares() {
        const HMODULE dll = LoadLibraryExW(L"pdh.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) return;
        const auto get = [&]<typename T>(T& to, const char* name) { to = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(dll, name))); };
        Open open = nullptr;
        Add add = nullptr;
        get(open, "PdhOpenQueryW"), get(add, "PdhAddEnglishCounterW"), get(collect, "PdhCollectQueryData"), get(values, "PdhGetFormattedCounterArrayW");
        if (!open || !add || !collect || !values || open(nullptr, 0, &query) != ERROR_SUCCESS) {
            query = nullptr;
            return;
        }
        if (add(query, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &counters[0]) != ERROR_SUCCESS) counters[0] = nullptr;
        if (add(query, L"\\GPU Engine(*engtype_Compute*)\\Utilization Percentage", 0, &counters[1]) != ERROR_SUCCESS) counters[1] = nullptr;
    }
    /// The mean since the call before; the first call gives nothing.
    std::map<DWORD, double> Take() {
        std::map<DWORD, double> by;
        if (!query || collect(query) != ERROR_SUCCESS) return by;
        for (const PDH_HCOUNTER counter : counters) {
            DWORD bytes = 0, count = 0;
            if (!counter || values(counter, PDH_FMT_DOUBLE, &bytes, &count, nullptr) != PDH_STATUS(PDH_MORE_DATA)) continue;
            std::vector<u64> room(bytes / 8 + 1);
            auto* const items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(room.data());
            if (values(counter, PDH_FMT_DOUBLE, &bytes, &count, items) != ERROR_SUCCESS) continue;
            for (DWORD i = 0; i < count; ++i) {
                unsigned pid = 0;
                if (items[i].FmtValue.CStatus <= PDH_CSTATUS_NEW_DATA && swscanf_s(items[i].szName, L"pid_%u_", &pid) == 1) by[pid] += items[i].FmtValue.doubleValue;
            }
        }
        return by;
    }
};

inline u64 Ticks(const FILETIME& t) {
    return u64(t.dwHighDateTime) << 32 | t.dwLowDateTime;
}

/// FEAT-GT7-1198: the processor's load, and the clock of its fastest core: the base clock times Windows' "processor performance".
class Processor {
    using Values = PDH_STATUS(WINAPI*)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_W);
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER counter = nullptr;
    PDH_STATUS(WINAPI* collect)(PDH_HQUERY) = nullptr;
    Values values = nullptr;
    DWORD base = 0;
    u64 idle = 0, all = 0;

public:
    Processor() {
        DWORD bytes = sizeof(base);
        RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"~MHz", RRF_RT_REG_DWORD, nullptr, &base, &bytes);
        const HMODULE dll = LoadLibraryExW(L"pdh.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) return;
        const auto get = [&]<typename T>(T& to, const char* name) { to = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(dll, name))); };
        PDH_STATUS(WINAPI* open)(LPCWSTR, DWORD_PTR, PDH_HQUERY*) = nullptr;
        PDH_STATUS(WINAPI* add)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER*) = nullptr;
        get(open, "PdhOpenQueryW"), get(add, "PdhAddEnglishCounterW"), get(collect, "PdhCollectQueryData"), get(values, "PdhGetFormattedCounterArrayW");
        if (!open || !add || !collect || !values || open(nullptr, 0, &query) != ERROR_SUCCESS) {
            query = nullptr;
        } else if (add(query, L"\\Processor Information(*)\\% Processor Performance", 0, &counter) != ERROR_SUCCESS) {
            counter = nullptr;
        }
    }
    void Show() {
        FILETIME rest, kernel, user;
        if (GetSystemTimes(&rest, &kernel, &user)) {
            const auto ticks = [](const FILETIME& t) { return u64(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
            const u64 idle_now = ticks(rest), all_now = ticks(kernel) + ticks(user);
            if (all != 0 && all_now > all) Stats::g_cpu_load.store(u32(std::clamp(100.5 - 100.0 * (double(idle_now) - double(idle)) / double(all_now - all), 0.0, 100.0)), std::memory_order_relaxed);
            idle = idle_now, all = all_now;
        }
        DWORD bytes = 0, count = 0;
        if (!query || !counter || collect(query) != ERROR_SUCCESS || values(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &bytes, &count, nullptr) != PDH_STATUS(PDH_MORE_DATA)) return;
        std::vector<u64> room(bytes / 8 + 1);
        auto* const items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(room.data());
        if (values(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &bytes, &count, items) != ERROR_SUCCESS) return;
        double most = 0;
        for (DWORD i = 0; i < count; ++i)
            if (items[i].FmtValue.CStatus <= PDH_CSTATUS_NEW_DATA) most = std::max(most, items[i].FmtValue.doubleValue);
        Stats::g_cpu_mhz.store(u32(most * base / 100.0), std::memory_order_relaxed);
    }
};

/// Processor time by program, in cores since the call before.
class Cores {
    std::map<DWORD, u64> last;
    std::chrono::steady_clock::time_point at{};
    u64 idle = 0, all = 0;

public:
    std::map<DWORD, std::string> names;
    double busy = 0; ///< of the whole processor, %

    std::map<DWORD, double> Take() {
        std::map<DWORD, double> by;
        std::map<DWORD, u64> now;
        const auto when = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(when - at).count();
        const HANDLE list = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (list == INVALID_HANDLE_VALUE) return by;
        names.clear();
        PROCESSENTRY32 one{};
        one.dwSize = sizeof(one);
        for (BOOL more = Process32First(list, &one); more; more = Process32Next(list, &one)) {
            std::string& name = names[one.th32ProcessID];
            for (const auto* c = one.szExeFile; *c; ++c) name += *c > 32 && *c < 127 ? char(*c) : '_';
            if (name.size() > 4 && name.ends_with(".exe")) name.resize(name.size() - 4);
            if (const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, one.th32ProcessID)) {
                FILETIME made, ended, kernel, user;
                if (GetProcessTimes(process, &made, &ended, &kernel, &user)) {
                    const u64 used = now[one.th32ProcessID] = Ticks(kernel) + Ticks(user);
                    if (const auto was = last.find(one.th32ProcessID); was != last.end() && used >= was->second && seconds > 0) by[one.th32ProcessID] = double(used - was->second) * 1e-7 / seconds;
                }
                CloseHandle(process);
            }
        }
        CloseHandle(list);
        FILETIME rest, kernel, user;
        if (GetSystemTimes(&rest, &kernel, &user)) { // the kernel's part has the idle time in it
            const u64 idle_now = Ticks(rest), all_now = Ticks(kernel) + Ticks(user);
            busy = all_now > all && all != 0 ? 100.0 - 100.0 * double(idle_now - idle) / double(all_now - all) : 0;
            idle = idle_now, all = all_now;
        }
        last = std::move(now), at = when;
        return by;
    }
};

/// "game 71, VarjoCompositor 9, dwm 2": the largest ones over `least`.
inline std::string Largest(const std::map<DWORD, double>& by, const std::map<DWORD, std::string>& names, const char* form, double least) {
    std::vector<std::pair<double, std::string>> order;
    const DWORD own = GetCurrentProcessId();
    std::map<std::string, double> together; // a program with many processes is one
    for (const auto& [pid, value] : by) {
        const auto name = names.find(pid);
        together[pid == own ? "the game" : name != names.end() ? name->second : "?"] += value;
    }
    for (const auto& [name, value] : together)
        if (value >= least) order.emplace_back(value, name);
    std::ranges::sort(order, std::greater{});
    std::string text;
    for (size_t i = 0; i < std::min<size_t>(order.size(), 8); ++i) {
        char value[32];
        std::snprintf(value, sizeof(value), form, order[i].first);
        text += (i ? ", " : "") + order[i].second + ' ' + value;
    }
    return text.empty() ? "-" : text;
}

/// Starts the thread; `log`: a line for the log. SHADGT_VR_LOAD_LOG=<2 to 60>: every so many seconds, 10 unless set.
inline void Begin(void (*log)(const char*)) {
    static std::atomic<bool> begun{};
    const char* const env = std::getenv("SHADGT_VR_LOAD_LOG");
    if ((env && env[0] == '0') || begun.exchange(true)) return;
    const u32 every = env && std::atoi(env) >= 2 ? u32(std::min(std::atoi(env), 60)) : 10u;
    std::thread([log, every] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        Card card;
        Shares shares;
        Cores cores;
        std::optional<Processor> processor;
        bool ready = false;
        u32 pictures = 0;
        for (u32 second = 0; !g_stop.load(std::memory_order_relaxed); ++second) {
            Sleep(1000);
            if (!g_racing.load(std::memory_order_relaxed)) {
                ready = false;
                continue;
            }
            if (Stats::g_wanted.load(std::memory_order_relaxed)) {
                if (!processor) processor.emplace();
                card.Show(), processor->Show();
            }
            if (!ready) {
                shares.Take(), cores.Take(), card.Clear();
                ready = true, second = 0, pictures = g_pictures.load(std::memory_order_relaxed);
                continue;
            }
            if (second % 2 == 0) card.Ask();
            if (second < every) continue;
            const auto of_card = shares.Take();
            const auto of_cores = cores.Take();
            const double n = std::max(card.asked, 1u);
            char head[256];
            std::snprintf(head, sizeof(head), "DIAG-GT7-959: the card %.0f %% busy, %.0f MHz, %.0f W, %u degrees, held back 0x%llx; %d cars; the processor %.0f %% busy", card.load / n,
                          card.mhz / n, card.watts / n, card.degrees, card.held, g_cars.load(std::memory_order_relaxed), cores.busy);
            log(head); // (the log cuts lines at 512)
            log(("DIAG-GT7-959: the card by program, %: " + Largest(of_card, cores.names, "%.1f", 0.3) + " | cores by program: " + Largest(of_cores, cores.names, "%.2f", 0.03)).c_str());
            const u32 now = g_pictures.load(std::memory_order_relaxed);
            std::snprintf(head, sizeof(head), "DIAG-GT7-963: %.1f pictures/s; in the headset %ux%u an eye, sharp part %ux%u; ", double(now - pictures) / every, g_eye.load(), g_eye.load(), g_sharp.load(), g_sharp.load());
            log((head + Window()).c_str());
            pictures = now;
            card.Clear(), second = 0;
        }
    }).detach();
}

} // namespace Vulkan::RytyVr::Load
