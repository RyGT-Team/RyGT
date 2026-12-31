// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: the pictures the card has drawn or computed, read back for ryty-replay after a loop. On the recorder, after
// ReplayDrain. Those with two or more samples are named, not read. Built only with RYGT_REPLAY.

#include <algorithm>
#include <bitset>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

#include "core/libraries/kernel/process.h"
#include "ryty_gpu/ryty_replay_format.h"
#include "ryty_gpu/ryty_replay_record.h"

namespace Vulkan {

int NativeRenderer::ReplayPictures(RytyReplay::PictureSink sink, void* context, bool small, RytyReplay::WholeSink whole) {
    constexpr u64 Room = 128_MB;
    static std::unique_ptr<Native::Rhi::Buffer> buffer; // kept from loop to loop
    if (!buffer) {
        buffer = device->CreateBuffer({.size = Room, .usage = Native::Rhi::BufferUsageTransferDst, .memory = Native::Rhi::MemoryKind::Readback, .name = "replay pictures"});
        if (!buffer || !buffer->Mapped()) {
            buffer.reset();
            return 1;
        }
    }
    struct Found {
        Native::ImageEntry* entry;
        u64 newest;
    };
    std::vector<Found> found;
    {
        std::scoped_lock lock{mutex};
        static const bool all = std::getenv("RYTY_REPLAY_READ_ONLY") != nullptr; // also what no work has written: is it what the game had?
        registry->ForEachImage([&](Native::ImageEntry& entry) {
            if (!entry.image || entry.reused.load()) return;
            u64 newest = entry.write_version.load();
            if (whole) { // only what was written itself: a copy is made again of its sources
                if (newest != 0 && entry.image->Desc().samples == 1) found.push_back({&entry, newest});
                return;
            }
            if (const auto held = held_versions.find(&entry); held != held_versions.end()) {
                for (const auto& [part, version] : held->second) newest = std::max<u64>(newest, version); // copied from its sources
            }
            if (newest != 0 || all) found.push_back({&entry, newest});
        });
    }
    std::ranges::sort(found, {}, [whole](const Found& f) { return std::pair{whole ? u64{0} : f.entry->info.guest_address, f.newest}; });

    struct Cut {
        RytyReplay::Picture picture;
        const Native::ImageEntry* entry;
        vk::ImageAspectFlags aspect;
        u64 at;
    };
    std::vector<Cut> cuts;
    u64 used = 0;
    const auto flush = [&] {
        if (cuts.empty()) return;
        {
            std::scoped_lock lock{mutex};
            auto& s = Begin();
            if (device->PendingImageInit()) {
                EndRendering();
                device->RecordPendingImageInit(*s.list);
            }
            GlobalBarrier();
            for (const Cut& cut : cuts) {
                const auto& p = cut.picture;
                const bool volume = cut.entry->image->Desc().dim == Native::Rhi::ImageDim::D3;
                s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(cut.entry->image->NativeHandle())}, vk::ImageLayout::eGeneral,
                                        vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                                        vk::BufferImageCopy{.bufferOffset = cut.at,
                                                            .imageSubresource{.aspectMask = cut.aspect,
                                                                              .mipLevel = p.mip,
                                                                              .baseArrayLayer = volume ? 0 : p.layer,
                                                                              .layerCount = volume ? 1 : p.layers},
                                                            .imageOffset = {0, 0, volume ? s32(p.layer) : 0},
                                                            .imageExtent = {p.width, p.height, volume ? p.layers : 1u}});
            }
            s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeHost); // (the global one does not reach the CPU)
        }
        r.scheduler.Finish();
        buffer->Invalidate();
        for (Cut& cut : cuts) {
            const u8* const bytes = buffer->Mapped() + cut.at;
            cut.picture.hash = XXH3_64bits(bytes, cut.picture.bytes);
            if (whole) {
                const RytyReplay::CardPicture head{.picture = cut.picture, .version = cut.entry->write_version.load(), .from_cpu = cut.entry->from_cpu, .info_bytes = sizeof(cut.entry->info)};
                whole(context, &head, &cut.entry->info, bytes);
                continue;
            }
            sink(context, &cut.picture, bytes);
        }
        cuts.clear();
        used = 0;
    };
    // One whose bytes are not read, of several samples or too large. A recording's second pass has no sink, only `whole`, which cannot do
    // without the bytes: it leaves the picture out.
    u32 left_out = 0;
    const auto without_bytes = [&](const RytyReplay::Picture& picture) {
        if (sink) sink(context, &picture, nullptr);
        ++left_out;
    };
    for (const auto& [entry, newest] : found) {
        const auto& desc = entry->image->Desc();
        const auto format = static_cast<vk::Format>(desc.format);
        RytyReplay::Picture picture{.address = entry->info.guest_address, .format = u32(format), .samples = desc.samples, .target = !entry->from_cpu};
        if (static const bool tell = std::getenv("RYTY_REPLAY_ORDER") != nullptr; tell) { // in which order they were made
            std::fprintf(stderr, "order %llu %llu card-%llx-f%u-%ux%u %s\n", (unsigned long long)frame, (unsigned long long)newest, (unsigned long long)picture.address,
                         picture.format, desc.width, desc.height, picture.target ? "target" : "texture");
        }
        if (desc.samples > 1) {
            picture.width = desc.width, picture.height = desc.height;
            without_bytes(picture);
            continue;
        }
        struct Aspect {
            vk::ImageAspectFlagBits bit;
            u32 bytes, wide, high; ///< of a block
        };
        std::vector<Aspect> aspects;
        switch (format) {
        case vk::Format::eD16Unorm: aspects = {{vk::ImageAspectFlagBits::eDepth, 2, 1, 1}}; break;
        case vk::Format::eD32Sfloat: aspects = {{vk::ImageAspectFlagBits::eDepth, 4, 1, 1}}; break;
        case vk::Format::eD32SfloatS8Uint:
        case vk::Format::eD24UnormS8Uint: aspects = {{vk::ImageAspectFlagBits::eDepth, 4, 1, 1}, {vk::ImageAspectFlagBits::eStencil, 1, 1, 1}}; break;
        case vk::Format::eD16UnormS8Uint: aspects = {{vk::ImageAspectFlagBits::eDepth, 2, 1, 1}, {vk::ImageAspectFlagBits::eStencil, 1, 1, 1}}; break;
        case vk::Format::eS8Uint: aspects = {{vk::ImageAspectFlagBits::eStencil, 1, 1, 1}}; break;
        default: {
            const auto block = vk::blockExtent(format);
            aspects = {{vk::ImageAspectFlagBits::eColor, u32(vk::blockSize(format)), block[0], block[1]}};
        }
        }
        const bool volume = desc.dim == Native::Rhi::ImageDim::D3;
        for (const Aspect& aspect : aspects) {
            for (u32 mip = 0; mip < desc.mips; ++mip) {
                picture.aspect = u32(aspect.bit), picture.mip = mip;
                picture.width = std::max(desc.width >> mip, 1u), picture.height = std::max(desc.height >> mip, 1u);
                u32 count = volume ? std::max(desc.depth >> mip, 1u) : desc.layers;
                if (!whole && !volume && count == 8 && desc.width == desc.height) count = 6; // a cube, its layers made up to a power of two: nothing is ever in the last two
                const u64 one = u64((picture.width + aspect.wide - 1) / aspect.wide) * ((picture.height + aspect.high - 1) / aspect.high) * aspect.bytes;
                if (small && one * count > 64_KB && !RytyReplay::IsDisplay(picture)) continue;
                if (one > Room) {
                    picture.bytes = 0;
                    without_bytes(picture);
                    continue;
                }
                const u32 step = u32(std::min<u64>(count, Room / one));
                for (picture.layer = 0; picture.layer < count; picture.layer += step) {
                    picture.layers = std::min(step, count - picture.layer);
                    picture.bytes = one * picture.layers;
                    u64 at = (used + 47) / 48 * 48; // (a multiple of every block's size and of four)
                    if (at + picture.bytes > Room) flush(), at = 0;
                    used = at + picture.bytes;
                    cuts.push_back({picture, entry, aspect.bit, at});
                }
            }
        }
    }
    flush();
    if (whole && left_out != 0) std::fprintf(stderr, "[replay] %u pictures are not in the recording: of several samples, or too large\n", left_out);
    return 0;
}

/// One level of a picture of card-pictures.bin, put back. In the order of the file: a picture's version is given anew.
/// 1: no such picture can be made; 2: the description is another build's.
int NativeRenderer::ReplayRestore(const RytyReplay::CardPicture& head, const void* info_bytes, const u8* bytes) {
    static_assert(std::is_trivially_copyable_v<VideoCore::ImageInfo>);
    static std::unique_ptr<Native::Rhi::Buffer> buffer;
    static Native::ImageEntry* entry = nullptr;
    static u64 of = 0; ///< the version `entry` is for, and its description: one version may be several pictures'
    static std::vector<u8> of_info;
    VideoCore::ImageInfo info;
    if (head.info_bytes != sizeof(info)) return 2;
    std::memcpy(static_cast<void*>(&info), info_bytes, sizeof(info));
    const auto& p = head.picture;
    if (!buffer || buffer->Size() < p.bytes) {
        buffer = device->CreateBuffer({.size = std::max<u64>(p.bytes, 32_MB), .usage = Native::Rhi::BufferUsageTransferSrc, .memory = Native::Rhi::MemoryKind::Upload, .name = "replay restore"});
        if (!buffer || !buffer->Mapped()) return buffer.reset(), 1;
    }
    std::memcpy(buffer->Mapped(), bytes, p.bytes);
    {
        std::scoped_lock lock{mutex};
        auto& s = Begin();
        EndRendering();
        const auto* const words = static_cast<const u8*>(info_bytes);
        if (std::exchange(of, head.version) != head.version || !std::ranges::equal(of_info, std::span{words, head.info_bytes}) || p.mip + p.layer == 0) {
            of_info.assign(words, words + head.info_bytes);
            entry = registry->Find(info, !head.from_cpu, frame, true, true);
            if (entry && (entry->info.size != info.size || entry->info.resources != info.resources || entry->info.pixel_format != info.pixel_format)) entry = nullptr;
            if (entry && head.from_cpu) registry->RecordUploads(*s.list, std::span{&entry, 1}); // so that the game's writes there are watched
            if (entry) {
                // A new target would begin with what the memory holds there: that is still queued, and would come over this.
                if (!head.from_cpu) entry->needs_upload.store(false), entry->force_upload.store(false), entry->rewrite = Native::ImageEntry::Rewrite::None;
                WrittenSubresources(entry, 0, nullptr);
            }
        }
        if (!entry || !entry->image) return 1;
        // What was made has to hold it: written past an edge, the card was lost.
        const auto& made = entry->image->Desc();
        const bool deep = made.dim == Native::Rhi::ImageDim::D3;
        const u32 layers = deep ? std::max(made.depth >> p.mip, 1u) : made.layers;
        if (p.mip >= made.mips || p.width != std::max(made.width >> p.mip, 1u) || p.height != std::max(made.height >> p.mip, 1u) || p.layer + p.layers > layers ||
            made.samples != p.samples || u32(made.format) != p.format) {
            std::printf("another picture was made: %ux%u, %u layers, %u levels, format %u; its description says %ux%u, format %u\n", made.width, made.height, layers, made.mips,
                        u32(made.format), entry->info.size.width, entry->info.size.height, u32(entry->info.pixel_format));
            return 1;
        }
        if (device->PendingImageInit()) device->RecordPendingImageInit(*s.list);
        GlobalBarrier();
        const bool volume = entry->image->Desc().dim == Native::Rhi::ImageDim::D3;
        s.cmd.copyBufferToImage(vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())}, vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())}, vk::ImageLayout::eGeneral,
                                vk::BufferImageCopy{.bufferOffset = 0,
                                                    .imageSubresource{.aspectMask = vk::ImageAspectFlagBits(p.aspect),
                                                                      .mipLevel = p.mip,
                                                                      .baseArrayLayer = volume ? 0 : p.layer,
                                                                      .layerCount = volume ? 1 : p.layers},
                                                    .imageOffset = {0, 0, volume ? s32(p.layer) : 0},
                                                    .imageExtent = {p.width, p.height, volume ? p.layers : 1u}});
        GlobalBarrier();
    }
    r.scheduler.Finish(); // (one buffer for all)
    return 0;
}

namespace {
struct CardPages { ///< 4 KB each, 512 in a group
    std::mutex mutex;
    struct Group {
        std::bitset<512> written, may;
        std::bitset<512> ever; ///< the card wrote there once: words of it may be the card's though the game wrote others since
    };
    std::unordered_map<u64, Group> groups;

    /// Each group once, with the pages of it that are meant.
    template <typename Each>
    void ForEachGroup(VAddr begin, VAddr end, Each&& each) {
        static const std::bitset<512> all = ~std::bitset<512>{};
        for (u64 page = begin >> 12, last = (end + 4095) >> 12; page < last;) {
            const u64 group = page >> 9, first = page & 511, behind = std::min<u64>(512, first + (last - page));
            each(group, behind - first == 512 ? all : (all >> (512 - (behind - first))) << first);
            page += behind - first;
        }
    }
} g_card_pages;

/// Only a game that can be recorded needs to know, and a replay.
bool NotesCard() {
    static const bool on = [] {
        if (std::getenv("RYTY_REPLAY_WINDOW")) return true;
        const char* const env = std::getenv("SHADGT_OFFLINE_RECORDER");
        return env && *env && !(env[0] == '0' && !env[1]);
    }();
    return on;
}
} // namespace

void NativeRenderer::ReplayNoteCard(VAddr address, u64 size, bool exact) noexcept {
    ReplayRecord::Flight::Used(address, size);
    ReplayRecord::Flight::CardWrites(address, size);
    if (size == 0 || !NotesCard()) return;
    const bool sure = exact || size <= 1_MB;
    std::scoped_lock lock{g_card_pages.mutex};
    g_card_pages.ForEachGroup(address, address + size, [sure](u64 group, const std::bitset<512>& pages) {
        auto& of = g_card_pages.groups[group];
        (sure ? of.written : of.may) |= pages;
        if (sure) of.ever |= pages;
    });
}

bool NativeRenderer::ReplayCardWrote(VAddr page, bool or_may) {
    std::scoped_lock lock{g_card_pages.mutex};
    const auto it = g_card_pages.groups.find(page >> 21);
    if (it == g_card_pages.groups.end()) return false;
    const u64 at = page >> 12 & 511;
    return it->second.written.test(at) || (or_may && it->second.may.test(at));
}

void NativeRenderer::ReplayNoteGame(VAddr begin, VAddr end) noexcept {
    if (!NotesCard()) return;
    std::scoped_lock lock{g_card_pages.mutex};
    g_card_pages.ForEachGroup(begin, end, [](u64 group, const std::bitset<512>& pages) {
        if (const auto it = g_card_pages.groups.find(group); it != g_card_pages.groups.end()) it->second.written &= ~pages, it->second.may &= ~pages;
    });
}

/// What the card holds newer than the game's memory, as that memory would hold it on the console. The game's own is not touched.
int NativeRenderer::ReplayCardMemory(RytyReplay::MemorySink sink, void* context, u32& left_out) {
    constexpr u64 Room = 128_MB;
    std::unique_ptr<Native::Rhi::Buffer> buffer;
    u64 room = Room;
    for (; !buffer && room >= 32_MB; room /= 2) { // (beside the game there may be little)
        buffer = device->CreateBuffer({.size = room, .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageTransferSrc | Native::Rhi::BufferUsageTransferDst,
                                       .memory = Native::Rhi::MemoryKind::Readback, .name = "replay card memory"});
        if (buffer && !buffer->Mapped()) buffer.reset();
        if (buffer) break;
    }
    if (!buffer) return 1;

    // Buffers. A page both write (particles and their counters) is saved as the renderer has it once the CPU's words are taken in, by the
    // rule of any use of it: left to the game's memory, the card's words in it were lost, and the spray of a replay went its own way.
    std::vector<std::pair<VAddr, VAddr>> found;
    {
        std::scoped_lock lock{mutex};
        for (const auto& [begin, region] : regions) {
            if (region.buffer) found.emplace_back(region.begin, region.end);
        }
    }
    for (const auto& [begin, end] : found) {
        for (VAddr at = begin; at < end; at += room) {
            const u64 size = std::min<u64>(room, end - at);
            std::set<VAddr> stale;
            std::vector<u8> kinds((size + 4095) / 4096); ///< of each page
            {
                std::scoped_lock lock{mutex};
                const auto region = regions.find(begin);
                if (region == regions.end() || !region->second.buffer || region->second.end < at + size) {
                    ++left_out; // a thread of the game unmapped it
                    break;
                }
                Begin();
                GlobalBarrier();
                RefreshRegion(region->second, at, size);
                auto& s = Begin();
                GlobalBarrier();
                s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(region->second.buffer->NativeHandle())}, vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                                 vk::BufferCopy{.srcOffset = at - begin, .dstOffset = 0, .size = size});
                s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeHost);
                const auto note = [&](VAddr from, VAddr to) {
                    for (VAddr page = std::max<VAddr>(Common::AlignDown(from, 4096), Common::AlignDown(at, 4096)); page < std::min<VAddr>(to, at + size); page += 4096) {
                        stale.insert(page);
                    }
                };
                // Only what the card wrote: a region also has the game's own bytes as they once were.
                {
                    std::scoped_lock pages{g_card_pages.mutex};
                    for (u64 number = 0; number < kinds.size(); ++number) {
                        const u64 page = (at >> 12) + number;
                        const auto it = g_card_pages.groups.find(page >> 9);
                        if (it == g_card_pages.groups.end()) continue;
                        kinds[number] = (it->second.written | it->second.ever).test(page & 511) ? u8(RytyReplay::Written) : it->second.may.test(page & 511) ? u8(RytyReplay::MayWrite) : u8(0);
                    }
                }
                for (const VAddr page : region->second.dirty_pages) note(page, page + 4096);
                std::scoped_lock dirty{region_dirty_mutex};
                for (const auto& [from, to] : pending_region_writes) note(from, to);
            }
            r.scheduler.Finish();
            buffer->Invalidate();
            for (const VAddr page : stale) kinds[(page - at) / 4096] = 0;
            for (size_t first = 0; first < kinds.size();) {
                size_t behind = first + 1;
                while (behind < kinds.size() && kinds[behind] == kinds[first]) ++behind;
                if (kinds[first] != 0) {
                    const u64 offset = first * 4096;
                    sink(context, at + offset, buffer->Mapped() + offset, std::min<u64>(behind * 4096, size) - offset, kinds[first]);
                }
                first = behind;
            }
        }
    }

    // Pictures drawn or computed into.
    std::vector<Native::ImageEntry*> pictures;
    {
        std::scoped_lock lock{mutex};
        registry->ForEachImage([&](Native::ImageEntry& entry) {
            if (entry.image && !entry.reused.load() && !entry.from_cpu && entry.write_version.load() != 0) pictures.push_back(&entry);
        });
    }
    std::ranges::sort(pictures, {}, [](const Native::ImageEntry* entry) { return entry->write_version.load(); });
    struct Cut {
        VAddr address;
        u64 size, at;
    };
    std::vector<Cut> cuts;
    u64 used = 0;
    const auto flush = [&] {
        if (cuts.empty()) return;
        {
            std::scoped_lock lock{mutex};
            Begin().list->Barrier(Native::Rhi::ScopeTransfer | Native::Rhi::ScopeCompute, Native::Rhi::ScopeHost);
        }
        r.scheduler.Finish();
        buffer->Invalidate();
        for (const Cut& cut : cuts) sink(context, cut.address, buffer->Mapped() + cut.at, cut.size, RytyReplay::Drawn);
        cuts.clear();
        used = 0;
    };
    for (Native::ImageEntry* const entry : pictures) {
        const u64 size = entry->info.guest_size;
        if (entry->info.num_samples > 1 || size == 0 || size > room) {
            ++left_out;
            continue;
        }
        u64 at = Common::AlignUp(used, 64_KB);
        if (at + size > room) flush(), at = 0;
        std::scoped_lock lock{mutex};
        auto& s = Begin();
        GlobalBarrier();
        // A depth target does not say that a PS4 Pro game's memory has the Pro's layout, which the textures read there say. Written in
        // the other, a shadow map came back with its blocks changed about.
        if (auto& info = entry->info; info.props.is_depth && info.props.is_tiled && !info.alt_tile && Libraries::Kernel::sceKernelIsNeoMode()) {
            info.alt_tile = true;
            const bool prepared = registry->PrepareDownload(*entry, false) && registry->RecordDownload(*s.list, *entry, *buffer, at);
            info.alt_tile = false;
            if (!prepared) {
                ++left_out;
                continue;
            }
        } else if (!registry->PrepareDownload(*entry, false) || !registry->RecordDownload(*s.list, *entry, *buffer, at)) {
            ++left_out; // a layout the renderer cannot make
            continue;
        }
        used = at + size;
        cuts.push_back({entry->info.guest_address, size, at});
    }
    flush();
    return 0;
}

} // namespace Vulkan
