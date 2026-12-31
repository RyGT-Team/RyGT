// REFACTOR-SGT-308: Rasterizer's rendering, copies and memory, moved from vk_rasterizer.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


#ifdef RYTY_GPU
#endif

void Rasterizer::Resolve() {
    const auto& mrt0_hint = liverpool->DrawCbExtent(0);
    const auto& mrt1_hint = liverpool->DrawCbExtent(1);
    VideoCore::TextureCache::ImageDesc mrt0_desc{liverpool->DrawRegs().color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{liverpool->DrawRegs().color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));
    if (FrameDumpActive()) {
        FrameDumpEvent(fmt::format("resolve {:#x} {}x{} x{} -> {:#x} {}x{} x{}", // NAT-122
                                   mrt0_image.info.guest_address, mrt0_image.info.size.width,
                                   mrt0_image.info.size.height, mrt0_image.info.num_samples,
                                   mrt1_image.info.guest_address, mrt1_image.info.size.width,
                                   mrt1_image.info.size.height, mrt1_image.info.num_samples));
    }

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 liverpool->DrawRegs().color_buffers[0].Address(),
                                 liverpool->DrawRegs().color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    if (num_bytes == 0) {
        return;
    }
    native->FillBuffer(address, num_bytes, value, is_gds); // NAT-100
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    if (num_bytes == 0) {
        return;
    }
    native->CopyBuffer(dst, src, num_bytes, dst_gds, src_gds); // NAT-100
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    return native->ReadGds(gds_offset); // NAT-100
}

void Rasterizer::OnCpuStack(VAddr addr, u64 size) {
    native->OnCpuStack(addr, size);
}
bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks, u64 exact_write_size) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    native->OnCpuWrite(addr, size, exact_write_size); // NAT-105, NAT-109
    return true;
}

void Rasterizer::WaitForEarlyFences(VAddr page) {
    liverpool->WaitForEarlyFences(page);
}

void Rasterizer::WaitForGuard(VAddr page) {
    liverpool->WaitForGuard(page);
}

bool Rasterizer::CanWriteThrough(VAddr addr, u64 size) {
    return false; // NAT-105: writes to watched pages always reach OnCpuWrite
}

void Rasterizer::FinishWriteThrough(VAddr page, std::span<const u8> before, VAddr store,
                                    u64 store_size) {
    buffer_cache.FinishWriteThrough(page, before, store, store_size);
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
#ifdef RYTY_GPU
    // Ryty reports mappings only once libSceVideoOut and the rasterizer exist, so memory the game
    // mapped earlier is missing here, yet the page manager tracks it. A CPU write fault there was
    // declined, Ryty then unprotected the whole 16 KB view, and the caches kept stale copies
    // (exploded geometry, wrong glyphs). Committed guest memory counts as mapped.
    return boost::icl::contains(mapped_ranges, range) || memory->IsValidMapping(addr, size);
#else
    return boost::icl::contains(mapped_ranges, range);
#endif
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    if (size && Common::GuestMappingWritebackGate().ProtocolAvailable()) {
        tsharp_epoch.fetch_add(1, std::memory_order_release);
        native->OnNewMapping(addr, size);
        buffer_cache.InvalidateNewMapping(addr, size);
    }
    buffer_cache.NoteArenaMapping(addr, size);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

bool Rasterizer::IsMappedStart(VAddr address) {
    // FIX-046: only an address outside the guest address space is refused; that is what stops
    // page tracking (Protect: "out of bounds"). A first version also required the start to be in
    // a mapped area (FIX-027's test) and refused GT Sport's 105 MB GPU resource at 0x2900000000
    // (likely its shadow map; shadows broke in Lance's 22:18 run).
#ifdef RYTY_GPU
    // Ryty's IsValidMapping asks Windows whether the page is committed, which refused that same
    // resource: it is never CPU-mapped. Anything in Ryty's guest arena counts as guest address
    // space, as in shadGT; reads of its uncommitted parts give zeros.
    constexpr VAddr GuestArenaBase = 0x200000000;
    constexpr VAddr GuestArenaEnd = 0xFC00000000;
    if (address >= GuestArenaBase && address < GuestArenaEnd) {
        return true;
    }
#endif
    return memory->IsValidMapping(address);
}

void Rasterizer::OnNewMapping(VAddr addr, u64 size) {
    // FIX-GT7-077: Ryty reports an unmap before it unmaps. A texture still in use was uploaded again
    // in between, from views imported then: aliases of the old pages, which nothing dropped at the
    // map that followed. GT7 streams its track textures into partially resident memory and gives
    // the freed pages to other textures: the near asphalt showed their tiles (flat green, red or
    // blue road, 64 KB tiles of masks and normal maps) until those pages were unmapped again, often
    // a lap later. Views still there at a map are stale: the range is treated as unmapped first.
    // Without them, textures there are still uploaded again: uploaded while nothing was mapped,
    // they hold zeros, and memory mapped with its data already in it writes nothing they would
    // see. SHADGT_MAP_DROPS_COPIES=0: as before (stale views are still counted in the log; imports
    // that failed in the range are retried).
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_MAP_DROPS_COPIES");
        return !(env && env[0] == '0');
    }();
    if (size == 0) {
        return;
    }
    if (auto* direct = buffer_cache.GetDirectMemory(); direct && direct->ViewsOver(addr, size)) {
        static std::atomic<u32> stale{};
        if (const u32 n = ++stale; n <= 40 || n % 100 == 0) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-GT7-077: views of what was mapped before at {:#x}+{:#x} {} at its new "
                        "mapping ({} so far)",
                        addr, size, enabled ? "dropped" : "kept (SHADGT_MAP_DROPS_COPIES=0)", n);
        }
        if (enabled) {
            UnmapMemory(addr, size);
#ifdef RYTY_GPU
            // FIX-GT7-086: UnmapMemory marks the textures before direct->OnUnmap drops the views,
            // so an upload recorded in between read the old pages and took the mark. They are
            // marked again now that the views are gone.
            native->OnNewMapping(addr, size);
#endif
        }
        return;
    }
    if (!enabled) {
        return;
    }
#ifdef RYTY_GPU
    native->OnNewMapping(addr, size);
#endif
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    if (Common::GuestMappingWritebackGate().ProtocolAvailable()) buffer_cache.MarkMappingUnavailable(addr, size);
    Native::SlowCallTrace<5> trace{true, "guest-unmap",
        {"native-invalidate", "import-invalidate", "buffer-invalidate", "gpu-command-sync", "mapped-ranges"}};
    trace.Next(0, addr, size);
    tsharp_epoch.fetch_add(1, std::memory_order_release); // FIX-046
    g_guest_unmaps.fetch_add(1, std::memory_order_seq_cst); // FIX-GTS-361
    // PERF-SGT-534: any unmap (GT7 makes two a second in a race, up to nine) had all seen draws selected in full once more.
    static const bool any_counts = [] {
        const char* const v = std::getenv("SHADGT_SEEN_CODE_UNMAPS");
        return v && v[0] == '0';
    }();
    if (any_counts || g_code_pages.Touches(addr, size)) g_code_unmaps.fetch_add(1, std::memory_order_seq_cst);
#ifdef RYTY_GPU
    native->OnUnmap(addr, size); // NAT-100
#endif
    trace.Next(1);
    if (auto* direct = buffer_cache.GetDirectMemory()) {
        direct->OnUnmap(addr, size); // D1
    }
    trace.Next(2);
    buffer_cache.InvalidateMemory(addr, size);
    // FIX-026: the texture cache has no cache-wide lock since upstream #5219; freeing images here
    // on a game thread raced with the GPU thread freeing the same image ("Trying to unregister an
    // already unregistered image" when starting a race). Free them on the GPU thread and wait,
    // as CPU fault flushes already do. -DisablePerf 35 frees them here.
    static const bool unmap_on_gpu_thread = Common::PerfFeatureEnabled(35);
    const auto release_unmapped = [&] {
        Native::SlowCallTrace<2> inner{true, "guest-unmap-gpu-work", {"texture-invalidate", "arena-release"}};
        inner.Next(0, addr, size);
        texture_cache.UnmapMemory(addr, size);
        inner.Next(1);
        buffer_cache.ReleaseUnmappedArenaMemory(addr, size);
    };
    trace.Next(3);
    if (unmap_on_gpu_thread && !IsGpuThread()) {
        liverpool->SendCommand<true>(release_unmapped);
    } else {
        release_unmapped();
    }
    trace.Next(4);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

} // namespace Vulkan
