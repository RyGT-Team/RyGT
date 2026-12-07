// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

namespace VideoCore {
inline std::filesystem::path ShaderStoreMarksPath(const std::filesystem::path& cache_root,
    std::string_view serial, const std::filesystem::path& store, bool sibling) {
    return sibling ? store / "else-scope-fix" : cache_root / (std::string(serial) + ".else-scope-fix");
}
// An existing store with unknown or incompatible translation metadata stays untouched.
// FIX-SGT-394: every existing store is looked at before a new one is made. A missing name before
// a compatible sibling (the base store deleted, .v6 left) used to become a new, empty store, and
// every shader was translated again (GT7: 105,825 translations, 187 s) beside the full one.
inline bool ShaderStoreHasVersion(const std::filesystem::path& path, std::string_view expected) {
    std::ifstream file(path / "store-version.txt");
    std::string version;
    return file && std::getline(file, version) && version == expected;
}

inline std::filesystem::path ShaderStoreSibling(const std::filesystem::path& original,
                                                unsigned suffix) {
    auto path = original;
    if (suffix) path += ".v" + std::to_string(suffix);
    return path;
}

inline std::optional<std::filesystem::path> OpenCompatibleShaderStore(
    const std::filesystem::path& original, std::string_view expected) {
    constexpr unsigned Siblings = 1024;
    for (unsigned suffix = 0; suffix != Siblings; ++suffix) {
        const auto path = ShaderStoreSibling(original, suffix);
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (ec) return {};
        if (exists && ShaderStoreHasVersion(path, expected)) return path;
    }
    // None fits: a new store under the first free name.
    for (unsigned suffix = 0; suffix != Siblings; ++suffix) {
        const auto path = ShaderStoreSibling(original, suffix);
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (ec) return {};
        if (exists) {
            if (ShaderStoreHasVersion(path, expected)) return path; // made meanwhile
            continue;
        }
        if (!std::filesystem::create_directories(path, ec)) {
            if (ec) return {};
            // Another process created it: use it if it is ours, else inspect a sibling.
            if (ShaderStoreHasVersion(path, expected)) return path;
            continue;
        }
        std::ofstream file(path / "store-version.txt", std::ios::out | std::ios::trunc);
        file << expected << '\n';
        file.close();
        if (!file) return {}; // Leave any partial new directory intact.
        return path;
    }
    return {};
}
}
