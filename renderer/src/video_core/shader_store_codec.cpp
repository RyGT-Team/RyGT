// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#define ZSTD_STATIC_LINKING_ONLY
#include <zdict.h>
#include <zstd.h>

#include "video_core/shader_store_codec.h"

namespace Storage::Codec {

int WriteLevel() {
    static const int level = [] {
        const char* env = std::getenv("SHADGT_STORE_ZSTD_LEVEL");
        if (!env || !*env) return 3;
        const int value = std::atoi(env);
        return value <= 0 ? 0 : value > ZSTD_maxCLevel() ? ZSTD_maxCLevel() : value;
    }();
    return level;
}

std::vector<std::uint8_t> Compress(std::span<const std::uint8_t> bytes, int level) {
    std::vector<std::uint8_t> frame(ZSTD_compressBound(bytes.size()));
    const std::size_t size = ZSTD_compress(frame.data(), frame.size(), bytes.data(), bytes.size(), level);
    if (ZSTD_isError(size)) return {};
    frame.resize(size);
    return frame;
}

bool Decompress(std::span<const std::uint8_t> frame, std::vector<std::uint8_t>& out) {
    out.clear();
    const unsigned long long size = ZSTD_getFrameContentSize(frame.data(), frame.size());
    if (size == ZSTD_CONTENTSIZE_UNKNOWN || size == ZSTD_CONTENTSIZE_ERROR || size > MaxBlobSize) {
        return false;
    }
    // Exactly one frame: trailing bytes are a torn or foreign file.
    if (ZSTD_findFrameCompressedSize(frame.data(), frame.size()) != frame.size()) {
        return false;
    }
    out.resize(std::size_t(size));
    const std::size_t got = ZSTD_decompress(out.data(), out.size(), frame.data(), frame.size());
    if (ZSTD_isError(got) || got != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

namespace {

enum Stream : unsigned { Commands, Small, Constants, Types, Results, Values, Streams };
enum class From { Nothing, LastResult, NextResult, WordBefore };
struct Place {
    Stream stream;
    From from;
};

/// Where word `k` of an instruction goes, and what it is counted from. Any answer comes back right, as both ways ask the same.
constexpr Place PlaceOf(std::uint32_t op, std::uint32_t k) {
    if (op == 43 && k >= 3) return {Constants, From::Nothing}; // OpConstant's value
    if ((op >= 3 && op <= 7) || op == 10 || op == 11 || op == 14 || op == 16 || op == 17 || op == 71 || op == 72 || (op >= 19 && op <= 33)) {
        return {Small, From::Nothing}; // names, modes, decorations, types
    }
    if (op == 74) return {Values, From::WordBefore}; // OpGroupDecorate: a list
    const bool no_result = op == 15 || op == 56 || (op >= 62 && op <= 64) || op == 99 || op == 224 || op == 225 || op == 228 || op == 246 || op == 247 ||
                           (op >= 249 && op <= 255) || op == 4416;
    if (!no_result && k == 1) return {Types, From::Nothing};
    if (!no_result && k == 2) return {Results, From::NextResult};
    return {Values, From::LastResult};
}

constexpr std::uint32_t Fold(std::uint32_t x) { // small steps either way become small numbers
    return (x << 1) ^ (x >> 31 ? ~0u : 0u);
}
constexpr std::uint32_t Unfold(std::uint32_t x) {
    return (x >> 1) ^ (x & 1 ? ~0u : 0u);
}

void Put(std::vector<std::uint8_t>& out, std::uint32_t x) {
    for (; x > 127; x >>= 7) out.push_back(std::uint8_t(x | 128));
    out.push_back(std::uint8_t(x));
}

constexpr std::uint32_t SpirvMagic = 0x07230203u;
constexpr std::size_t HeaderWords = 5, SortedHead = (2 + Streams) * 4;

} // namespace

bool WriteSorted() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_STORE_SORTED");
        return !(env && env[0] == '0');
    }();
    return on;
}

std::vector<std::uint8_t> SortSpirv(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < HeaderWords * 4 || bytes.size() % 4 != 0 || bytes.size() > MaxBlobSize) return {};
    std::vector<std::uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), bytes.size());
    if (words[0] != SpirvMagic) return {};
    std::vector<std::uint8_t> streams[Streams];
    for (const Stream stream : {Commands, Results, Values}) streams[stream].reserve(words.size() / 2);
    for (std::size_t i = 0; i < HeaderWords; ++i) Put(streams[Small], words[i]);
    std::uint32_t last = 0;
    for (std::size_t at = HeaderWords; at < words.size();) {
        const std::uint32_t op = words[at] & 0xffff, count = words[at] >> 16;
        if (count == 0 || count > words.size() - at) return {};
        Put(streams[Commands], op);
        Put(streams[Commands], count);
        for (std::uint32_t k = 1; k < count; ++k) {
            const std::uint32_t word = words[at + k];
            const Place place = PlaceOf(op, k);
            auto& out = streams[place.stream];
            switch (place.from) {
            case From::Nothing:
                if (place.stream == Constants) {
                    for (int i = 0; i < 32; i += 8) out.push_back(std::uint8_t(word >> i));
                } else {
                    Put(out, word);
                }
                break;
            case From::LastResult: Put(out, Fold(last - word)); break;
            case From::WordBefore: Put(out, Fold(word - words[at + k - 1])); break;
            case From::NextResult:
                Put(out, Fold(word - last));
                last = word;
                break;
            }
        }
        at += count;
    }
    std::vector<std::uint8_t> sorted(SortedHead);
    const auto head = [&](std::size_t i, std::size_t value) {
        const std::uint32_t word = std::uint32_t(value);
        std::memcpy(sorted.data() + i * 4, &word, 4);
    };
    head(0, SortedMagic);
    head(1, words.size());
    for (unsigned i = 0; i < Streams; ++i) {
        head(2 + i, streams[i].size());
        sorted.insert(sorted.end(), streams[i].begin(), streams[i].end());
    }
    std::vector<std::uint8_t> back;
    if (!UnsortSpirv(sorted, back) || back.size() != bytes.size() || std::memcmp(back.data(), bytes.data(), bytes.size()) != 0) return {};
    return sorted;
}

bool UnsortSpirv(std::span<const std::uint8_t> sorted, std::vector<std::uint8_t>& out) {
    out.clear();
    if (sorted.size() < SortedHead || !IsSorted(sorted)) return false;
    const auto head = [&](std::size_t i) {
        std::uint32_t word;
        std::memcpy(&word, sorted.data() + i * 4, 4);
        return word;
    };
    const std::size_t total = head(1);
    if (total < HeaderWords || total > MaxBlobSize / 4) return false;
    const std::uint8_t *at[Streams], *end[Streams];
    std::size_t from = SortedHead;
    for (unsigned i = 0; i < Streams; ++i) {
        const std::size_t size = head(2 + i);
        if (size > sorted.size() - from) return false;
        at[i] = sorted.data() + from;
        from += size;
        end[i] = sorted.data() + from;
    }
    if (from != sorted.size()) return false;
    bool good = true;
    const auto get = [&](unsigned stream) {
        std::uint32_t x = 0;
        for (int shift = 0; shift < 35; shift += 7) {
            if (at[stream] == end[stream]) break;
            const std::uint8_t byte = *at[stream]++;
            x |= std::uint32_t(byte & 127) << shift;
            if (byte < 128) return x;
        }
        good = false;
        return 0u;
    };
    std::vector<std::uint32_t> words(total);
    for (std::size_t i = 0; i < HeaderWords; ++i) words[i] = get(Small);
    std::uint32_t last = 0;
    for (std::size_t to = HeaderWords; to < total && good;) {
        const std::uint32_t op = get(Commands), count = get(Commands);
        if (op > 0xffff || count == 0 || count > 0xffff || count > total - to) return false;
        words[to] = count << 16 | op;
        for (std::uint32_t k = 1; k < count; ++k) {
            const Place place = PlaceOf(op, k);
            std::uint32_t& word = words[to + k];
            if (place.stream == Constants) {
                if (end[Constants] - at[Constants] < 4) return false;
                std::memcpy(&word, at[Constants], 4);
                at[Constants] += 4;
                continue;
            }
            const std::uint32_t x = get(place.stream);
            switch (place.from) {
            case From::Nothing: word = x; break;
            case From::LastResult: word = last - Unfold(x); break;
            case From::WordBefore: word = words[to + k - 1] + Unfold(x); break;
            case From::NextResult: word = last = last + Unfold(x); break;
            }
        }
        to += count;
    }
    for (unsigned i = 0; i < Streams; ++i) good &= at[i] == end[i];
    if (!good || words[0] != SpirvMagic) return false;
    out.resize(total * 4);
    std::memcpy(out.data(), words.data(), out.size());
    return true;
}

namespace {

// A frame's checks before it's read: its size known and within reason, and nothing after it.
bool FrameSize(std::span<const std::uint8_t> frame, std::size_t& size) {
    const unsigned long long content = ZSTD_getFrameContentSize(frame.data(), frame.size());
    if (content == ZSTD_CONTENTSIZE_UNKNOWN || content == ZSTD_CONTENTSIZE_ERROR || content > MaxBlobSize) {
        return false;
    }
    if (ZSTD_findFrameCompressedSize(frame.data(), frame.size()) != frame.size()) return false;
    size = std::size_t(content);
    return true;
}

struct Contexts {
    ZSTD_CCtx* c = ZSTD_createCCtx();
    ZSTD_DCtx* d = ZSTD_createDCtx();
    ~Contexts() {
        ZSTD_freeCCtx(c);
        ZSTD_freeDCtx(d);
    }
};

Contexts& ThreadContexts() {
    thread_local Contexts contexts;
    return contexts;
}

} // namespace

std::shared_ptr<const Dictionary> Dictionary::Make(std::span<const std::uint8_t> bytes, int level) {
    const unsigned id = ZDICT_getDictID(bytes.data(), bytes.size());
    if (id == 0) return nullptr;
    auto dict = std::shared_ptr<Dictionary>(new Dictionary);
    dict->bytes.assign(bytes.begin(), bytes.end());
    dict->id = id;
    dict->cdict = ZSTD_createCDict(dict->bytes.data(), dict->bytes.size(), level);
    dict->ddict = ZSTD_createDDict(dict->bytes.data(), dict->bytes.size());
    if (!dict->cdict || !dict->ddict) return nullptr;
    return dict;
}

Dictionary::~Dictionary() {
    ZSTD_freeCDict(static_cast<ZSTD_CDict*>(cdict));
    ZSTD_freeDDict(static_cast<ZSTD_DDict*>(ddict));
}

std::vector<std::uint8_t> Dictionary::Compress(std::span<const std::uint8_t> data) const {
    std::vector<std::uint8_t> frame(ZSTD_compressBound(data.size()));
    const std::size_t size = ZSTD_compress_usingCDict(ThreadContexts().c, frame.data(), frame.size(),
                                                      data.data(), data.size(),
                                                      static_cast<const ZSTD_CDict*>(cdict));
    if (ZSTD_isError(size)) return {};
    frame.resize(size);
    return frame;
}

bool Dictionary::Decompress(std::span<const std::uint8_t> frame, std::vector<std::uint8_t>& out) const {
    out.clear();
    std::size_t size;
    if (!FrameSize(frame, size)) return false;
    out.resize(size);
    const std::size_t got = ZSTD_decompress_usingDDict(ThreadContexts().d, out.data(), out.size(), frame.data(),
                                                       frame.size(), static_cast<const ZSTD_DDict*>(ddict));
    if (ZSTD_isError(got) || got != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

std::vector<std::uint8_t> TrainDictionary(const std::vector<std::vector<std::uint8_t>>& samples,
                                          std::size_t size) {
    std::vector<std::uint8_t> joined;
    std::vector<std::size_t> sizes;
    for (const auto& sample : samples) {
        if (sample.empty()) continue;
        joined.insert(joined.end(), sample.begin(), sample.end());
        sizes.push_back(sample.size());
    }
    if (sizes.size() < 16) return {};
    std::vector<std::uint8_t> dict(size);
    const std::size_t got = ZDICT_trainFromBuffer(dict.data(), dict.size(), joined.data(), sizes.data(),
                                                  unsigned(sizes.size()));
    if (ZDICT_isError(got)) return {};
    dict.resize(got);
    return dict;
}

std::uint32_t FrameDictionaryId(std::span<const std::uint8_t> frame) {
    if (!IsCompressed(frame)) return 0;
    return ZSTD_getDictID_fromFrame(frame.data(), frame.size());
}

} // namespace Storage::Codec
