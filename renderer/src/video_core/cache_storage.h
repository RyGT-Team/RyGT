// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/path_util.h"
#include "common/singleton.h"
#include "common/types.h"

#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "video_core/shader_store_names.h"

namespace Storage {

/// FIX-018/020's marks: up to which stored permutation each program was translated before a fix.
[[nodiscard]] std::filesystem::path RetranslationMarksPath();

/// FEAT-SGT-324: blobs of the directory store that couldn't be written in this session (a full disk
/// or a locked file), so the preparation tour can tell whether what it recorded was stored.
[[nodiscard]] u64 BlobWriteFailures();

/// SHD-010 leaves another build's translations in the store (SHADGT_KEEP_SHADER_CACHE=1, or a build
/// that knows neither its commit nor its description).
[[nodiscard]] bool StoreMayHoldOtherBuilds();

enum class BlobType : u32 {
    ShaderMeta,
    ShaderBinary,
    PipelineKey,
    ShaderProfile,
};

class DataBase {
public:
    static DataBase& Instance() {
        return *Common::Singleton<DataBase>::Instance();
    }

    void Open();
    /// D10: the store the old renderer fills, read-only next to the new renderer's own store.
    static DataBase& Legacy() {
        static DataBase legacy;
        return legacy;
    }
    /// D10: opens Legacy() for reading (not with an archived cache).
    void OpenLegacy();
    void Close();
    [[nodiscard]] bool IsOpened() const {
        return opened;
    }
    [[nodiscard]] bool UsesCompatibleSibling() const { return compatible_sibling; }
    [[nodiscard]] const std::filesystem::path& StorePath() const { return cache_path; }
    void FinishPreload();

    /// Queued for the store's writer. FIX-SGT-097: with `now` (a directory store only), written on
    /// the caller's thread instead; true then means that the file is in place (not flushed).
    bool Save(BlobType type, const std::string& name, std::vector<u8>&& data, bool now = false);
    bool Save(BlobType type, const std::string& name, std::vector<u32>&& data, bool now = false);

    void Load(BlobType type, const std::string& name, std::vector<u8>& data);
    void Load(BlobType type, const std::string& name, std::vector<u32>& data);
    /// Whether a blob is stored, without reporting a missing one (on-demand loading probes).
    [[nodiscard]] bool Exists(BlobType type, const std::string& name) const;

    void ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func);
    /// PERF-038: names (without extension) and modification times of the stored blobs of a
    /// type. Empty for an archived store.
    std::vector<std::pair<std::string, std::filesystem::file_time_type>> ListBlobs(
        BlobType type) const;

private:
    /// FIX-SGT-311: the .meta and .spv names of a directory store, listed when it opens and noted
    /// by Save. A probe for an absent blob (8 after each program's stored permutations) then asks
    /// no file system: under Wine each one read the whole folder of ~20,000 files.
    /// SHADGT_STORE_NAME_INDEX=0: every probe asks the file system, as before.
    void ListBlobNames();
    [[nodiscard]] bool MayExist(BlobType type, const std::string& name) const;
    void NoteBlobName(BlobType type, const std::string& name);

    StoreNames blob_names;

    std::jthread io_worker{};
    std::jthread tidy_worker{}; // FIX-GT7-056, FIX-GT7-057
    std::filesystem::path cache_path{};
    bool opened{};
    bool archived{};
    bool compatible_sibling{};
};

} // namespace Storage
