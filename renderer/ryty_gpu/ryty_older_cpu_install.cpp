// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-SGT-536: applies ryty_older_cpu.cpp to the game and to its converted modules.
//
// The game: its code is searched after the red-zone patching (FIX-074), with the trampolines that
// made, and before the game patches; it is changed after them. The modules (app0\...\*.guest.prx):
// those loaded already at once, the others as Windows loads them, before their code runs.

#include <windows.h>
#include <winternl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"
#include "core/loader/dwarf.h"
#include "ryty_gpu/ryty_older_cpu.h"

std::span<u8> RytyRedZoneTrampolines(); // ryty_red_zone.cpp

namespace {

struct CodeSection {
    u8* start;
    u64 size;
};

struct ConvertedImage {
    std::vector<CodeSection> code;
    std::vector<u64> functions; // offsets from the image's base, sorted
};

// The game code of a converted image and its function list, from the EH frame header the converter
// records in .ehmeta. No code: not a converted image.
ConvertedImage ReadConvertedImage(u8* base) {
    ConvertedImage image;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto* section = IMAGE_FIRST_SECTION(nt);
    const u8* ehmeta = nullptr;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if (std::memcmp(section->Name, ".ehmeta", 8) == 0) {
            ehmeta = base + section->VirtualAddress;
        } else if (std::memcmp(section->Name, ".elf", 4) == 0 &&
                   (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) {
            image.code.push_back({base + section->VirtualAddress, section->Misc.VirtualSize});
        }
    }
    if (ehmeta == nullptr) {
        image.code.clear();
        return image;
    }
    u32 header_rva = 0;
    std::memcpy(&header_rva, ehmeta, sizeof(header_rva));
    const auto end = reinterpret_cast<uintptr_t>(base) + nt->OptionalHeader.SizeOfImage;
    std::vector<uintptr_t> starts;
    Dwarf::EHHeaderInfo info{};
    if (header_rva != 0 && header_rva < nt->OptionalHeader.SizeOfImage &&
        Dwarf::DecodeEHHdr(reinterpret_cast<uintptr_t>(base) + header_rva, end, info) &&
        Dwarf::DecodeEHHdrTable(info, end, starts)) {
        for (const uintptr_t start : starts) {
            image.functions.push_back(start - reinterpret_cast<uintptr_t>(base));
        }
        std::ranges::sort(image.functions);
    }
    return image;
}

RytyOlderCpuResult Apply(const ConvertedImage& image, RytyOlderCpuImage* found, std::span<u8> trampolines) {
    std::vector<CodeSection> writable = image.code;
    if (!trampolines.empty()) writable.push_back({trampolines.data(), trampolines.size()});
    std::vector<DWORD> before(writable.size());
    for (size_t i = 0; i < writable.size(); ++i) {
        if (!VirtualProtect(writable[i].start, writable[i].size, PAGE_EXECUTE_READWRITE, &before[i])) {
            std::fprintf(stderr, "[ryty_gpu] FEAT-SGT-536: could not make the code writable (%lu)\n", GetLastError());
            return {};
        }
    }
    const auto result = RytyOlderCpuRewrite(found);
    for (size_t i = 0; i < writable.size(); ++i) {
        DWORD ignored = 0;
        VirtualProtect(writable[i].start, writable[i].size, before[i], &ignored);
        FlushInstructionCache(GetCurrentProcess(), writable[i].start, writable[i].size);
    }
    return result;
}

RytyOlderCpuImage* Scan(u8* base, const ConvertedImage& image, std::span<u8> trampolines) {
    std::vector<RytyOlderCpuRange> ranges;
    for (const auto& code : image.code) {
        const auto start = static_cast<u64>(code.start - base);
        ranges.push_back({start, start + code.size});
    }
    if (!trampolines.empty()) {
        const auto start = static_cast<u64>(trampolines.data() - base);
        ranges.push_back({start, start + trampolines.size()});
    }
    return RytyOlderCpuScan(base, ranges, image.functions);
}

void Report(const wchar_t* name, const RytyOlderCpuResult& result) {
    std::fprintf(stderr,
                 "[ryty_gpu] FEAT-SGT-536: %ls: %llu instructions this processor lacks replaced, %llu "
                 "left to the exception handler, %llu in code a game patch rewrote\n",
                 name, static_cast<unsigned long long>(result.rewritten),
                 static_cast<unsigned long long>(result.trapped + result.raising),
                 static_cast<unsigned long long>(result.changed));
    std::fflush(stderr);
}

ConvertedImage g_game;
RytyOlderCpuImage* g_game_found = nullptr;

void ApplyToModule(void* module, std::wstring_view path) {
    constexpr std::wstring_view Suffix = L".guest.prx";
    if (path.size() < Suffix.size() ||
        _wcsnicmp(path.data() + path.size() - Suffix.size(), Suffix.data(), Suffix.size()) != 0) {
        return;
    }
    const std::wstring name{path.substr(path.find_last_of(L"\\/") + 1)};
    auto* const base = static_cast<u8*>(module);
    const ConvertedImage image = ReadConvertedImage(base);
    RytyOlderCpuImage* const found = image.code.empty() ? nullptr : Scan(base, image, {});
    if (found == nullptr) {
        std::fprintf(stderr, "[ryty_gpu] FEAT-SGT-536: %ls has no function list; its code stays as it is\n",
                     name.c_str());
        return;
    }
    Report(name.c_str(), Apply(image, found, {}));
}

// ntdll's notice of a module that was just mapped (documented, but in no header).
struct LoadedData {
    ULONG flags;
    const UNICODE_STRING* full_name;
    const UNICODE_STRING* base_name;
    void* base;
    ULONG size;
};

void CALLBACK OnModule(ULONG reason, const LoadedData* data, void*) {
    constexpr ULONG Loaded = 1;
    if (reason == Loaded) {
        ApplyToModule(data->base, {data->full_name->Buffer, data->full_name->Length / sizeof(wchar_t)});
    }
}

} // namespace

// Before the game patches.
void RytyOlderCpuFindInGame() {
    if (!RytyOlderCpuNeeded()) return;
    auto* const base = reinterpret_cast<u8*>(GetModuleHandleW(nullptr));
    g_game = ReadConvertedImage(base);
    if (!g_game.code.empty()) g_game_found = Scan(base, g_game, RytyRedZoneTrampolines());
    if (g_game_found == nullptr) {
        std::fprintf(stderr, "[ryty_gpu] FEAT-SGT-536: this processor lacks instructions the game uses, and "
                             "the game has no function list to find them with\n");
    }
}

// After them; no game code has run yet.
void RytyOlderCpuApply() {
    if (!RytyOlderCpuNeeded()) return;
    if (g_game_found != nullptr) {
        Report(L"the game", Apply(g_game, g_game_found, RytyRedZoneTrampolines()));
        g_game_found = nullptr;
        g_game = {};
    }
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    using RegisterFunction = LONG(NTAPI*)(ULONG, decltype(&OnModule), void*, void**);
    const auto listen = reinterpret_cast<RegisterFunction>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrRegisterDllNotification")));
    void* cookie = nullptr;
    if (listen == nullptr || listen(0, &OnModule, nullptr, &cookie) < 0) {
        std::fprintf(stderr, "[ryty_gpu] FEAT-SGT-536: modules loaded from now on keep their code\n");
    }
    // This runs under the loader's lock, so none comes or goes between the two.
    const PEB* const peb = NtCurrentTeb()->ProcessEnvironmentBlock;
    const LIST_ENTRY* const head = &peb->Ldr->InMemoryOrderModuleList;
    for (const LIST_ENTRY* entry = head->Flink; entry != head; entry = entry->Flink) {
        const auto* module = CONTAINING_RECORD(entry, LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
        if (module->DllBase != nullptr) {
            ApplyToModule(module->DllBase, {module->FullDllName.Buffer, module->FullDllName.Length / sizeof(wchar_t)});
        }
    }
}
