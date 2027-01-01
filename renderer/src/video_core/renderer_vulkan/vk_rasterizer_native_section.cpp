// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-SGT-516 (SHADGT_RECORDERS): several recorders record GT7's long passes together. The renderer's part.
//
// Draws of one pass write nothing but its targets. While they are recorded nothing that the recorders share changes, and
// what a draw writes for itself is each recorder's own (its view of the renderer). What a draw turns out to need first, a
// copy, an upload, a clear, goes into a list that runs before the whole section, the prologue: it is made of what was
// there before the section, so it is right for every draw of it, also for those recorded earlier.

#include <algorithm>
#include <memory>
#include <new>
#include <string>

#include <fmt/format.h>

#include "common/alignment.h"
#include "common/bindless_switch.h"
#include "common/logging/log.h"
#include "common/object_views.h"
#include "common/perf_monitor.h"
#include "common/recorders_switch.h"
#include "common/thread_waits.h"
#include "ryty_gpu/native/region_init_gaps.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/gpu_markers.h"
#include "video_core/renderer_vulkan/smooth_mirror.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {

namespace {
/// Immutable copy of a section's dynamic rendering attachments (always eLoad;
/// SectionRefusal rejects clears and smooth mirrors, MakeSections rejects VR). Captured by value
/// into OpenSection's replay control lambda so VkCommands can rotate secondary command lists
/// between sub-batches without touching renderer state.
struct SectionRenderPass {
    std::array<vk::RenderingAttachmentInfo, 8> colors{};
    vk::RenderingAttachmentInfo depth{};
    vk::RenderingAttachmentInfo stencil{};
    u32 width = 0, height = 0, num_layers = 0, num_color_attachments = 0;
    bool has_depth = false, has_stencil = false;

    static SectionRenderPass From(const RenderState& state) noexcept {
        SectionRenderPass out{};
        out.width = state.width;
        out.height = state.height;
        out.num_layers = state.num_layers;
        out.num_color_attachments = state.num_color_attachments;
        for (u32 i = 0; i < state.num_color_attachments; ++i) {
            const auto& cb = state.color_attachments[i];
            out.colors[i] = vk::RenderingAttachmentInfo{
                .imageView = cb.image_view,
                .imageLayout = cb.image_layout,
                .loadOp = vk::AttachmentLoadOp::eLoad,
                .storeOp = vk::AttachmentStoreOp::eStore,
            };
        }
        const auto& db = state.depth_stencil_attachment;
        const bool read_only_depth =
            db.image_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
            db.image_layout == vk::ImageLayout::eDepthReadOnlyOptimal;
        out.has_depth = db.has_depth;
        out.has_stencil = db.has_stencil;
        out.depth = vk::RenderingAttachmentInfo{
            .imageView = db.image_view,
            .imageLayout = db.image_layout,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = read_only_depth ? vk::AttachmentStoreOp::eNone : vk::AttachmentStoreOp::eStore,
        };
        out.stencil = vk::RenderingAttachmentInfo{
            .imageView = db.image_view,
            .imageLayout = db.image_layout,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = read_only_depth ? vk::AttachmentStoreOp::eNone : vk::AttachmentStoreOp::eStore,
        };
        return out;
    }

    void Begin(vk::CommandBuffer cmd) const noexcept {
        cmd.beginRendering(vk::RenderingInfo{
            .renderArea{.offset = {0, 0}, .extent = {width, height}},
            .layerCount = num_layers,
            .colorAttachmentCount = num_color_attachments,
            .pColorAttachments = colors.data(),
            .pDepthAttachment = has_depth ? &depth : nullptr,
            .pStencilAttachment = has_stencil ? &stencil : nullptr,
        });
    }
};

void* NewObject(size_t size) {
    if (Common::RecordersAsked() > 1) {
        if (void* const at = Common::ObjectViews::Make(size)) return at;
    }
    return ::operator new(size, std::align_val_t{64});
}
void DeleteObject(void* at) noexcept {
    if (Common::RecordersAsked() > 1 && Common::ObjectViews::Free(at)) return;
    ::operator delete(at, std::align_val_t{64});
}

/// Another view of `object`, with the bytes from `from` to `to` its own.
template <typename T>
T* OwnView(T* object, const std::byte& from, const std::byte& to) {
    constexpr size_t Page = Common::ObjectViews::Page;
    const auto at = [&](const std::byte& byte) { return size_t(&byte - reinterpret_cast<const std::byte*>(object)); };
    return static_cast<T*>(Common::ObjectViews::View(object, at(from) / Page * Page, (at(to) / Page + 1) * Page));
}
} // namespace

void* NativeRenderer::operator new(size_t size) {
    return NewObject(size);
}
void NativeRenderer::operator delete(void* at) noexcept {
    DeleteObject(at);
}
void* Rasterizer::operator new(size_t size) {
    return NewObject(size);
}
void Rasterizer::operator delete(void* at) noexcept {
    DeleteObject(at);
}

// The car's mirrors and the course maps are drawn with two samples. In a section the draws before it into the same pass have
// noted the picture already (it opens in the frame of its pass only), and no other recorder may change the table.
// (RecordDraw writes through what these two give it, so that it keeps its speed profile.)
[[gnu::noinline]] std::unordered_map<VAddr, u64>& NativeRenderer::HudDepthBook() noexcept {
    static thread_local std::unordered_map<VAddr, u64> nobody_reads;
    return Ctx().section ? nobody_reads : hud_depth_drawn;
}
// Every draw of a pass mostly writes with the same positions: then the line all recorders read is not written.
[[gnu::noinline]] SampleLocations::Pattern& NativeRenderer::LocationsToNote(const Native::ImageEntry& depth,
                                                                            const GraphicsPipeline* pipeline) noexcept {
    static thread_local SampleLocations::Pattern nobody_reads;
    return Ctx().section && depth.written_locations == r.SampleLocationPattern(pipeline) ? nobody_reads : depth.written_locations;
}

// Asked after the pages are watched again and the hash is taken: a write that comes later marks the texture itself.
[[gnu::noinline]] bool NativeRenderer::SectionBehindWrites(VAddr address, u64 size) {
    if (!Ctx().section) return false;
    if (cpu_writes_under_way.load(std::memory_order_acquire) != 0) return true;
    std::scoped_lock lock{region_dirty_mutex};
    return std::ranges::any_of(pending_region_writes, [&](const auto& write) { return write.first < address + size && address < write.second; });
}

bool NativeRenderer::SmoothsMirror() const noexcept {
    return SmoothMirror::Samples(r.instance) != 1;
}

const char* NativeRenderer::WhyNoSections() const {
    // PERF-SGT-606: allow AMD GPUs alongside NVIDIA; multi-recorder sections split across
    // secondary command lists and submissions to honor FIX-SGT-573's command batch limit.
    if (r.instance.GetVendorID() != 0x10DE && r.instance.GetVendorID() != 0x1002) {
        return "the card is neither NVIDIA's nor AMD's";
    }
    if (!r.scheduler.CommandThreadRing()) return "there is no Vulkan command thread";
    if (r.scheduler.LaneRing()) return "SHADGT_VR_LANE_RING";
    if (ParallelRecordingRequested()) return "SHADGT_PARALLEL_RECORDING";
    if (RetainedDrawsOn() || Native::KeepPixelOn()) return "kept draws";
    if (!OneDepthView()) return "SHADGT_ONE_DEPTH_VIEW=0";
    if (frame_copy) return "SHADGT_GT7_FRAME_COPY";
    if (const char* const env = std::getenv("SHADGT_UNMAP_HANDOFF"); env && env[0] == '1') return "SHADGT_UNMAP_HANDOFF";
    if (UiHires::Enabled()) return "SHADGT_UI_HIRES"; // sampling a display draws it anew
    if (binder) return "a binder thread";
    if (GpuMarkers::On() || Native::GpuCheckpoints::Requested()) return "GPU markers";
    if (GpuTimeOn()) return "SHADGT_DIAG_GPU_TIME";
    if (Native::OrderedTiming::Enabled()) return "SHADGT_ORDERED_TIMING";
    if (!Common::PerfFeatureEnabled(57)) return "a switched off PERF-045";
    return nullptr;
}

bool Rasterizer::MakeRecorderViews(u32 count) {
    std::array<Rasterizer*, MaxRecorders> views{this};
    ASSERT(count <= MaxRecorders);
    for (u32 k = 1; k < count; ++k) {
        auto* const view = OwnView(this, own_from, own_to);
        if (!view) return false;
        std::construct_at(&view->main_recorder_stages);
        std::construct_at(&view->main_ctx);
        view->ctx = &view->main_ctx;
        view->draw_counter = std::construct_at(&view->view_draws, 0);
        std::construct_at(&view->native);
        views[k] = view;
    }
    native->MakeRecorderViews({views.data(), count});
    return native->HasRecorderViews();
}

Rasterizer& Rasterizer::RecorderView(u32 recorder) {
    return native->ViewOf(recorder).Owner();
}

void NativeRenderer::LeaveThread() {
    Scheduler::SetThreadRing(nullptr);
}

void NativeRenderer::MakeRecorderViews(std::span<Rasterizer* const> rasterizers) {
    const size_t reference = size_t(&own_from - reinterpret_cast<std::byte*>(this)) + 8;
    ASSERT_MSG(*reinterpret_cast<Rasterizer**>(reinterpret_cast<std::byte*>(this) + reference) == rasterizers[0],
               "PERF-SGT-516: `r` is not the first in the window");
    section_book = std::make_unique<SectionBook>();
    section_book->begun = std::make_unique<SectionBook::Begun>();
    std::array<NativeRenderer*, MaxRecorders> made{this};
    for (u32 k = 1; k < rasterizers.size(); ++k) {
        auto* const v = OwnView(this, own_from, own_to);
        if (!v) return; // (the ones made go with the object)
        *reinterpret_cast<Rasterizer**>(reinterpret_cast<std::byte*>(v) + reference) = rasterizers[k];
        std::construct_at(&v->temporal);
        std::construct_at(&v->mirror_candidates);
        std::construct_at(&v->pending_mirrors);
        std::construct_at(&v->dynamic_granules);
        std::construct_at(&v->repeated);
        std::construct_at(&v->async_ranges);
        std::construct_at(&v->async_uses);
        std::construct_at(&v->mutex);
        std::construct_at(&v->main_record_context);
        std::construct_at(&v->retired_pipeline_owners);
        std::construct_at(&v->stats);
        std::construct_at(&v->section_part);
        std::construct_at(&v->report_poll, ~0u);
        std::ignore = v->report_poll.Due(); // (the first time it says yes)
        v->main_record_context.stream_now = &v->main_record_context.section_stream;
        rasterizers[k]->native.reset(v); // let go again in DropRecorderViews
        made[k] = v;
    }
    for (u32 k = 0; k < rasterizers.size(); ++k) {
        section_book->rings.push_back(std::make_unique<CommandRing>(CommandRing::Publication::AtJobEnd, size_t{512} << 10));
        made[k]->section_part.book = section_book.get();
    }
    recorder_views = made;
    recorder_count = u32(rasterizers.size());
}

/// The card is idle and the helpers have ended.
void NativeRenderer::DropRecorderViews() {
    if (recorder_count == 1) return;
    r.scheduler.SyncCommandThread(); // it reads the rings
    for (u32 k = 1; k < recorder_count; ++k) {
        NativeRenderer& v = *recorder_views[k];
        v.retired_pipeline_owners.ClearAfterGpuIdle();
        std::ignore = v.r.native.release();
        std::destroy_at(&v.section_part);
        std::destroy_at(&v.stats);
        std::destroy_at(&v.retired_pipeline_owners);
        std::destroy_at(&v.main_record_context);
        std::destroy_at(&v.async_uses);
        std::destroy_at(&v.async_ranges);
        std::destroy_at(&v.repeated);
        std::destroy_at(&v.dynamic_granules);
        std::destroy_at(&v.pending_mirrors);
        std::destroy_at(&v.mirror_candidates);
        std::destroy_at(&v.temporal);
        recorder_views[k] = nullptr;
    }
    recorder_count = 1;
    section_part.lent.reset();
    section_book.reset();
}

static constexpr std::array<const char*, 13> RefusalNames{
    "", "a lane", "no kept pass", "a clear", "feedback", "writes under way", "a display or HUD target",
    "an occlusion query", "a watch", "moved at the start", "a level", "", "the picture DLSS gets"};

u32 NativeRenderer::SectionRefusal() const {
    const RecordContext& c = Ctx();
    const Stream& s = c.StreamNow();
    const auto& kept = s.kept_pass;
    const TargetsMemo& m = c.targets_memo;
    const auto* const versions = r.liverpool->DrawRegVersions();
    if (in_async || c.side.open) return 1;
    if (!s.list || s.wrapped_list || s.cmd.Ring() != r.scheduler.CommandThreadRing() || s.hud || !s.rendering || !versions ||
        kept.registers == 0 || kept.registers != versions->at[AmdGpu::RegVersions::Targets] || kept.frame != frame ||
        kept.list != s.serial || kept.pass != s.pass_serial || kept.written != image_epoch || !m.valid || kept.memo != m.serial ||
        m.generation != registry->Generation() + unmap_generation.load(std::memory_order_relaxed)) {
        return 2;
    }
    const auto& db = s.render.depth_stencil_attachment;
    bool clears = db.depth_clear || db.stencil_clear;
    for (u32 i = 0; i < s.render.num_color_attachments; ++i) clears |= bool(s.render.color_attachments[i].is_clear);
    if (clears || s.render.smooth) return 3;
    if (s.fb_open || s.fb_held || !s.lds_readers.empty()) return 4;
    if (s.open_writeback || s.buffers_written || writebacks_due || !writebacks.empty() || region_being_made.second != 0) return 5;
    for (const auto* color : kept.colors) {
        if (!color) continue;
        const auto& info = color->info;
        if ((IsDisplayAddress(info.guest_address) && !PlainDisplay()) || info.guest_address == pause_blur_address) return 6;
    }
    if (!OcclusionIdle()) return 7;
    if (temporal.pending_out || temporal.swapped_out || temporal.hud_batch_open) return 12; // draws into two pictures
    if (one_off_observer && one_off_observer->HasWatches()) return 8;
    return 0;
}

bool NativeRenderer::OpenSection(const SectionReplay& replay) {
    mutex.lock(); // for all recorders, until CloseSection: the game's threads and what they unmap wait
    // Lists of the second queue may still write (it is asked whether they are done; an open one refuses the section). What a draw
    // copies from there waits for them with the whole submission: RefreshHeldRegion, and the other copies in the prologue.
    if (!second.writes.Empty()) SideDone(second.last);
    if (const u32 why = SectionRefusal(); why != 0) {
        ++sections_refused[why];
        mutex.unlock();
        return false;
    }
    RecordContext& c = Ctx();
    Stream& s = c.stream;
    const RenderState state = s.render;
    const Stream::KeptPass kept = s.kept_pass;
    // Everything the first draws would do on their way, while nobody else looks. New pictures and what waits for its upload
    // still go into the list of the pass so far: the prologue, which may use them, runs before the section's own list.
    EndRendering();
    std::ignore = DepthStandIn(false, true);
    std::ignore = DepthStandIn(true, true);
    PrepareImages();
    SectionBook& book = *section_book;
    Splice(); // the pass so far (accumulates s.commands into unsent_commands)
    // PERF-SGT-606: plan chunk-to-submission splitting against FIX-SGT-573 / FEAT-SGT-544's limit.
    // Flush prior unsent work first when not even one full chunk of 16 draws fits alongside it.
    const SectionBatchPlan plan =
        SectionBatchPlan::Make(BatchCommands(), 16u, 32u, UnsentInCurrentTick());
    if (plan.flush_before) {
        r.scheduler.Flush();
    }
    DropDuePerFrameRegions();
    SortRegionWrites(); // the CPU's writes up to here; later ones wait for the end
    Begin(); // batch 0's list, with a full barrier, and the mirrors that wait
    if (s.buffers_written) GlobalBarrier(); // the copies into those mirrors: the section's draws do not ask
    if (image_epoch != kept.written || Ctx().targets_memo.generation !=
                                           registry->Generation() + unmap_generation.load(std::memory_order_relaxed)) {
        ++sections_refused[9]; // the next draw finds its targets anew
        mutex.unlock();
        return false;
    }
    BeginRendering(state);
    s.kept_pass = kept;
    s.kept_pass.list = s.serial;
    s.kept_pass.pass = s.pass_serial;
    book.drawn.clear();
    const auto drawn = [&](const Native::ImageEntry* entry) {
        if (!entry) return;
        s.written.Add(entry, false);
        s.attach_dirty.Add(entry, false);
        book.drawn.push_back(entry);
    };
    for (const auto* color : kept.colors) drawn(color);
    drawn(kept.depth);
    book.stream = &s;
    book.state = s.render;
    book.tick = r.scheduler.CurrentTick();
    book.plan = plan;
    book.sub_list_count = plan.MaxBatches();
    ASSERT_MSG(book.sub_list_count <= book.sub_lists.size(), "PERF-SGT-606: too many section sub-lists");
    // PERF-SGT-606: publish the section's worst-case final submission tick before helpers record,
    // so BindlessHeap table windows, slots, ahead arenas, and RHI retirements outlive every sub-batch.
    section_retire_tick.store(book.tick + book.sub_list_count - 1, std::memory_order_release);
    book.sub_lists[0] = s.list;
    CommandRing* const main_ring = r.scheduler.CommandThreadRing();
    for (u32 b = 1; b < book.sub_list_count; ++b) {
        auto* const extra = device->AcquireDeferredCommandList(main_ring);
        ASSERT_MSG(extra, "PERF-SGT-606: no deferred list for section batch");
        book.sub_lists[b] = extra;
    }
    book.section = replay.section;
    book.wait_before = replay.wait_before;
    SectionBook::Begun& begun = *book.begun;
    begun.targets_memo = c.targets_memo;
    begun.image_epoch = image_epoch;
    begun.async_ranges = async_ranges;
    begun.async_lowest = async_lowest;
    begun.async_highest = async_highest;
    begun.async_blocks = async_blocks;
    r.scheduler.PausePendingOperations();
    CommandRing::PublishThread(); // what this thread still holds of the main ring, before it goes over to its own
    const auto sub_lists_copy = book.sub_lists;
    const SectionRenderPass pass_info = SectionRenderPass::From(book.state);
    main_ring->RecordControl([replay, book_ptr = &book, plan, lists = sub_lists_copy,
                              pass_info](Scheduler& scheduler) {
        const auto set_active = [&](u32 batch) {
            book_ptr->active_cmd =
                *reinterpret_cast<const vk::CommandBuffer*>(lists[batch]->NativeHandleSlot());
        };
        set_active(0);
        u32 current_batch = 0;
        u64 ticks = 0;
        for (u32 number = 0;; ++number) {
            CommandRing* ring = nullptr;
            u64 from = 0, to = 0;
            const u64 since = Common::WaitClock();
            const bool more = replay.wait_chunk(replay.section, number, ring, from, to);
            ticks += Common::WaitClock() - since;
            if (!more) break;
            const u32 batch = plan.BatchOfChunk(number);
            if (batch != current_batch) {
                ASSERT_MSG(batch == current_batch + 1 && batch < plan.MaxBatches(),
                           "PERF-SGT-606: out-of-order section batch transition");
                book_ptr->active_cmd.endRendering();
                book_ptr->active_cmd.end();
                lists[batch]->BeginReplayed();
                set_active(batch);
                const vk::MemoryBarrier2 barrier{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .dstAccessMask =
                        vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                };
                book_ptr->active_cmd.pipelineBarrier2(vk::DependencyInfo{
                    .memoryBarrierCount = 1,
                    .pMemoryBarriers = &barrier,
                });
                pass_info.Begin(book_ptr->active_cmd);
                current_batch = batch;
            }
            scheduler.ReplayFrom(*ring, from, to);
        }
        // End the final open sub-list cleanly here so CloseSection can execute each sub-list in
        // order across submissions without touching active_cmd.
        book_ptr->active_cmd.endRendering();
        book_ptr->active_cmd.end();
        Common::AddWait(Common::thread_waits.commands_chunk, ticks);
        replay.replayed(replay.section); // not looked at again here
    });
    ++sections_opened;
#ifdef RYGT_REPLAY
    ++sections_ever;
#endif
    return true;
}

void NativeRenderer::JoinSection() {
    NativeRenderer& main = *recorder_views[0];
    SectionPart& part = section_part;
    SectionBook& book = *part.book;
    const Stream& from = *book.stream;
    RecordContext& c = Ctx();
    Stream& s = c.section_stream;
    if (this == &main) {
        c.stream_before = std::exchange(c.stream_now, &s);
    } else {
        const SectionBook::Begun& begun = *book.begun;
        c.targets_memo = begun.targets_memo;
        image_epoch = begun.image_epoch;
        async_ranges = begun.async_ranges;
        async_lowest = begun.async_lowest;
        async_highest = begun.async_highest;
        async_blocks = begun.async_blocks;
        if (c.section_frame != frame) {
            c.section_frame = frame;
            BufferOrderFrame();
            VertexRecordsFrame();
            if (c.buffer_areas) c.buffer_areas->counts = {}, c.buffer_areas->copies_checked = u32(frame);
        }
    }
    if (s.serial != from.serial) { // another list: what was uploaded for the last one may be given back
        UploadMemoFor(this).Clear();
        if (c.snapshot_upload_memo) c.snapshot_upload_memo->Clear();
        for (auto& upload : s.flat_uploads) {
            upload.bytes.clear();
            upload.binding = {};
        }
        s.gathers.clear();
        s.gather_max = 0;
        s.gather_bytes = 0;
    }
    CommandRing* const ring = book.rings[t_recorder_slot].get();
    // PERF-SGT-606: route every recorder's chunk commands through book.active_cmd so VkCommands
    // can rotate secondary command lists at batch boundaries.
    const auto* const active_slot = reinterpret_cast<const u64*>(&book.active_cmd);
    part.lent = device->LendCommandList(from.list, ring, active_slot);
    ASSERT_MSG(part.lent, "PERF-SGT-516: the section's list has no ring");
    part.last = ~0u - 1;
    s.serial = from.serial;
    s.upload_incarnation = from.upload_incarnation;
    s.list = part.lent.get();
    s.cmd = CmdBuf{ring, &book.active_cmd};
    s.hud = false;
    s.rendering = true;
    s.render = book.state;
    s.pass_serial = from.pass_serial;
    s.kept_pass = from.kept_pass;
    s.buffers_written = false;
    s.fb_open = false;
    s.fb_held = false;
    s.written.epoch = s.attach_dirty.epoch = s.read.epoch = 0; // noted in its own lists: the pictures are not marked
    s.fills.mark = ~u64{0};
    level_rule = 1u << 16;
    section_end = ~VAddr{0};
    c.section = &part;
    Scheduler::SetThreadRing(ring);
}

void NativeRenderer::BeginChunk(u32 number) {
    SectionPart& part = section_part;
    Stream& s = Ctx().stream;
    if (number != part.last + 1 || part.book->plan.IsBatchStart(number)) { // else its own commands stand right before in the same list
        s.dynamic.Invalidate();
        s.pipelines.Invalidate();
        s.so_known = false;
        s.vertex_state_known = false;
        s.index_buffer = vk::Buffer{}; // (a draw without indices would use up the flag, and the next one trust these)
        s.vertex_buffers.clear();
        ForgetBindings(s);
        s.bind->binding_commands.Invalidate(); // the heap's set, too
    }
    Ctx().last_draw.plain = false;
    s.read.Clear();
    s.written.Clear(); // a chunk begins in the pass, with its targets drawn
    s.attach_dirty.Clear();
    const auto drawn = [&](const Native::ImageEntry* entry) {
        if (!entry) return;
        s.written.Put(entry);
        s.attach_dirty.Put(entry);
    };
    for (const auto* color : part.book->stream->kept_pass.colors) drawn(color);
    drawn(part.book->stream->kept_pass.depth);
    part.target_bits = s.written.maybe; // PERF-SGT-578
    s.commands = 0; // at most a chunk's draws: ChunkFlushCheck has nothing to say
    s.full_barrier_mark = ~u64{0};
    part.chunk = number;
    part.from = s.cmd.Ring()->Recorded();
}

void NativeRenderer::SectionDraw() {
    // The targets are the pass's (the command thread compared them): this recorder's number for them.
    Ctx().stream.kept_pass.registers = r.liverpool->DrawRegVersions()->at[AmdGpu::RegVersions::Targets];
}

void NativeRenderer::SectionLetGo() {
    section_part.alone = false;
    if (section_part.hold.owns_lock()) section_part.hold.unlock();
}

NativeRenderer::ChunkRange NativeRenderer::EndChunk() {
    SectionPart& part = section_part;
    Stream& s = Ctx().stream;
    // A chunk ends as it began, in the section's pass: the ones behind it may be recorded already.
    if (s.fb_open) EndRendering();
    ReleaseFeedbackHold(s);
    if (!s.rendering || !(s.render == part.book->state) || !s.lds_readers.empty()) [[unlikely]] {
        EndRendering();
        GlobalBarrier();
        BeginRendering(part.book->state);
        ++part.reopened;
    }
    s.pass_serial = part.book->stream->pass_serial;
    s.kept_pass = part.book->stream->kept_pass;
    part.last = part.chunk;
    CommandRing* const ring = s.cmd.Ring();
    return {ring, part.from, ring->FinishPart()};
}

void NativeRenderer::CloseSection(u32 draws, u32 helpers, std::span<const u32> chunk_draws) {
    SectionBook& book = *section_book;
    RecordContext& c = Ctx();
    ASSERT_MSG(r.scheduler.CurrentTick() == book.tick, "PERF-SGT-516: a submission inside a section");
    Scheduler::SetThreadRing(nullptr);
    if (c.section) c.stream_now = c.stream_before;
    Stream& s = c.stream;
    boost::container::small_vector<SectionPart*, MaxRecorders> parts;
    boost::container::small_vector<NativeRenderer*, MaxRecorders> joined_views;
    const auto take = [](auto& to, auto& list) {
        to.insert(to.end(), std::make_move_iterator(list.begin()), std::make_move_iterator(list.end()));
        list.clear();
    };
    for (u32 k = 0; k < recorder_count; ++k) {
        NativeRenderer& v = *recorder_views[k];
        if (!v.main_record_context.section) continue; // it came too late
        v.main_record_context.section = nullptr;
        v.level_rule = 0;
        v.section_end = 0;
        parts.push_back(&v.section_part);
        joined_views.push_back(&v);
        Stream& from = v.main_record_context.section_stream;
        take(s.keep, from.keep);
        take(s.pooled_snapshots, from.pooled_snapshots);
        take(s.imported_view_leases, from.imported_view_leases);
        take(s.writeback_plan_leases, from.writeback_plan_leases);
        take(s.remembered_fill_receipts, from.remembered_fill_receipts);
        from.gathers.clear();
        from.kept_pass.registers = 0;
        from.list = nullptr;
        from.cmd = CmdBuf{};
        from.rendering = false;
        v.section_part.lent.reset();
    }
    // Before any write of the CPU is filed: these uses came before it.
    for (SectionPart* const part : parts) {
        for (const auto& [region, address, size] : part->held_wishes) {
            Native::TakePageDownloadRanges(region->held_downloads, Common::AlignDown(std::max(address, region->begin), 4096),
                                           Common::AlignUp(std::min(region->end, address + size), 4096), [](VAddr, VAddr) {});
        }
        part->held_wishes.clear();
        for (const auto& [address, size] : part->end_wishes) NotePerFrameRange(address, size);
        part->end_wishes.clear();
    }

    // PERF-SGT-606: determine exact per-batch draw counts so every submission stays <= BatchCommands().
    std::array<u32, 32> fallback_chunks{};
    if (chunk_draws.empty() && draws != 0) {
        u32 left = draws;
        u32 count = 0;
        while (left != 0 && count < fallback_chunks.size()) {
            const u32 n = std::min(left, book.plan.chunk_draws);
            fallback_chunks[count++] = n;
            left -= n;
        }
        chunk_draws = {fallback_chunks.data(), count};
    }
    std::array<u32, 32> batch_draws{};
    const u32 used_batches = book.plan.SumBatchDraws(chunk_draws, batch_draws);
    ASSERT_MSG(used_batches >= 1 && used_batches <= book.sub_list_count,
               "PERF-SGT-606: section sub-batch count out of bounds");

    // Record the prologue into primary first (before sub_lists[0]), keeping all prologue resources
    // alive until final_tick so later sub-batches reading prologue copies/uploads never see UAF.
    Native::Rhi::CommandList* prologue_list = nullptr;
    if (book.prologue.list) {
        ++sections_with_prologue;
        ++image_epoch; // pictures were brought up to date: they must be told of the next writes again
        Stream& p = book.prologue;
        if (p.fb_open) {
            Stream* const own = std::exchange(c.stream_now, &p);
            EndRendering();
            c.stream_now = own;
        }
        ReleaseFeedbackHold(p);
        if (p.rendering) {
            p.cmd.endRendering();
            p.rendering = false;
        }
        p.list->End();
        SplicePrologue(p);
        r.scheduler.EndRendering();
        r.scheduler.CommandBuffer().executeCommands(p.cmd);
        prologue_list = p.list;
        take(s.keep, p.keep);
        take(s.pooled_snapshots, p.pooled_snapshots);
        take(s.imported_view_leases, p.imported_view_leases);
        take(s.writeback_plan_leases, p.writeback_plan_leases);
        take(s.remembered_fill_receipts, p.remembered_fill_receipts);
        p.gathers.clear();
        p.gather_max = 0;
        p.gather_bytes = 0;
        p.list = nullptr;
        p.cmd = CmdBuf{};
        p.commands = 0;
        ++p.serial;
        ForgetBindings(p);
    }

    // Sub-lists were already ended by OpenSection's replay control lambda. Detach s.list before
    // any intermediate Flush() so on_submit's Splice() is a no-op while we submit sub-batches.
    s.upload_incarnation =
        s.upload_incarnation && s.upload_incarnation != UINT64_MAX ? s.upload_incarnation + 1 : 0;
    s.list = nullptr;
    s.cmd = CmdBuf{};
    s.rendering = false;
    s.commands = 0;
    r.scheduler.EndRendering();

    const u32 prior_in_tick = UnsentInCurrentTick();
    for (u32 b = 0; b < used_batches; ++b) {
        r.scheduler.CommandBuffer().executeCommands(StreamCmdOf(*book.sub_lists[b]));
        const u32 batch_total = (b == 0 ? prior_in_tick : 0u) + batch_draws[b];
        unsent_tick = r.scheduler.CurrentTick();
        unsent_commands = batch_total;
        if (b + 1 < used_batches) {
            auditing_section_submit = true;
            r.scheduler.Flush();
            auditing_section_submit = false;
        }
    }

    // Retire every section and prologue resource at final_tick (the last sub-batch's submission)
    // so nothing freed early can be read by a later sub-batch of the same section.
    const u64 final_tick = r.scheduler.CurrentTick();
    section_retire_tick.store(0, std::memory_order_release);
    if (gds_ticks[0] > final_tick) {
        gds_ticks[0] = final_tick;
    }
    for (const Native::ImageEntry* const entry : book.drawn) {
        if (entry) {
            const_cast<Native::ImageEntry*>(entry)->written_tick.store(
                final_tick, std::memory_order_relaxed);
        }
    }
    const u64 known_gpu_tick = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    late_bound_done.insert(late_bound_done.end(), late_bound_prepared.begin(),
                           late_bound_prepared.end());
    late_bound_prepared.clear();
    QueueCpuWritebacks(final_tick);
    GpuTimeCollect();
    SpliceHudStream(final_tick);
    if (!s.remembered_fill_receipts.empty()) {
        Native::EnqueueRetainedReceipts(s.remembered_fill_receipts, [&](auto receipts) {
            r.scheduler.DeferPriorityOperationAt(final_tick, [receipts = std::move(receipts)] {
                for (const auto& receipt : receipts) receipt->Complete();
            });
        });
    }
    if (prologue_list) {
        device->MarkExecuted(prologue_list, {timeline.get(), final_tick});
    }
    for (u32 b = 0; b < used_batches; ++b) {
        device->MarkExecuted(book.sub_lists[b], {timeline.get(), final_tick});
    }
    for (u32 b = used_batches; b < book.sub_list_count; ++b) {
        device->ReleaseUnsubmitted(book.sub_lists[b]);
    }
    book.sub_list_count = 0;
    SealTemporalPictures(final_tick);
    CollectTemporalPictures(known_gpu_tick);
    retired_pipeline_owners.Retire(final_tick);
    retired_pipeline_owners.Collect(known_gpu_tick, [&](auto owners) {
        r.pipeline_cache.ReleaseCompletedPipelineOwners(std::move(owners));
    });
    retired_writeback_plans.Retire(s.writeback_plan_leases, final_tick);
    retired_writeback_plans.Collect(known_gpu_tick);
    if (auto* direct = r.buffer_cache.GetDirectMemory()) {
        direct->RetireLeasesAfterSplice(s.imported_view_leases, final_tick);
        direct->ReleaseHeldAfterSplice(final_tick);
    }
    {
        std::scoped_lock chunk_lock{chunk_mutex};
        RetireUploadChunks(s.chunks, retiring_chunks, s.chunk_used, final_tick, ChunkSize());
        if (prologue_list) {
            RetireUploadChunks(book.prologue.chunks, retiring_chunks, book.prologue.chunk_used,
                               final_tick, ChunkSize());
        }
        for (NativeRenderer* const vp : joined_views) {
            Stream& from = vp->main_record_context.section_stream;
            RetireUploadChunks(from.chunks, retiring_chunks, from.chunk_used, final_tick, ChunkSize());
        }
    }
    UploadMemoFor(this).Clear();
    if (Ctx().snapshot_upload_memo) Ctx().snapshot_upload_memo->Clear();
    for (auto& upload : s.flat_uploads) {
        upload.bytes.clear();
        upload.binding = {};
    }
    LeaveBindPart(s, final_tick);
    if (prologue_list) {
        LeaveBindPart(book.prologue, final_tick);
    }
    for (auto& snapshot : s.pooled_snapshots) {
        if (!snapshot_pool.Retire(snapshot, final_tick)) s.keep.push_back(std::move(snapshot));
    }
    s.pooled_snapshots.clear();
    s.keep.clear();
    s.gathers.clear();
    s.gather_max = 0;
    s.gather_bytes = 0;
    device->Collect();
    ++s.serial;
    ForgetBindings(s);

    for (auto& ar : async_ranges) {
        if (ar.used == book.tick) ar.used = final_tick;
    }
    for (NativeRenderer* const vp : joined_views) {
        if (vp == this) continue;
        vp->retired_pipeline_owners.Retire(final_tick);
        vp->retired_pipeline_owners.Collect(known_gpu_tick, [&](auto owners) {
            r.pipeline_cache.ReleaseCompletedPipelineOwners(std::move(owners));
        });
        for (size_t i = 0; i < std::min(async_ranges.size(), vp->async_ranges.size()); ++i) {
            if (vp->async_ranges[i].used == book.tick) async_ranges[i].used = final_tick;
            async_ranges[i].shared |= vp->async_ranges[i].shared;
        }
    }

    // FIX-SGT-561: MakeRegion makes a region anew even for a range it covers already, and the old one stays until the flush: wish by wish
    // that filled a card of 8 GB. So once for all wishes that meet, and only for what no region covers.
    std::vector<std::pair<VAddr, VAddr>> region_wishes;
    for (SectionPart* const part : parts) {
        for (const auto& [address, size] : part->region_wishes) {
            if (size == 0 || address + size < address) continue;
            const VAddr begin = Common::AlignDown(address, 4096);
            const VAddr end = Common::AlignUp(address + size, 4096);
            if (end <= begin) continue;
            region_wishes.emplace_back(begin, end);
        }
        part->region_wishes.clear();
    }
    Native::CoalesceRegionWishes(region_wishes, 1_GB);
    boost::container::small_vector<const Region*, 4> failed_regions;
    for (const auto& [from, to] : region_wishes) {
        if (const Region* const cur = RegionOver(from, to - from)) {
            if (cur->begin <= from && cur->end >= to) continue;
            if (std::ranges::find(failed_regions, cur) != failed_regions.end()) continue;
        }
        if (!MakeRegion(from, to - from, false)) {
            if (const Region* const cur = RegionOver(from, to - from)) {
                failed_regions.push_back(cur);
            }
        }
    }
    for (SectionPart* const part : parts) {
        for (const auto& [address, size] : part->mirror_wishes) std::ignore = MirrorBuffer(address, size);
        part->mirror_wishes.clear();
    }
    registry->UploadBehindAgain();
    c.last_draw.plain = false;
    ++s.resource_recording_serial;
    r.scheduler.ResumePendingOperations();
    auto& counted = Common::GetWorkCounters().draws; // as Rasterizer::Draw does
    counted.store(counted.load(std::memory_order_relaxed) + helpers, std::memory_order_relaxed);
    // PERF-SGT-606: flush the final sub-batch using the active FIX-SGT-573 / FEAT-SGT-544 batch
    // limit (64 on AMD, 512 elsewhere) instead of hardcoded 512/128 thresholds.
    const u32 limit = BatchCommands();
    const u32 feed_min = std::min(128u, limit);
    const u32 remaining = UnsentInCurrentTick();
    if (remaining >= limit ||
        (remaining >= feed_min && final_tick > 1 && r.scheduler.IsOwnDone(final_tick - 1))) {
        auditing_section_submit = true;
        r.scheduler.Flush();
        auditing_section_submit = false;
    }
    mutex.unlock();
}

std::string NativeRenderer::SectionReport(double pictures) {
    static constexpr std::array<const char*, size_t(SectionCause::Count)> names{
        "mirror", "region", "over a region", "gather", "upload", "rewrite", "twin", "sources", "targets", "noted", "no pipeline"};
    std::array<u32, size_t(SectionCause::Count)> entries{}, alones{}, looked{};
    u32 reopened = 0;
    for (u32 k = 0; k < recorder_count; ++k) { // (between two sections: only this thread is here)
        SectionPart& part = recorder_views[k]->section_part;
        for (size_t i = 0; i < entries.size(); ++i) {
            entries[i] += std::exchange(part.entries[i], 0u);
            alones[i] += std::exchange(part.alones[i], 0u);
            looked[i] += std::exchange(part.looked[i], 0u);
        }
        reopened += std::exchange(part.reopened, 0u);
    }
    std::string text = fmt::format("opened {:.1f}, with a prologue {:.1f}; prologue entries", std::exchange(sections_opened, 0) / pictures,
                                   std::exchange(sections_with_prologue, 0) / pictures);
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i]) text += fmt::format(" {} {:.2f}", names[i], entries[i] / pictures);
    }
    text += "; draws that waited for the ones before or held the lock";
    for (size_t i = 0; i < alones.size(); ++i) {
        if (alones[i]) text += fmt::format(" {} {:.2f}", names[i], alones[i] / pictures);
    }
    text += "; took the lock for nothing";
    for (size_t i = 0; i < looked.size(); ++i) {
        if (looked[i]) text += fmt::format(" {} {:.2f}", names[i], looked[i] / pictures);
    }
    text += fmt::format("; passes opened again {:.2f}; not shared because of", reopened / pictures);
    for (size_t i = 1; i < sections_refused.size(); ++i) {
        if (const u64 count = std::exchange(sections_refused[i], 0)) text += fmt::format(" {} {:.2f},", RefusalNames[i], count / pictures);
    }
    return text;
}

/// While it lives this recorder has the book. After Switch what is recorded goes into the prologue.
class NativeRenderer::PrologueEntry {
public:
    explicit PrologueEntry(NativeRenderer& n_) : n{n_}, part{n_.section_part} {
        if (!part.hold.owns_lock()) {
            part.hold = std::unique_lock{part.book->lock};
            mine = true;
        }
        was = std::exchange(part.inside, true);
    }
    void Switch(SectionCause why) {
        RecordContext& c = n.Ctx();
        own = std::exchange(c.stream_now, &part.book->prologue);
        epoch = n.image_epoch;
        from = part.book->prologue_ring.Recorded();
        cause = why;
    }
    void Back() {
        if (!own) return;
        n.Ctx().stream_now = std::exchange(own, nullptr);
        n.image_epoch = epoch; // no target of the section was written: its pass is still kept
        const bool any = part.book->prologue_ring.Recorded() != from;
        ++(any ? part.entries : part.looked)[size_t(cause)];
    }
    ~PrologueEntry() {
        Back();
        part.inside = was;
        if (mine) part.hold.unlock();
    }
    PrologueEntry(const PrologueEntry&) = delete;
    PrologueEntry& operator=(const PrologueEntry&) = delete;

private:
    NativeRenderer& n;
    SectionPart& part;
    Stream* own = nullptr;
    u64 epoch = 0, from = 0;
    SectionCause cause{};
    bool mine = false, was = false;
};

NativeRenderer::Stream& NativeRenderer::BeginAside() {
    return Ctx().section ? SectionBegin() : BeginAsync();
}

NativeRenderer::Stream& NativeRenderer::SectionBegin() {
    Stream& s = Ctx().stream;
    if (s.list) return s;
    SectionBook& book = *section_part.book;
    ASSERT_MSG(&s == &book.prologue, "PERF-SGT-516: a list begun inside a section");
    // (The pool of deferred lists has no lock: inside a section only who has the book's comes here.)
    s.list = device->AcquireDeferredCommandList(&book.prologue_ring);
    ASSERT_MSG(s.list, "PERF-SGT-516: no list for the prologue");
    book.prologue_from = book.prologue_ring.Recorded();
    s.list->Begin();
    s.cmd = CmdBuf{&book.prologue_ring, reinterpret_cast<const vk::CommandBuffer*>(s.list->NativeHandleSlot())};
    s.written.Clear();
    s.attach_dirty.Clear();
    s.read.Clear();
    s.written.epoch = s.attach_dirty.epoch = s.read.epoch = 0; // it looks in its own lists and marks no picture
    s.buffers_written = false;
    s.rendering = false;
    s.dynamic.Invalidate();
    s.pipelines.Invalidate();
    s.vertex_state_known = false;
    s.commands = 0;
    s.run_program = 0;
    s.run_queue = ~0u;
    s.run_texels.Clear();
    ++s.serial;
    ForgetBindings(s);
    s.full_barrier_mark = ~u64{0};
    s.fills.mark = ~u64{0};
    GlobalBarrier(); // after all that was recorded before the section
    return s;
}

/// What the draw needs is made of what the section itself draws: it goes on in its own list, at its place, once the chunks
/// before its own are recorded. Never called with something half read from the shared records.
void NativeRenderer::SectionAlone(SectionCause why) {
    SectionPart& part = section_part;
    if (part.alone) return;
    if (part.hold.owns_lock()) part.hold.unlock(); // a chunk before may want it
    part.book->wait_before(part.book->section, part.chunk);
    part.hold = std::unique_lock{part.book->lock};
    part.alone = true;
    ++part.alones[size_t(why)];
}

/// From here to the draw's end nobody else changes anything.
void NativeRenderer::SectionHoldDraw(SectionCause why) {
    SectionPart& part = section_part;
    if (part.hold.owns_lock()) return;
    part.hold = std::unique_lock{part.book->lock};
    ++part.alones[size_t(why)];
}

bool NativeRenderer::SectionDrew(const Native::ImageEntry* entry) const {
    return std::ranges::find(section_part.book->drawn, entry) != section_part.book->drawn.end();
}

// What a draw calls: a function of its own with the question in it, so that those they stand for keep their speed profile.
void NativeRenderer::DrawRefreshAfterSide(Region& region, VAddr address, u64 size) {
    if (Ctx().section) [[unlikely]] {
        return section_part.inside ? RefreshHeldRegion(region, address, size) : SectionRefreshRegion(region, address, size);
    }
    RefreshRegionAfterSide(region, address, size);
}

void NativeRenderer::NoteMirrorUse(Mirror& mirror) noexcept {
    if (mirror.used_frame != frame) mirror.used_frame = frame; // the other recorders read the line
}

void NativeRenderer::KeepRoomInHeld(Region& region) noexcept {
    auto& held = region.held_downloads; // what a section takes out of them must not move them
    if (recorder_count > 1 && held.capacity() - held.size() < 64) held.reserve(held.size() + 128);
}

void NativeRenderer::RewriteInSection(Native::ImageEntry& entry) {
    if (Ctx().section && !section_part.inside && (entry.rewrite != Native::ImageEntry::Rewrite::None || entry.stencil_clear_pending))
        [[unlikely]] {
        SectionApplyRewrite(entry);
    }
}

void NativeRenderer::SectionNoteWritten() noexcept {
    if (Ctx().section) [[unlikely]] SectionHoldDraw(SectionCause::Notes); // a target noted again
}

void NativeRenderer::SplicePrologue(Stream& s) noexcept {
    CommandRing* const own = s.cmd.Ring();
    if (!own || own == r.scheduler.CommandThreadRing()) [[likely]] return;
    const u64 to = own->FinishPart();
    r.scheduler.RecordChunk(own, std::exchange(section_book->prologue_from, to), to);
    s.cmd = s.cmd.OnRing(r.scheduler.CommandThreadRing()); // it ended just before: run like a list of the main ring
}

void NativeRenderer::DrawPrepareImages(std::span<const Native::ImageEntry* const> sampled,
                                       std::span<const Native::ImageEntry* const> stored, size_t quiet) {
    if (Ctx().section && !section_part.inside) [[unlikely]] {
        const auto stale = [&](const Native::ImageEntry* entry) { return entry && entry->from_cpu && registry->UploadDue(*entry); };
        if (!device->PendingImageInit() && !std::ranges::any_of(sampled.subspan(quiet), stale) && !std::ranges::any_of(stored, stale) &&
            !registry->HasPendingUploads()) {
            return;
        }
        return SectionPrepareImages(sampled, stored);
    }
    RecordContext& c = Ctx();
    if (c.section && c.stream_now != &section_part.book->prologue) [[unlikely]] {
        // A draw that goes on alone, in its own list. Other recorders make pictures meanwhile and upload them in the
        // prologue, so their first layout must not come later than that.
        if (device->PendingImageInit()) {
            Stream* const own = std::exchange(c.stream_now, &section_part.book->prologue);
            Stream& s = Begin();
            EndRendering();
            device->RecordPendingImageInit(*s.list);
            c.stream_now = own;
        }
        c.inits_aside = Native::ImageRegistry::only_bound = true; // what others queued must come before the section, too
        PrepareImages(sampled, stored);
        c.inits_aside = Native::ImageRegistry::only_bound = false;
        return;
    }
    PrepareImages(sampled, stored, quiet);
}

void NativeRenderer::DrawRefreshSources(Native::ImageEntry& texture) {
    if (Ctx().section && !section_part.inside) [[unlikely]] return SectionRefreshSources(texture);
    CheckAndRefreshSources(texture);
}

bool NativeRenderer::DrawTwinDue(Native::ImageEntry& entry) {
    if (!entry.possible_depth_twin.load(std::memory_order_acquire)) return false;
    if (!Ctx().section || section_part.inside) [[likely]] return true;
    SectionSyncTwin(entry);
    return false;
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::DrawGather(VAddr address, u64 size) {
    if (Ctx().section && !section_part.inside) [[unlikely]] return SectionGather(address, size);
    return GatherOnGpu(address, size);
}

/// A read that reaches out of a region: MakeRegion would replace regions under the other recorders (nothing writes buffers in
/// a section). The look-up gives up, and DrawBufferLookup answers.
NativeRenderer::Region* NativeRenderer::DrawMakeRegion(VAddr address, u64 size, bool write) {
    if (!Ctx().section) [[likely]] return MakeRegion(address, size, write);
    section_part.reads_over = true;
    return nullptr;
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::DrawBufferLookup(VAddr address, u64 size, bool write, bool mirror,
                                                                          bool copy_small) {
    if (Ctx().section) [[unlikely]] {
        if (const VAddr begin = PerFrameListed().first; begin != 0 && address >= begin && address + size > PerFrameEnd()) {
            section_part.end_wishes.emplace_back(address, size); // looked at after the section
        }
    }
    const auto found = GuestBufferLookup(address, size, write, mirror, copy_small);
    if (section_part.reads_over) [[unlikely]] {
        section_part.reads_over = false;
        return SectionReadOver(address, size);
    }
    return found;
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::DrawMirrorBuffer(VAddr address, u64 size) {
    if (Ctx().section && size != 0 && size <= 64_MB && !MirrorHolding(address, size)) [[unlikely]] {
        section_part.mirror_wishes.emplace_back(address, size); // offered afterwards: mirrors are made when a list begins anyway
        g_mirror_miss = 3;
        return std::nullopt;
    }
    return MirrorBuffer(address, size);
}

bool NativeRenderer::DrawRefreshMirror(Mirror& mirror) {
    if (Ctx().section && !section_part.inside) [[unlikely]] { // clean: no lock, and not asked twice (pages may come back)
        return mirror.dirty_pages.empty() ? MirrorOutsideCpuStacks(mirror.begin, mirror.end) : SectionRefreshMirror(mirror);
    }
    return RefreshMirror(mirror);
}

bool NativeRenderer::DrawTargetsFromMemo(const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline, Targets& out) {
    if (Ctx().section && !section_part.inside && !section_part.alone) [[unlikely]] return SectionTargets(regs, pipeline, out);
    return TargetsFromMemo(regs, pipeline, out);
}

bool NativeRenderer::DropsDue() const noexcept {
    return per_frame_drop_due && !Ctx().section;
}

bool NativeRenderer::SectionRefreshMirror(Mirror& mirror) {
    PrologueEntry entry{*this};
    if (mirror.dirty_pages.empty()) return true; // another recorder did
    entry.Switch(SectionCause::Mirror);
    return RefreshMirror(mirror);
}

class NativeRenderer::RegionChange {
public:
    explicit RegionChange(SectionPart& part_) : part{part_} {
        if (part.changing++ == 0) part.book->region_changes.fetch_add(1, std::memory_order_acq_rel);
    }
    ~RegionChange() {
        if (--part.changing == 0) part.book->region_changes.fetch_add(1, std::memory_order_acq_rel);
    }
    RegionChange(const RegionChange&) = delete;
    RegionChange& operator=(const RegionChange&) = delete;

private:
    SectionPart& part;
};

/// RefreshRegion under the book's lock. Others ask Region::HeldOver without it, so held_downloads must not grow here: it does
/// when a take splits a range. With no room left (KeepRoomInHeld) the whole range is taken instead.
void NativeRenderer::RefreshHeldRegion(Region& region, VAddr address, u64 size) {
    const RegionChange change{section_part};
    if (const auto& held = region.held_downloads; !held.empty() && held.size() == held.capacity()) {
        const VAddr begin = Common::AlignDown(std::max(address, region.begin), 4096);
        const VAddr end = Common::AlignUp(std::min(region.end, address + size), 4096);
        for (const auto& [from, to] : held) {
            if (from < begin && to > end) {
                address = from;
                size = to - from;
                break;
            }
        }
    }
    const VAddr first = Common::AlignDown(std::max(address, region.begin), 4096), last = std::min(region.end, address + size);
    boost::container::small_vector<VAddr, 64> pages;
    std::ranges::copy_if(region.dirty_pages, std::back_inserter(pages), [&](VAddr page) { return page >= first && page < last; });
    std::ranges::sort(pages);
    if (!second.writes.Empty() && !pages.empty()) RefreshAfterSide({pages.data(), pages.size()}); // as RefreshRegionAfterSide
    RefreshRegion(region, address, size);
    if (!has_pending_region_writes.load(std::memory_order_acquire)) return;
    // The CPU wrote one of these pages since the section began: that is filed after it, and then the page is dirty again though
    // the copy of it from before the write went with this refresh. The next one compares with what the region got here; without
    // that it would copy the whole page over what the card wrote. (The page is watched again: a later write leaves its own copy
    // before it opens the page.)
    for (const VAddr page : pages) {
        auto copy = std::make_unique<std::array<u8, 4096>>();
        if (!Core::RytyMemory::GuardedCopy(copy->data(), reinterpret_cast<const void*>(page), 4096)) continue;
        std::scoped_lock pending{region_dirty_mutex};
        if (std::ranges::none_of(pending_region_writes, [&](const auto& write) { return write.first <= page && page < write.second; })) continue;
        if (auto& slot = page_snapshots[page]; !slot) {
            slot = std::move(copy);
            ++snapshots_taken;
        }
    }
}

void NativeRenderer::SectionRefreshRegion(Region& region, VAddr address, u64 size) {
    if (size == 0 || (region.dirty_pages.empty() && region.held_downloads.empty())) return;
    const VAddr begin = Common::AlignDown(std::max(address, region.begin), 4096), end = std::min(region.end, address + size);
    auto& dirty = region.dirty_pages;
    const auto due = [&] {
        const auto at = std::ranges::lower_bound(dirty, begin);
        return at != dirty.end() && *at < end;
    };
    const auto held = [&] { // at most a held picture: nothing to copy; the main recorder takes it at the end
        if (region.HeldOver(address, size)) section_part.held_wishes.push_back({&region, address, size});
    };
    // Mostly other pages of the region are dirty. In a section they only ever become fewer, in place.
    auto& changes = section_part.book->region_changes;
    if (const u32 seen = changes.load(std::memory_order_acquire); (seen & 1) == 0 && region.dirty_sorted) {
        const bool found = due();
        std::atomic_thread_fence(std::memory_order_acquire);
        if (!found && changes.load(std::memory_order_relaxed) == seen) return held();
    }
    PrologueEntry entry{*this};
    if (!region.dirty_sorted) { // once: the others then see it without the lock
        const RegionChange change{section_part};
        std::ranges::sort(dirty);
        dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
        region.dirty_sorted = true;
    }
    if (!due()) {
        held();
        ++section_part.looked[size_t(SectionCause::Region)];
        return;
    }
    entry.Switch(SectionCause::Region);
    RefreshHeldRegion(region, address, size);
}

std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::SectionGather(VAddr address, u64 size) {
    Stream& s = Ctx().stream; // its own answers first: no lock
    const u64 unmaps = g_guest_unmaps.load(std::memory_order_acquire);
    if (s.gather_unmaps != unmaps) {
        s.gathers.clear();
        s.gather_unmaps = unmaps;
    }
    if (const auto found = s.gathers.find({address, size}); found != s.gathers.end()) return std::pair{found->second, u64{0}};
    std::optional<std::pair<vk::Buffer, u64>> made;
    {
        PrologueEntry entry{*this};
        entry.Switch(SectionCause::Gather);
        made = GatherOnGpu(address, size); // finds what another recorder gathered, too
    }
    if (made && made->second == 0) s.gathers.emplace(std::pair{address, size}, made->first);
    return made;
}

/// A read that reaches out of a region: MakeRegion would replace regions under the other recorders. It reads a copy of its
/// own instead, guest memory with the regions' bytes over it; the region is made after the section.
std::optional<std::pair<vk::Buffer, u64>> NativeRenderer::SectionReadOver(VAddr address, u64 size) {
    auto* const direct = r.buffer_cache.GetDirectMemory();
    if (!direct || size > 256_MB || !direct->EnsureImported(address, size)) return std::nullopt;
    PrologueEntry entry{*this};
    Stream& p = section_part.book->prologue;
    if (p.list) {
        if (const auto found = p.gathers.find({address, size}); found != p.gathers.end()) return std::pair{found->second, u64{0}};
    }
    section_part.region_wishes.emplace_back(address, size);
    entry.Switch(SectionCause::Overlap);
    auto copy = device->CreateBuffer({.size = size,
                                      .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageVertex |
                                               Native::Rhi::BufferUsageIndex | Native::Rhi::BufferUsageIndirect |
                                               Native::Rhi::BufferUsageTransferDst,
                                      .memory = Native::Rhi::MemoryKind::DeviceLocal,
                                      .name = "native read over regions"});
    if (!copy) return std::nullopt;
    const auto each = [&](auto&& take) {
        for (auto it = FirstRegion(address); it != regions.end() && it->second.begin < address + size; ++it) {
            const VAddr from = std::max(address, it->second.begin), to = std::min(address + size, it->second.end);
            if (from < to) take(it->second, from, to - from);
        }
    };
    each([&](Region& region, VAddr from, u64 bytes) { RefreshHeldRegion(region, from, bytes); });
    Stream& s = Begin();
    GlobalBarrier();
    const vk::Buffer dst{Handle<VkBuffer_T>(copy->NativeHandle())};
    const bool all = direct->ForEachPart(address, size, [&](const VideoCore::Buffer& view, u64 view_offset, u64 offset, u64 bytes) {
        s.cmd.copyBuffer(view.Handle(), dst, vk::BufferCopy{.srcOffset = view_offset, .dstOffset = offset, .size = bytes});
    });
    GlobalBarrier();
    each([&](Region& region, VAddr from, u64 bytes) {
        s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(region.buffer->NativeHandle())}, dst,
                         vk::BufferCopy{.srcOffset = from - region.begin, .dstOffset = from - address, .size = bytes});
    });
    s.buffers_written = true;
    s.keep.push_back(std::move(copy));
    if (!all) return std::nullopt;
    if (s.gathers.empty()) s.gather_unmaps = g_guest_unmaps.load(std::memory_order_acquire);
    s.gathers.emplace(std::pair{address, size}, dst);
    s.gather_max = std::max(s.gather_max, size);
    return std::pair{dst, u64{0}};
}

void NativeRenderer::SectionPrepareImages(std::span<const Native::ImageEntry* const> sampled,
                                          std::span<const Native::ImageEntry* const> stored) {
    PrologueEntry entry{*this};
    entry.Switch(SectionCause::Upload);
    Begin();
    PrepareImages(sampled, stored); // asks again itself
}

/// A draw that goes on alone, in its own list: what waits for its upload, and the pages that takes from regions, must not land
/// there. Later entries of the prologue would find it done, and they run before it.
void NativeRenderer::SectionUploadsFirst(PrologueEntry& open) {
    open.Switch(SectionCause::Upload);
    Begin();
    PrepareImages();
    open.Back();
}

void NativeRenderer::SectionApplyRewrite(Native::ImageEntry& entry) {
    for (;;) {
        {
            PrologueEntry open{*this};
            if (entry.rewrite == Native::ImageEntry::Rewrite::None && !entry.stencil_clear_pending) return;
            const bool drawn = SectionDrew(&entry);
            if (!drawn || section_part.alone) {
                if (!drawn) {
                    open.Switch(SectionCause::Rewrite);
                    Begin();
                } else {
                    SectionUploadsFirst(open);
                }
                ApplyRewrite(entry, false);
                const Native::ImageEntry* const self = &entry;
                DrawPrepareImages({&self, 1});
                return;
            }
        }
        SectionAlone(SectionCause::Rewrite);
    }
}

void NativeRenderer::SectionRefreshSources(Native::ImageEntry& texture) {
    for (;;) {
        {
            PrologueEntry open{*this};
            if (!texture.sources_dirty.load(std::memory_order_relaxed)) return;
            bool drawn = SectionDrew(&texture);
            {
                std::scoped_lock lock{texture.sources_mutex};
                for (const auto& link : texture.sources) drawn |= SectionDrew(link.source);
            }
            if (!drawn) {
                open.Switch(SectionCause::Sources);
                Begin();
                CheckAndRefreshSources(texture);
                return;
            }
            if (section_part.alone) {
                SectionUploadsFirst(open);
                CheckAndRefreshSources(texture); // in this chunk's own list, at its place
                texture.sources_dirty.store(true, std::memory_order_relaxed); // the section goes on drawing into them
                section_part.book->drawn.push_back(&texture);
                return;
            }
        }
        SectionAlone(SectionCause::Sources);
    }
}

void NativeRenderer::SectionSyncTwin(Native::ImageEntry& entry) {
    // The pair in the picture is only read here, by who has the same number twice around it: it is not written in a section.
    const u64 now = registry->Generation();
    Native::ImageEntry* twin = nullptr;
    if (now != 0 && entry.twin_generation == now) {
        twin = entry.twin_seen;
    } else {
        auto& known = section_part.twins[(reinterpret_cast<uintptr_t>(&entry) >> 8) & 15];
        if (known.of != &entry || known.generation != now || now == 0) {
            u32 candidates = 0;
            known = {&entry, DepthTwinOf(entry, &candidates), now};
            if (candidates > 1) known.generation = 0;
        }
        twin = known.twin;
    }
    if (!twin || twin->write_version.load(std::memory_order_relaxed) <= entry.write_version.load(std::memory_order_relaxed)) return;
    for (;;) {
        {
            PrologueEntry open{*this};
            const bool drawn = SectionDrew(twin) || SectionDrew(&entry);
            if (!drawn || section_part.alone) {
                if (!drawn) {
                    open.Switch(SectionCause::Twin);
                    Begin();
                } else {
                    SectionUploadsFirst(open);
                }
                SyncDepthTwin(entry);
                if (drawn) section_part.book->drawn.push_back(&entry);
                return;
            }
        }
        SectionAlone(SectionCause::Twin);
    }
}

/// The kept pass did not answer: a picture was made somewhere, or this draw's target registers are others. The section's
/// pictures cannot go while it runs, so the targets it began with are still the ones a look-up would find.
bool NativeRenderer::SectionTargets(const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline, Targets& out) {
    RecordContext& c = Ctx();
    auto& m = c.targets_memo;
    auto& kept = c.stream.kept_pass;
    bool same = false;
    {
        PrologueEntry open{*this}; // (last use, metadata)
        ++section_part.looked[size_t(SectionCause::Targets)];
        m.generation = registry->Generation() + unmap_generation.load(std::memory_order_relaxed);
        if (TargetsFromMemo(regs, pipeline, out)) {
            const auto& db = out.state.depth_stencil_attachment;
            bool clears = db.depth_clear || db.stencil_clear;
            for (u32 cb = 0; cb < out.state.num_color_attachments; ++cb) clears |= bool(out.state.color_attachments[cb].is_clear);
            same = !clears && kept.registers != 0 && kept.depth == out.depth && kept.colors == out.colors &&
                   std::memcmp(&kept.color_ranges, &out.color_ranges, sizeof(kept.color_ranges)) == 0;
        }
    }
    if (same) {
        kept.registers = r.liverpool->DrawRegVersions()->at[AmdGpu::RegVersions::Targets];
        return true;
    }
    SectionAlone(SectionCause::Targets); // another pass came in: looked up in full, in order
    return false;
}

} // namespace Vulkan
