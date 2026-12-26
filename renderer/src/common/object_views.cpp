// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

#include "common/object_views.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace Common {

#ifdef _WIN32
namespace {

struct Window {
    std::uint8_t* at;
    std::size_t from, to; ///< the view's own bytes
};
struct Object {
    HANDLE memory;
    std::size_t size;
    std::vector<Window> views;
};

std::mutex g_mutex;
std::map<void*, Object> g_objects;

bool Map(HANDLE memory, std::uint8_t* at, std::size_t offset, std::size_t size) {
    return MapViewOfFile3(memory, GetCurrentProcess(), at, offset, size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                          nullptr, 0) != nullptr;
}

void Unmap(const Window& view) {
    UnmapViewOfFile(view.at);
    VirtualFree(view.at + view.from, 0, MEM_RELEASE);
    UnmapViewOfFile(view.at + view.to);
}

} // namespace

/// Wine wakes the sleepers of a lock by its address. One lock is seen at several here: nobody would wake a helper.
static bool UnderWine() {
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    return kernel && GetProcAddress(kernel, "wine_get_unix_file_name");
}

void* ObjectViews::Make(std::size_t size) noexcept {
    if (UnderWine()) return nullptr;
    size = (size + Page - 1) / Page * Page;
    const HANDLE memory = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                             static_cast<DWORD>(std::uint64_t{size} >> 32), static_cast<DWORD>(size), nullptr);
    if (!memory) return nullptr;
    void* const at = MapViewOfFile(memory, FILE_MAP_ALL_ACCESS, 0, 0, size);
    if (!at) {
        CloseHandle(memory);
        return nullptr;
    }
    std::scoped_lock lock{g_mutex};
    g_objects[at] = {memory, size, {}};
    return at;
}

void* ObjectViews::View(void* object, std::size_t from, std::size_t to) noexcept {
    std::scoped_lock lock{g_mutex};
    const auto found = g_objects.find(object);
    if (found == g_objects.end()) return nullptr;
    auto& [memory, size, views] = found->second;
    if (from == 0 || from >= to || to >= size || from % Page != 0 || to % Page != 0) return nullptr;
    const HANDLE process = GetCurrentProcess();
    // One range of addresses in three pieces: the object's memory, the window, the object's memory.
    auto* const at = static_cast<std::uint8_t*>(VirtualAlloc2(
        process, nullptr, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    if (!at) return nullptr;
    bool front = false, window = false, back = false;
    const bool split = VirtualFree(at, from, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
                       VirtualFree(at + from, to - from, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    if (split) {
        front = Map(memory, at, 0, from);
        window = VirtualAlloc2(process, at + from, to - from, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER,
                               PAGE_READWRITE, nullptr, 0) != nullptr;
        back = Map(memory, at + to, to, size - to);
    }
    if (!front || !window || !back) { // (what stays reserved after a failed split is only addresses)
        const auto drop = [](std::uint8_t* piece, bool mapped) {
            if (mapped) {
                UnmapViewOfFile(piece);
            } else {
                VirtualFree(piece, 0, MEM_RELEASE);
            }
        };
        drop(at, front);
        if (split) {
            VirtualFree(at + from, 0, MEM_RELEASE);
            drop(at + to, back);
        }
        return nullptr;
    }
    views.push_back({at, from, to});
    return at;
}

bool ObjectViews::Free(void* object) noexcept {
    std::scoped_lock lock{g_mutex};
    const auto found = g_objects.find(object);
    if (found == g_objects.end()) return false;
    for (const Window& view : found->second.views) Unmap(view);
    UnmapViewOfFile(object);
    CloseHandle(found->second.memory);
    g_objects.erase(found);
    return true;
}

#else

void* ObjectViews::Make(std::size_t) noexcept {
    return nullptr;
}
void* ObjectViews::View(void*, std::size_t, std::size_t) noexcept {
    return nullptr;
}
bool ObjectViews::Free(void*) noexcept {
    return false;
}

#endif

} // namespace Common
