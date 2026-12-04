// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace Storage {

// Readers must see either the previous complete blob or the replacement, even if the
// filesystem reports a delayed error when the final buffered bytes are flushed at close.
template <typename Writer>
std::error_code PublishShaderBlob(const std::filesystem::path& target, Writer write) {
    static std::atomic<std::uint64_t> sequence{};
    std::filesystem::path temporary;
    std::FILE* file;
    do {
        temporary = target;
        temporary += ".tmp-" + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
#ifdef _WIN32
        file = _wfopen(temporary.c_str(), L"wbx");
#else
        file = std::fopen(temporary.c_str(), "wbx");
#endif
    } while (!file && errno == EEXIST);
    if (!file) {
        return {errno, std::generic_category()};
    }

    std::error_code error;
    errno = 0;
    if (!write(file)) {
        error = {errno ? errno : EIO, std::generic_category()};
    }
    if (std::fclose(file) != 0 && !error) {
        error = {errno ? errno : EIO, std::generic_category()};
    }
    if (!error) {
        std::filesystem::rename(temporary, target, error);
    }
    if (error) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
    }
    return error;
}

// PERF-SGT-306: a blob stored again with the bytes it already has on disk gets only a new write
// time (the order in which the next session loads stored pipelines follows it). Under Wine, writing
// it anew read the whole store folder twice (a new temporary name, then the rename to a name it
// takes over): GT7 stores again every pipeline it uses, about 2,100 at a replay's start, and the
// store's writer kept a core busy for minutes. True: the file holds these bytes and is touched.
inline bool RefreshUnchangedBlob(const std::filesystem::path& target, const void* data,
                                 std::size_t size) {
    std::error_code error;
    const auto on_disk_size = std::filesystem::file_size(target, error);
    if (error || on_disk_size != size) {
        return false;
    }
#ifdef _WIN32
    std::FILE* file = _wfopen(target.c_str(), L"rb");
#else
    std::FILE* file = std::fopen(target.c_str(), "rb");
#endif
    if (!file) {
        return false;
    }
    std::vector<unsigned char> stored(size);
    const bool read = std::fread(stored.data(), 1, size, file) == size;
    std::fclose(file);
    if (!read || (size != 0 && std::memcmp(stored.data(), data, size) != 0)) {
        return false;
    }
    std::filesystem::last_write_time(target, std::filesystem::file_time_type::clock::now(), error);
    return !error;
}

} // namespace Storage
