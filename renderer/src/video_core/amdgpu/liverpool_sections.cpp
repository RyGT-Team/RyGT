// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-SGT-516 (SHADGT_RECORDERS): GT7's long passes are recorded by several threads together. The command processor's
// part: which draws go into a section, what goes along with them, and the threads that take them (draw_section.h; the
// renderer's part is vk_rasterizer_native_section.cpp).
//
// With one recorder none of this is made. A section is one job of the draw pipe; everything else stays as it was, on the
// main recorder, before or after it. The draws of a section are plain ones into the same targets. What other queues want
// done while one is being filled stands behind it: only labels order the queues, and a label ends it.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <xmmintrin.h>

#include "common/bindless_switch.h"
#include "common/guest_clock.h"
#include "common/light_wait.h"
#include "common/logging/log.h"
#include "common/native_thread_priority.h"
#include "common/perf_monitor.h"
#include "common/prefetch.h"
#include "common/read_once.h"
#include "common/recorder_mutex.h"
#include "common/recorders_switch.h"
#include "common/sampling_profiler.h"
#include "common/thread.h"
#include "common/thread_waits.h"
#include "common/vr_switch.h"
#include "core/libraries/videoout/driver.h"
#include "ryty_gpu/ryty_hdr_ui.h"
#include "ryty_gpu/ryty_replay_record.h"
#include "ryty_gpu/ryty_vr.h"
#include "video_core/amdgpu/draw_pipe.h"
#include "video_core/amdgpu/draw_section.h"
#include "video_core/amdgpu/job_log.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/amdgpu/thread_loads.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/smooth_mirror.h"
#include "video_core/renderer_vulkan/stage_contents.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"

namespace Vulkan {
bool SeenPlainDraw(const AmdGpu::Regs& regs); // vk_rasterizer_ahead.cpp
bool NativeModeRequested();                   // vk_rasterizer_native.cpp
} // namespace Vulkan

namespace AmdGpu {

/// A draw as the command thread hands it over: a cache line. Assigning swaps, so what lay in a place of a chunk comes back
/// to who fills it.
struct SectionDraw {
    std::vector<u32> delta;
    Vulkan::Rasterizer::SelectedPipelinePtr selected;
    Common::UniqueFunction<void> draw;
    std::unique_ptr<Regs> expected; ///< SHADGT_DRAW_PIPE_VERIFY
    u64 sequence{};                 ///< of the read-ahead
    u32 epoch{};

    SectionDraw() = default;
    SectionDraw(SectionDraw&& other) noexcept {
        *this = std::move(other);
    }
    SectionDraw& operator=(SectionDraw&& other) noexcept {
        delta.swap(other.delta);
        std::swap(selected, other.selected);
        std::swap(draw, other.draw);
        std::swap(expected, other.expected);
        std::swap(sequence, other.sequence);
        std::swap(epoch, other.epoch);
        return *this;
    }
};
using DrawnSection = DrawSection<SectionDraw, 16, 32>;
using Marks = RegsDelta<Regs::NumRegs>;
using Extents = std::array<CbDbExtent, NUM_COLOR_BUFFERS>;

static constexpr std::array<const char*, size_t(SectionCut::Count)> CutNames{
    "",          "another job", "a dispatch",       "a command",    "a drain",  "a fault",     "the submission's end",
    "a special draw", "quads",  "a clear",          "world HUD",    "targets",  "the display", "the wet road's mirror", "no pipeline",
    "such a pipeline", "attachments", "full",       "the turn",  "too many jobs behind"};

struct SectionSlot {
    DrawnSection section;
    std::vector<u32> base; ///< the registers changed since the section before was opened
    Extents cb_extent{};
    CbDbExtent db_extent{};
    u32 helpers{}; ///< of all there are, so many may take chunks
    u32 taken_chunks{}, taken_jobs{}; ///< command thread: how far its draws were taken back
    bool in_use{};                    ///< command thread: not all were
};

struct Liverpool::Sections {
    static constexpr u32 Slots = 16;
    static constexpr u32 HeadDraws = 4; ///< of a pass the main recorder records first: clears and targets are settled then
    u32 long_run = 32; ///< so many in a row: it is a long pass
    u32 worth_it = 48; ///< or it had so many the last time
    static constexpr u32 Stop = u32{1} << 31;
    static constexpr u64 MostBehind = 256; ///< jobs of other queues behind an open section: the pipe must never fill up with them

    enum class State : u32 { NotStarted, Running, Refused } state{};
    u32 recorders{};
    bool in_turns{}, log{};
    std::vector<u32> arms{};  ///< in turns: how many record together in each, the fewest first
    /// PERF-SGT-549 (SHADGT_RECORDERS_LEAD): draws the command thread may be ahead in a long pass, half as many jobs elsewhere. With
    /// 256 it stood still for 2.1 ms of a GT7 race frame, and the main recorder waited for it for 1.1 ms of the same frame. In turns
    /// (three recorders, wet race, 28 stretches of 10 s) 512 is 0.25 +- 0.04 ms a frame faster, 1024 0.09 +- 0.08, 2048 slower by
    /// 0.12 +- 0.05: probably what lies between the threads falls out of the cache then.
    u32 lead{512};
    u32 lead_alone{}; ///< of one recorder, in its turns
    std::string ArmName(u32 arm) const {
        return arms[arm] == 1 ? std::string{"one recorder"} : fmt::format("{} together", arms[arm]);
    }
    u32 together{};           ///< now
    enum First : u32 { Opened, Lane, Alone, Shared, Closed };
    std::atomic<u32> firsts{}; ///< those the log knows of

    // The command thread's own.
    std::array<std::unique_ptr<SectionSlot>, Slots> slots;
    u32 next_slot{};
    SectionSlot* open{};
    u64 jobs_at_open{}; ///< pushed into the pipe when it was opened
    std::array<SectionSlot*, Slots> used{}; ///< in the order they were opened, for taking draws back
    u64 used_from{}, used_to{};
    Marks since;                 ///< written since the last section was opened
    bool on{}, owes_main{};      ///< owes_main: the main recorder has not got what the others' chunks had
    u32 run{};                   ///< suitable draws in a row
    u32 pass_draws{};            ///< into these targets
    u32 target_marks{~0u};       ///< written blocks of the target registers, not compared yet
    std::array<std::array<u32, 32>, 32> targets{}; ///< those registers of the draw before
    Extents cb_extent{};
    CbDbExtent db_extent{};
    u32 depth_use{}, mrt_mask{}, pass_key{};
    SectionCut bad_target{}; ///< why no section draws into these targets
    bool plain_display{}; ///< PERF-SGT-528: asked each picture
    const bool share_depth_alone = [] {
        const char* const env = std::getenv("SHADGT_SHARE_DISPLAY");
        return !(env && (*env == '0' || *env == '2'));
    }();
    bool smooth_mirror{}; ///< the wet road's mirror is drawn into pictures of our own (FEAT-SGT-511); off, it is a pass like others, and a long one
    std::array<u16, 256> lengths{}; ///< by pass_key: the draws it had last time
    u64 frame{~u64{0}}, pushed{};
    KeepClose keep;
    std::vector<u32> next_delta; ///< PERF-SGT-554: the next draw's
    FrameTurns turns{2, 16};
    TurnPairs pairs{16};
#ifdef _WIN32
    ThreadLoads loads;
    std::array<double, 2> kept{}; ///< us the command thread held itself back
#endif
    std::array<u64, size_t(SectionCut::Count)> cuts{};
    std::array<u64, size_t(SectionCut::Count)> away{}; ///< draws that never came near a section, by reason
    u64 opened{}, no_slot{}, ordinary{}, told_draws{};
    std::chrono::steady_clock::time_point told{};
    u64 on_frames{}; ///< with several recorders, since the last line in the log

    // Told to the helpers once a section, by the main recorder.
    std::array<std::atomic<SectionSlot*>, Slots> begun_slots{};
    alignas(64) std::atomic<u32> begun{};    ///< sections begun, and Stop
    alignas(64) std::atomic<u64> recorded{}; ///< their draws, added once a chunk
    /// Each written by one recorder, read by the command thread for the line in the log.
    struct alignas(64) Counts {
        std::atomic<u64> draws{}, ticks{}, sections{}, late{}, wait_ticks{}, alone{}, cut{}, open_ticks{}, close_ticks{};
    };
    std::array<Counts, Vulkan::MaxRecorders> counts{};
    std::array<std::unique_ptr<RecorderState>, Vulkan::MaxRecorders> states; ///< [0] unused: Liverpool::recorder
    std::array<std::atomic<std::thread::id>, Vulkan::MaxRecorders> ids{};
    std::string native_report;
    std::atomic<u32> report_due{}; ///< 1: asked for, 2: there
    std::vector<std::jthread> helpers;
};

/// The processor's clock against the system's.
static double TicksAUs() {
    static const double ticks = [] {
        const auto from = std::chrono::steady_clock::now();
        const u64 tsc = __rdtsc();
        while (std::chrono::steady_clock::now() - from < std::chrono::microseconds{200}) _mm_pause();
        return double(__rdtsc() - tsc) /
               std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - from).count();
    }();
    return ticks;
}

static constexpr u32 TargetWord = RegGroupMasks::First / 64; // the target registers' blocks are the low half of one word
static_assert(RegGroupMasks::First % 64 == 0 && RegGroupMasks::Blocks == 32);
static constexpr u32 TargetBlocks = [] {
    u32 bits = 0;
    for (u32 b = 0; b < 32; ++b) bits |= u32(GroupMasks.of[b][RegVersions::Targets] != 0) << b;
    return bits;
}();

/// With SHADGT_RECORDERS_LOG: which of the new ways ran, once each. A lost device says nothing of it.
#define TELL_FIRST(what, text)                                                                                       \
    if (s.log && (s.firsts.load(std::memory_order_relaxed) >> Sections::what & 1) == 0 &&                            \
        (s.firsts.fetch_or(1u << Sections::what) >> Sections::what & 1) == 0) {                                      \
        LOG_WARNING(Render, "PERF-SGT-516: the first {}", text);                                                     \
    }

static void Add(std::atomic<u64>& counter, u64 more) { // one writer
    counter.store(counter.load(std::memory_order_relaxed) + more, std::memory_order_relaxed);
}

/// PERF-SGT-575 (SHADGT_SECTION_FETCH=0: off): the draws outside of shared passes have asked for ahead what they have with one recorder
/// (PERF-GT7-424, 921, 925): the pipeline's lines, the recorder's copy of the stages' infos, their user data and the vertex V#s.
static bool FetchesAll() {
    READ_ONCE(bool, on_once);
    return on_once([] {
        const char* const env = std::getenv("SHADGT_SECTION_FETCH");
        return !(env && env[0] == '0');
    });
}

/// The same for each (only its members' places are asked): worked out once.
static u64 LinesOfAPipeline(const Vulkan::GraphicsPipeline& pipeline) {
    static constinit std::atomic<u64> known{};
    u64 lines = known.load(std::memory_order_relaxed);
    if (lines == 0) [[unlikely]] known.store(lines = pipeline.LinesOfADraw(), std::memory_order_relaxed);
    return lines;
}

// The command thread.

void Liverpool::RecordJob(Common::UniqueFunction<void>&& draw, bool compute, bool direct_draw, const IndirectSgprs* indirect) {
#ifdef RYGT_REPLAY
    Vulkan::ReplayTest::Slow(Vulkan::ReplayTest::Stage::Commands); // DIAG-SGT-522
#endif
    if (sections) [[unlikely]] {
        RecordWithSections(std::move(draw), compute, direct_draw, indirect);
        return;
    }
    RecordDraw(std::move(draw), compute, direct_draw, indirect);
}

/// Before anything takes the marks.
void Liverpool::NoteMarks() {
    regs_dirty.OrInto(sections->since);
    sections->target_marks |= u32(regs_dirty.Marks(TargetWord));
}
/// Before the main recorder's next delta: with it goes what the others' chunks had.
void Liverpool::PayMain() {
    NoteMarks();
    if (std::exchange(sections->owes_main, false)) sections->since.OrInto(regs_dirty);
}

SectionCut Liverpool::CutByRegisters(bool direct_draw) {
    auto& s = *sections;
    if (!Vulkan::SeenPlainDraw(regs)) return SectionCut::NotPlain;
    if (regs.primitive_type == PrimitiveType::QuadList) return SectionCut::Quads;
    if (regs.primitive_type == PrimitiveType::PatchPrimitive && regs.stage_enable.hs_en &&
        regs.ls_hs_config.hs_input_control_points == 1) {
        return SectionCut::NotPlain; // (the stars have a way of their own in RecordDraw)
    }
    if (regs.depth_render_control.depth_clear_enable || regs.depth_render_control.stencil_clear_enable) return SectionCut::Clear;
    if (direct_draw && PM4CmdNop::FollowsWorldSpaceDraw(lookahead_dcb)) return SectionCut::WorldHud;
    bool other = false;
    for (u32 left = std::exchange(s.target_marks, 0u) & TargetBlocks; left != 0; left &= left - 1) {
        const u32 b = std::countr_zero(left);
        const u32* const now = &regs.reg_array[(RegGroupMasks::First + b) * 32];
        for (u32 m = GroupMasks.of[b][RegVersions::Targets]; m != 0; m &= m - 1) {
            const u32 i = std::countr_zero(m);
            other |= s.targets[b][i] != now[i];
            s.targets[b][i] = now[i];
        }
    }
    const auto& control = regs.depth_control;
    // (Whether it writes depth makes no other pass: SHADGT_ONE_DEPTH_VIEW.)
    const u32 depth_use = u32(control.depth_enable && regs.depth_buffer.DepthValid()) |
                          u32(control.stencil_enable && regs.depth_buffer.StencilValid()) << 1;
    other |= std::memcmp(&s.cb_extent, &last_cb_extent, sizeof(last_cb_extent)) != 0 || s.db_extent.raw != last_db_extent.raw ||
             s.depth_use != depth_use;
    if (other) {
        EndSection(SectionCut::Targets);
        s.cb_extent = last_cb_extent;
        s.db_extent = last_db_extent;
        s.depth_use = depth_use;
        const auto& cb = regs.color_buffers[0];
        const u32 key = u32((cb.Address() ^ regs.depth_buffer.DepthAddress() * 3) * 0x9E3779B97F4A7C15ull >> 56);
        if (key != s.pass_key) { // (another colour mask, or without a depth test: still the same pass, its count goes on)
            if (s.pass_draws != 0) s.lengths[s.pass_key] = u16(std::min(s.pass_draws, 65535u));
            s.pass_draws = 0;
            s.pass_key = key;
        }
        // PERF-SGT-528: what writes no colour does not draw into the display that is still set from before (a shadow map's 122 draws in GT7's race), and
        // on a plain screen the HUD's 320 are draws like others.
        const bool draws_there = (regs.color_target_mask.raw & 0xf) != 0;
        s.bad_target = cb && Ryty::IsDisplayAddress(cb.Address()) && (draws_there ? !s.plain_display : !s.share_depth_alone)
                           ? SectionCut::Display
                       : s.smooth_mirror && Vulkan::SmoothMirror::Is(regs) ? SectionCut::SmoothMirror
                                                                           : SectionCut::None;
    }
    return s.bad_target;
}

void Liverpool::RecordWithSections(Common::UniqueFunction<void>&& draw, bool compute, bool direct_draw,
                                   const IndirectSgprs* indirect) {
    auto& s = *sections;
    if (s.state == Sections::State::NotStarted && rasterizer && rasterizer->Native()) StartSections();
    if (s.state == Sections::State::Running && frames_decoded != s.frame) SectionFrame();
    JOB_LOG(Frame(u32(frames_decoded), curr_qid)); // DIAG-SGT-522
    if (!s.on || !rasterizer->SelectsPipelinesAhead()) {
        if (s.on) {
            EndSection(SectionCut::NoPipeline);
            PayMain();
        }
        RecordDraw(std::move(draw), compute, direct_draw, indirect);
        return;
    }
    if (compute) {
        if (curr_qid <= 0) {
            EndSection(SectionCut::Dispatch);
        } else if (TooMuchBehind()) {
            EndSection(SectionCut::Behind);
        } else if (s.open) {
            ChooseCullLane();
            if (!InFastLane()) {
                TELL_FIRST(Lane, "job of a compute queue behind an open section");
                PushLaneDispatch(std::move(draw), direct_draw);
                return;
            }
        }
        if (!s.open) PayMain(); // (the fast lane takes no marks)
        RecordDraw(std::move(draw), compute, direct_draw, indirect);
        return;
    }
    NoteMarks();
    if (const SectionCut cut = CutByRegisters(direct_draw); cut != SectionCut::None) {
        ++s.away[size_t(cut)];
        EndSection(cut);
        PayMain();
        RecordDraw(std::move(draw), compute, direct_draw, indirect);
        return;
    }
    const CbDbExtent target = (regs.color_target_mask.raw & 0xf) != 0 ? last_cb_extent[0] : last_db_extent;
    if (Vulkan::RytyVr::SkipMirrorDraw(target.width, target.height)) return;
#if defined(RYGT_REPLAY) && !defined(RYGT_REPLAY_TRAIN)
    { // DIAG-SGT-522
        const auto& colour = regs.color_buffers[0];
        if (direct_draw && Vulkan::ReplayRecord::Flight::ShowsNothing((regs.color_target_mask.raw & 0xf) != 0 && colour ? colour.Address() : 0, regs.depth_buffer.DepthValid() ? regs.depth_buffer.DepthAddress() : 0,
                                                                      staged_index_offset ? regs.index_base_address.Address<u64>() : 0, regs.num_indices, regs.num_instances.NumInstances(),
                                                                      staged_index_offset.value_or(0), frames_decoded)) return;
    }
#endif
    join_index_offset.reset();
    staged_index_offset.reset();
    decode_draw_packet = nullptr;
    s.keep.Before(draw_pipe->PushedJobs() + s.pushed, s.lead, [&] {
        return JobsWithinReach();
    });
    SectionDraw job;
    job.delta = s.next_delta.capacity() != 0 ? std::move(s.next_delta) : delta_recycler.Take();
    job.delta.clear();
    job.sequence = read_ahead_states ? read_ahead_states->NextDrawSequence() : 0;
    if (plan_mode != 0) { // before the marks are taken, and before the main recorder's come in
        if (frames_decoded != plan_turns.frame) SeenPlanFrame();
        seen_regs.blocks |= StateBlocks::Written([this](u32 word) { return regs_dirty.Marks(word); });
    }
    const u64 tag = std::exchange(decode_draw_tag, 0);
    if (direct_draw) {
        seen_regs.frame = u32(frames_decoded);
        job.selected = seen_select ? rasterizer->SelectSeenAhead(tag, seen_regs) : rasterizer->SelectPipelineAhead();
    } else if (indirect) {
        const Vulkan::DrawIndirectParams params{.vertex_sgpr_offset = indirect->vertex,
                                                .instance_sgpr_offset = indirect->instance,
                                                .tessellate_quads = true,
                                                .is_indirect = true};
        seen_regs.frame = u32(frames_decoded);
        job.selected = seen_select && Vulkan::Rasterizer::SeesIndirect() ? rasterizer->SelectSeenAhead(0, seen_regs, &params) // PERF-SGT-551
                                                                         : rasterizer->SelectPipelineAhead(&params);
    }
    // (Memory was read: a fault may have ended the section. It is looked at only from here on.)
    const auto* const pipeline = job.selected ? job.selected->pipeline : nullptr;
    const u32 epoch = VideoCore::g_upload_epoch.load(std::memory_order_acquire);
    job.epoch = pipeline && direct_draw ? epoch : 0;
    if (job.selected) {
        if (direct_draw) rasterizer->HashDrawPagesAhead(*job.selected, epoch);
        job.selected->NoteContents();
    }
    if (verify_interval != 0 && ++verify_count % verify_interval == 0) job.expected = std::make_unique<Regs>(regs);
    job.draw = std::move(draw);
    const u64 sequence = job.sequence;
    const std::span<const u32, Regs::NumRegs> now{regs.reg_array};

    if (const SectionCut cut = !pipeline                                 ? SectionCut::NoPipeline
                               : !pipeline->GetSectionFacts().allowed ? SectionCut::Pipeline
                                                                       : SectionCut::None;
        cut != SectionCut::None) {
        EndSection(cut);
    } else {
        if (const u32 mask = pipeline->GetSectionFacts().mrt_mask; mask != s.mrt_mask) {
            EndSection(SectionCut::Attachments);
            s.mrt_mask = mask;
        }
        ++s.pass_draws;
        if (!s.open && s.run >= Sections::HeadDraws &&
            (std::max(s.run, s.pass_draws) >= s.long_run || s.lengths[s.pass_key] >= s.worth_it)) {
            OpenSection();
        }
        ++s.run;
    }
    if (s.open) {
        auto& section = s.open->section;
        if (section.AtChunkStart()) { // whoever takes the chunk knows nothing of the one before
            s.since.CollectKept(now, job.delta);
            regs_dirty = {};
        } else {
            regs_dirty.Collect(now, job.delta);
        }
        ++s.pushed;
        section.Push(std::move(job)); // `job` is now what lay there
        if (section.Full()) EndSection(SectionCut::Full);
        GiveBack(job);
    } else {
        PayMain();
        regs_dirty.Collect(now, job.delta);
        ++s.ordinary;
        PushOrdinary(std::move(job));
    }
    TakeBackDraws(4);
    // PERF-SGT-554: the next draw's registers go where a recorder has just read, or read a long time ago: asked for a draw ahead.
    if (s.next_delta = delta_recycler.Take(); s.next_delta.capacity() != 0) {
        for (size_t at = 0; at < 320; at += 64) Common::FetchWrite(reinterpret_cast<const char*>(s.next_delta.data()) + at);
    }
    if (read_ahead_states) OfferDrawState(sequence, pipeline != nullptr);
    ReportDrawPipe();
}

/// The graphics queue may stand still in the middle of a pass while the compute queues hand over their jobs. The main recorder
/// is in the section and takes none of them.
bool Liverpool::TooMuchBehind() const noexcept {
    return sections->open && draw_pipe->PushedJobs() - sections->jobs_at_open >= Sections::MostBehind;
}

bool Liverpool::LabelToBeWritten(const PM4CmdWaitRegMem& wait) {
    if (wait.mem_space != PM4CmdWaitRegMem::MemSpace::Memory) return false;
    const auto address = reinterpret_cast<VAddr>(wait.Address<const u32*>());
    std::scoped_lock lk{pending_labels_mutex};
    return pending_labels.contains(address) || pending_labels.contains(address - sizeof(u32));
}

void Liverpool::CutAtWait(const PM4CmdWaitRegMem& wait) noexcept {
    if (!sections) return;
    // GT7 waits some 15 times a picture inside its passes for labels that are long there. What the CPU wrote before it wrote the
    // label is noted by now, or its fault is under way: the section goes on only if there is neither. Pictures are told at the
    // write itself. And not if a job still to run writes the label: what is there may be of the time before, and the work it
    // stands for behind the section.
    if (sections->open && !vo_port->IsVoLabel(wait.Address<const u64*>()) && wait.Test(regs.reg_array)) {
        std::atomic_thread_fence(std::memory_order_acquire);
        if (!rasterizer->Native()->HasPendingRegionWrites() && !LabelToBeWritten(wait)) return;
    }
    CutSection();
}

/// What the recorders have to do and can get at: not what stands behind an open section.
u64 Liverpool::JobsWithinReach() const noexcept {
    const auto& s = *sections;
    const u64 until = s.open ? s.jobs_at_open : draw_pipe->PushedJobs(), done = draw_pipe->FinishedJobs();
    return (done < until ? until - done : 0) + (s.pushed - s.recorded.load(std::memory_order_acquire));
}

void Liverpool::CutSection() noexcept {
    if (!sections) return;
    if (curr_qid <= 0) {
        EndSection(SectionCut::OtherJob);
    } else if (TooMuchBehind()) {
        EndSection(SectionCut::Behind);
    }
}

void Liverpool::EndSection(SectionCut why) noexcept {
    if (!sections) return;
    auto& s = *sections;
    // The pass is not open afterwards: some ordinary draws first. Where it goes on into the same targets, one opens it again.
    const bool goes_on = why == SectionCut::OtherJob || why == SectionCut::Drain || why == SectionCut::Behind || why == SectionCut::Full;
    s.run = goes_on ? std::min(s.run, Sections::HeadDraws - 1) : 0; // (one packet may push two jobs)
    if (!s.open) return;
    ++s.cuts[size_t(why)];
    s.owes_main = true;
    std::exchange(s.open, nullptr)->section.Close();
}

void Liverpool::EndSectionOfSubmit() noexcept {
    if (curr_qid == s32(GfxQueueId)) EndSection(SectionCut::SubmitEnd);
}
void Liverpool::EndSectionAtFault() noexcept {
    if (std::this_thread::get_id() == gpu_id) EndSection(SectionCut::Fault);
}

bool Liverpool::OpenSection() {
    auto& s = *sections;
    TELL_FIRST(Opened, "section opened by the command thread");
    SectionSlot& slot = *s.slots[s.next_slot % Sections::Slots];
    if (!slot.section.Idle()) { // never waited for: these draws go the ordinary way
        ++s.no_slot;
        return false;
    }
    while (slot.in_use) TakeBackDraws(DrawnSection::MaxJobs); // (it is through, and so are those before it)
    ++s.next_slot;
    if (std::exchange(s.owes_main, false)) s.since.OrInto(regs_dirty);
    regs_dirty.OrInto(s.since);
    slot.base.clear();
    s.since.Collect(std::span<const u32, Regs::NumRegs>{regs.reg_array}, slot.base); // (the marks in regs_dirty stay)
    regs_dirty.OrInto(s.since); // the first chunk begins with what the main recorder has not got yet
    slot.cb_extent = last_cb_extent;
    slot.db_extent = last_db_extent;
    slot.taken_chunks = slot.taken_jobs = 0;
    slot.in_use = true;
    slot.helpers = s.together - 1;
    slot.section.Open(s.recorders - 1);
    s.used[s.used_to++ % Sections::Slots] = &slot;
    ++s.opened;
    JOB_LOG(Kind('s', curr_qid)); // DIAG-SGT-522
    draw_pipe->Push([this, &slot] { RunSection(slot); });
    s.jobs_at_open = draw_pipe->PushedJobs();
    s.open = &slot; // (not before: that Push may wait for room, which comes, as nobody is in this section yet)
    return true;
}

void Liverpool::GiveBack(SectionDraw& job) {
    if (job.delta.capacity() != 0) delta_recycler.Give(std::move(job.delta));
    if (job.selected) rasterizer->RecycleSelectedPipeline(std::move(job.selected));
    job.draw = {};
    job.expected.reset();
}

/// Draws that were recorded, their memory used last first, so that it is still in a cache.
void Liverpool::TakeBackDraws(u32 most) {
    auto& s = *sections;
    while (most != 0 && s.used_from != s.used_to) {
        SectionSlot& slot = *s.used[s.used_from % Sections::Slots];
        if (&slot != s.open && slot.taken_chunks == slot.section.Chunks()) {
            slot.in_use = false;
            ++s.used_from;
            continue;
        }
        auto* const chunk = slot.taken_chunks < slot.section.Chunks() ? slot.section.IfThrough(slot.taken_chunks) : nullptr;
        if (!chunk) return;
        for (; most != 0 && slot.taken_jobs < chunk->count; --most) GiveBack(chunk->jobs[slot.taken_jobs++]);
        for (u32 i = slot.taken_jobs; i < std::min(slot.taken_jobs + 4, chunk->count); ++i) Common::FetchWrite(chunk->jobs[i].selected.get()); // the next time's
        if (slot.taken_jobs == chunk->count) {
            ++slot.taken_chunks;
            slot.taken_jobs = 0;
        }
    }
}

/// A dispatch of a compute queue while a section is open: behind it, with its own registers only. The marks stay for the
/// section's next draw.
void Liverpool::PushLaneDispatch(Common::UniqueFunction<void>&& draw, bool direct_draw) {
    Vulkan::Rasterizer::SelectedPipelinePtr picked;
    const u32 epoch = VideoCore::g_upload_epoch.load(std::memory_order_acquire);
    if (direct_draw) {
        picked = rasterizer->SelectComputePipelineAhead();
        if (picked) rasterizer->HashDrawPagesAhead(*picked, epoch);
    }
    JOB_LOG(Kind('c', curr_qid, GetCsRegs().Address<VAddr>())); // DIAG-SGT-522
    draw_pipe->Push([this, cs = GetCsRegs(), picked = std::move(picked), draw = std::move(draw), epoch]() mutable {
        const ComputeProgram before = std::exchange(recorder->cs, cs);
        rasterizer->SetDrawRepeats(false, ~u64{0});
        rasterizer->SetSelectedPipeline(picked.get());
        rasterizer->SetDrawEpoch(picked ? epoch : 0);
        draw();
        rasterizer->SetDrawEpoch(0);
        rasterizer->SetSelectedPipeline(nullptr);
        recorder->cs = before;
        if (picked) rasterizer->RecycleSelectedPipeline(std::move(picked));
    });
}

/// A suitable draw outside of sections: a job of its own, as RecordDraw makes it.
void Liverpool::PushOrdinary(SectionDraw&& job) {
    std::pair<const void*, size_t> front{}, stages{}, vertices{};
    std::array<std::pair<const void*, size_t>, 2> data{};
    const Vulkan::GraphicsPipeline* pipeline = nullptr;
    if (const auto* const chosen = job.selected.get()) {
        using Selected = Vulkan::Rasterizer::SelectedPipeline;
        const auto spans = Vulkan::SpansOf(chosen->present);
        front = {chosen, offsetof(Selected, stages) + spans.front * sizeof(chosen->stages[0])};
        if (spans.count != 0) stages = {&chosen->stages[spans.from], spans.count * sizeof(chosen->stages[0])};
        if (FetchesAll()) { // PERF-SGT-575
            pipeline = chosen->pipeline;
            if (chosen->has_vertices) {
                vertices = {&chosen->vertices, offsetof(Vulkan::Rasterizer::SelectedVertices, sharps) + chosen->vertices.count * sizeof(AmdGpu::Buffer)};
            }
            u32 hints = 0;
            for (u32 left = chosen->present & ((1u << Shader::MaxStageTypes) - 1); left != 0 && hints < data.size(); left &= left - 1) {
                const auto& stage = chosen->stages[std::countr_zero(left)];
                if (!stage.flattened.empty()) data[hints++] = {stage.flattened.data(), std::min<size_t>(stage.flattened.size() * sizeof(u32), 1024)};
            }
        }
    }
    const void* const delta_at = job.delta.data();
    const size_t delta_bytes = std::min<size_t>(job.delta.size() * sizeof(u32), 512);
    DrawPipe::Work work{[this, job = std::move(job), cb = last_cb_extent, db = last_db_extent, came_back = false]() mutable {
        if (came_back) { // PERF-GT7-722: on the command thread
            GiveBack(job);
            return;
        }
        SetExtents(*recorder, cb, db);
        RunSectionDraw(job, *recorder, *rasterizer, false);
        came_back = true;
    }};
    work.SetRunsAgain();
    if (front.first) work.SetPrefetchHint(0, front.first, front.second);
    if (stages.first) work.SetPrefetchHint(5, stages.first, stages.second);
    work.SetPrefetchHint(1, delta_at, delta_bytes);
    if (vertices.first) work.SetPrefetchHint(4, vertices.first, vertices.second);
    for (u32 i = 0; i < data.size(); ++i) {
        if (data[i].first) work.SetPrefetchHint(2 + i, data[i].first, data[i].second);
    }
    if (pipeline) {
        const u64 lines = LinesOfAPipeline(*pipeline);
        work.SetPrefetchLines(pipeline, lines, &Vulkan::GraphicsPipeline::AskStages);
    }
    JOB_LOG(Kind('d', curr_qid)); // DIAG-SGT-522
    draw_pipe->Push(std::move(work));
}

// The recorders.

void Liverpool::SetExtents(RecorderState& state, const Extents& cb, CbDbExtent db) {
    if (std::memcmp(&state.cb_extent, &cb, sizeof(cb)) == 0 && state.db_extent.raw == db.raw) return;
    state.cb_extent = cb;
    state.db_extent = db;
    state.versions.Touch(1u << RegVersions::Targets);
}

/// On any recorder, with its registers and its view of the renderer.
void Liverpool::RunSectionDraw(SectionDraw& job, RecorderState& state, Vulkan::Rasterizer& view, bool in_section) {
    if (&state == recorder.get() && job.sequence && read_ahead_states) read_ahead_states->NoteRecorderStarted(job.sequence);
    ApplyVersioned(job.delta, state.regs, state.versions);
    if (job.expected) [[unlikely]] { // compared only, nothing is repaired
        static std::atomic<u32> told{};
        for (u32 i = 0; i < Regs::NumRegs; ++i) {
            if (state.regs.reg_array[i] == job.expected->reg_array[i]) continue;
            if (told.fetch_add(1) < 20) {
                LOG_ERROR(Render, "PERF-SGT-516: register {:#x} of recorder {} is {:#x}, not {:#x} (must not be)", i,
                          Vulkan::t_recorder_slot, state.regs.reg_array[i], job.expected->reg_array[i]);
            }
            break;
        }
    }
    view.SetDrawRepeats(false, ~u64{0});
    view.SetSelectedPipeline(job.selected.get());
    if (in_section) {
        auto& native = *view.Native();
        native.SectionDraw();
#if defined(RYGT_REPLAY) && !defined(RYGT_REPLAY_TRAIN)
        Vulkan::ReplayRecord::Flight::t_draw_way = Vulkan::ReplayRecord::Flight::DrawWay::Shared;
        if (!Vulkan::ReplayTest::LosesDraw()) job.draw(); // DIAG-SGT-522
        Vulkan::ReplayRecord::Flight::t_draw_way = Vulkan::ReplayRecord::Flight::DrawWay::Away;
#else
        job.draw();
#endif
        native.SectionDrawn();
    } else {
        view.SetDrawEpoch(job.epoch);
#if defined(RYGT_REPLAY) && !defined(RYGT_REPLAY_TRAIN)
        Vulkan::ReplayRecord::Flight::t_draw_way = Vulkan::ReplayRecord::Flight::DrawWay::Short; // DIAG-SGT-522
#endif
        job.draw();
#if defined(RYGT_REPLAY) && !defined(RYGT_REPLAY_TRAIN)
        Vulkan::ReplayRecord::Flight::t_draw_way = Vulkan::ReplayRecord::Flight::DrawWay::Away;
#endif
        view.SetDrawEpoch(0);
    }
    view.SetSelectedPipeline(nullptr);
}

/// The draws of a chunk; three are asked for ahead, as they were written on the command thread's core: each step reads what the one a draw
/// before it asked for. PERF-SGT-575: as much as for an ordinary draw.
template <typename Run>
static void ForEachDraw(DrawnSection::Chunk& chunk, Run&& run) {
    using Selected = Vulkan::Rasterizer::SelectedPipeline;
    const bool all = FetchesAll();
    const u64 lines = chunk.count != 0 && chunk.jobs[0].selected && chunk.jobs[0].selected->pipeline ? LinesOfAPipeline(*chunk.jobs[0].selected->pipeline) : 0;
    const auto ask = [](const void* at, size_t bytes) {
        const auto from = reinterpret_cast<uintptr_t>(at);
        for (uintptr_t line = from & ~uintptr_t{63}; at && line < from + bytes; line += 64) _mm_prefetch(reinterpret_cast<const char*>(line), _MM_HINT_T0);
    };
    const auto third_next = [&](u32 at) { // the selection's first two lines
        if (at < chunk.count) ask(chunk.jobs[at].selected.get(), 128);
    };
    const auto second_next = [&](u32 at) { // they are there: its stages, its pipeline, its registers
        if (at >= chunk.count) return;
        const SectionDraw& job = chunk.jobs[at];
        ask(job.delta.data(), std::min<size_t>(job.delta.size() * sizeof(u32), 512));
        const Selected* const chosen = job.selected.get();
        if (!chosen) return;
        const auto spans = Vulkan::SpansOf(chosen->present);
        ask(chosen->stages.data(), spans.front * sizeof(chosen->stages[0]));
        if (spans.count != 0) ask(&chosen->stages[spans.from], spans.count * sizeof(chosen->stages[0]));
        if (!all) return;
        if (chosen->has_vertices) ask(&chosen->vertices, 128);
        if (const char* const pipeline = reinterpret_cast<const char*>(chosen->pipeline)) {
            for (u64 left = lines; left != 0; left &= left - 1) Common::FetchRead(pipeline + 64 * std::countr_zero(left));
        }
    };
    const auto next = [&](u32 at) { // those as well: the user data behind the stages, this recorder's infos behind the pipeline
        if (at >= chunk.count || !all) return;
        const Selected* const chosen = chunk.jobs[at].selected.get();
        if (!chosen) return;
        for (u32 left = chosen->present & ((1u << Shader::MaxStageTypes) - 1); left != 0; left &= left - 1) {
            const auto& stage = chosen->stages[std::countr_zero(left)];
            ask(stage.flattened.data(), std::min<size_t>(stage.flattened.size() * sizeof(u32), 512));
        }
        if (chosen->has_vertices && chosen->vertices.count > 7) ask(reinterpret_cast<const char*>(&chosen->vertices) + 128, std::min<size_t>((chosen->vertices.count - 7) * sizeof(AmdGpu::Buffer), 256));
        if (chosen->pipeline) Vulkan::GraphicsPipeline::AskStages(chosen->pipeline);
    };
    third_next(1), third_next(2);
    for (u32 i = 0; i < chunk.count; ++i) {
        third_next(i + 3);
        second_next(i + 2);
        next(i + 1);
        run(chunk.jobs[i]);
    }
}

void Liverpool::RecordSectionChunk(SectionSlot& slot, void* taken, RecorderState& state, Vulkan::Rasterizer& view, u32 who) {
    auto& s = *sections;
    auto& chunk = *static_cast<DrawnSection::Chunk*>(taken);
    auto& native = *view.Native();
    const u64 since = s.log ? __rdtsc() : 0;
    [[maybe_unused]] const u64 log_from = JOB_LOG_NOW(); // DIAG-SGT-522
    const u32 count = chunk.count;
    RYTY_DELAY(1); // DIAG-SGT-522
    native.BeginChunk(chunk.number);
    ForEachDraw(chunk, [&](SectionDraw& job) { RunSectionDraw(job, state, view, true); });
    RYTY_DELAY(2);
    const auto range = native.EndChunk(); // published, and as it began
    if (s.log) {
        Add(s.counts[who].draws, count);
        Add(s.counts[who].ticks, __rdtsc() - since);
    }
    JOB_LOG(Chunk(who, count, log_from)); // DIAG-SGT-522
    s.recorded.fetch_add(count, std::memory_order_release);
    slot.section.Finish(chunk, range.ring, range.from, range.to); // neither it nor what this recorder noted is touched again
}

static Vulkan::NativeRenderer::SectionReplay ReplayOf(DrawnSection& section) {
    return {.section = &section,
            .wait_chunk = [](void* at, u32 number, Vulkan::CommandRing*& ring, u64& from, u64& to) {
                const auto* const chunk = static_cast<DrawnSection*>(at)->WaitChunk(number);
                if (!chunk) return false;
                ring = static_cast<Vulkan::CommandRing*>(chunk->ring);
                from = chunk->from;
                to = chunk->to;
                return true;
            },
            .replayed = [](void* at) { static_cast<DrawnSection*>(at)->Replayed(); },
            .wait_before = [](void* at, u32 number) { static_cast<DrawnSection*>(at)->WaitBefore(number); }};
}

/// The main recorder, waiting for the next draws of a section it records alone.
struct Liverpool::AloneWait {
    std::chrono::steady_clock::time_point since{}; ///< the first look that found nothing
    bool handed{};
};
/// As the pipe does when it has run dry: a held label may be the very thing the game waits for, and the command thread may be
/// waiting for a compile. Not at once: a submission breaks the pass, and mostly the next draws are just being decoded.
void Liverpool::WaitForMore(AloneWait& wait) {
    using namespace std::chrono_literals;
    const Common::WaitTime waited{Common::thread_waits.recorder_alone};
    draw_pipe->BetweenDraws();
    const auto now = std::chrono::steady_clock::now();
    if (wait.since == std::chrono::steady_clock::time_point{}) wait.since = now;
    if (now - wait.since > 150us && !std::exchange(wait.handed, true)) {
        rasterizer->FlushDeferredFences();
        Vulkan::CommandRing::PublishThread();
    }
    if (now - wait.since > 2ms) {
        std::this_thread::sleep_for(100us); // the compiler may want the core
    } else {
        std::this_thread::yield();
    }
}

void Liverpool::RunSection(SectionSlot& slot) { // the main recorder: one job of the pipe
    using Way = DrawnSection::Way;
    auto& s = *sections;
    auto& mine = s.counts[0];
    auto& section = slot.section;
    auto& native = *rasterizer->Native();
    if (s.report_due.load(std::memory_order_acquire) == 1) {
        s.native_report = native.SectionReport(1.0);
        s.report_due.store(2, std::memory_order_release);
    }
    const u64 before_open = s.log ? __rdtsc() : 0;
    const bool shared = !section.EndedWithin(1) && native.OpenSection(ReplayOf(section)); // false: nothing is open
    if (shared) {
        TELL_FIRST(Shared, "section shared by the recorders");
    } else {
        TELL_FIRST(Alone, "section the main recorder records alone");
    }
    section.Begin(shared ? Way::Shared : Way::Alone);
    const u32 number = s.begun.load(std::memory_order_relaxed); // only this thread counts it up
    s.begun_slots[number % Sections::Slots].store(&slot, std::memory_order_relaxed);
    s.begun.store(number + 1, std::memory_order_release);
    s.begun.notify_all();
    if (shared) {
        native.JoinSection();
        if (s.log) Add(mine.open_ticks, __rdtsc() - before_open);
        u32 draws = 0;
        auto since = std::chrono::steady_clock::now();
        u32 looks = 0;
        u64 look_from = Common::WaitClock();
        // The command thread may be waiting for something only this thread does: then the section ends here.
        const auto stop = [&] {
            if ((++looks & 63) != 0) return false;
            return draw_pipe->HasUrgent() || std::chrono::steady_clock::now() - since > std::chrono::microseconds{200};
        };
        while (auto* const chunk = section.TakeOrCut(stop)) {
            Common::AddWait(Common::thread_waits.recorder_chunk, (Common::WaitClock() - look_from) * u64(looks != 0));
            draws += chunk->count;
            RecordSectionChunk(slot, chunk, *recorder, *rasterizer, 0);
            since = std::chrono::steady_clock::now();
            look_from = Common::WaitClock();
            looks = 0;
        }
        const u64 from = s.log ? __rdtsc() : 0;
        const u32 chunks = section.WaitRecorded();
        if (s.log) Add(mine.wait_ticks, __rdtsc() - from);
        if (s.log) Common::AddWait(Common::thread_waits.recorder_ends, __rdtsc() - from);
        std::array<u32, DrawnSection::MaxChunksCount> chunk_draws{};
        u32 all = 0;
        for (u32 i = 0; i < chunks; ++i) {
            chunk_draws[i] = section.DrawsOf(i);
            all += chunk_draws[i];
        }
        const u64 before_close = s.log ? __rdtsc() : 0;
        native.CloseSection(all, all - draws, {chunk_draws.data(), chunks});
        if (s.log) Add(mine.close_ticks, __rdtsc() - before_close);
        TELL_FIRST(Closed, "shared section handed over");
        if (s.log) Add(mine.sections, 1);
    } else {
        Add(mine.alone, 1);
    }
    bool rest = false;
    AloneWait wait;
    while (auto* const chunk = section.TakeAlone([&] { WaitForMore(wait); })) {
        wait = {};
        if (shared && !std::exchange(rest, true)) Add(mine.cut, 1);
        const u32 count = chunk->count;
        ForEachDraw(*chunk, [&](SectionDraw& job) {
            RunSectionDraw(job, *recorder, *rasterizer, false);
            draw_pipe->BetweenDraws();
        });
        section.Through(*chunk);
        s.recorded.fetch_add(count, std::memory_order_release);
    }
    section.Leave(); // the command thread may use it again from here on
}

void Liverpool::HelpWithSections(u32 who) {
    auto& s = *sections;
    const std::string name = fmt::format("shadGT:GpuRecorder{}", who + 1);
    Common::SetCurrentThreadName(name.c_str());
    VideoCore::BufferCache::MarkRecorderThread();
    Common::SamplingProfiler::RegisterCurrentThread(who == 1 ? "GpuRecorder2" : who == 2 ? "GpuRecorder3" : "GpuRecorder4");
    Common::GuestClock::MarkGpuCommandThread(); // its waits for a compile hold the clocks, too
    Common::NativeThreadPriority priority;      // as the main recorder, which waits for this one
    const auto update_priority = [&] {
        priority.Update(Vulkan::NativeModeRequested() && Common::NativeCpuPriorityRequested());
    };
    update_priority();
    Common::PreferPerformanceCores();
    const Common::RecorderMutex::Private own_mutex; // its view's is its own
    Vulkan::t_recorder_slot = who;
    Vulkan::Rasterizer& view = rasterizer->RecorderView(who);
    recording_view = reinterpret_cast<std::uintptr_t>(&view) - reinterpret_cast<std::uintptr_t>(rasterizer);
    RecorderState& state = *s.states[who];
    recorder_state = &state;
    s.ids[who].store(std::this_thread::get_id(), std::memory_order_release);
    for (u32 seen = 0;;) {
        const u32 now = s.begun.load(std::memory_order_acquire);
        if ((now & ~Sections::Stop) == seen) {
            if ((now & Sections::Stop) != 0) return;
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds{100};
            for (u32 turns = 0; s.begun.load(std::memory_order_acquire) == now;) {
                const u32 worth = Common::LightPause(s.begun, now);
                if (((++turns & 63) == 0 || worth > 1) && std::chrono::steady_clock::now() >= until) {
                    update_priority();
                    s.begun.wait(now, std::memory_order_acquire);
                }
            }
            continue;
        }
        SectionSlot& slot = *s.begun_slots[seen % Sections::Slots].load(std::memory_order_relaxed);
        seen = (seen + 1) & ~Sections::Stop;
        ApplyVersioned(slot.base, state.regs, state.versions); // also of one the main recorder takes alone
        SetExtents(state, slot.cb_extent, slot.db_extent);
        if (slot.section.Join() == DrawnSection::Way::Shared && who <= slot.helpers) {
            bool joined = false;
            while (auto* const chunk = slot.section.Take()) {
                // Only now: the main recorder cannot go on before this chunk is recorded.
                if (!std::exchange(joined, true)) view.Native()->JoinSection();
                RecordSectionChunk(slot, chunk, state, view, who);
            }
            if (joined) Vulkan::NativeRenderer::LeaveThread();
            if (s.log) Add(joined ? s.counts[who].sections : s.counts[who].late, 1);
        }
        slot.section.Leave();
    }
}

bool Liverpool::IsSectionHelper(std::thread::id id) const noexcept {
    if (!sections) return false;
    for (u32 who = 1; who < sections->recorders; ++who) {
        if (sections->ids[who].load(std::memory_order_acquire) == id) return true;
    }
    return false;
}

// Start, frame, stop.

void Liverpool::MakeSections() {
    const u32 asked = Common::RecordersAsked();
    if (asked < 2) {
        if (const char* const more = std::getenv("SHADGT_RECORDERS"); more && std::strtoul(more, nullptr, 10) > 1) {
            LOG_WARNING(Render, "PERF-SGT-516 (SHADGT_RECORDERS): one recorder, because a headset is asked for");
        }
        return;
    }
    sections = new Sections;
    // Never wait for the main recorder while it waits in a section for more.
    draw_pipe->SetFullHook([this] { EndSection(SectionCut::Behind); });
    // Nor stand still for a compile with a section open: what stands behind it would wait as well. (This is the command thread.)
    Common::GuestClock::SetBeforeCompile(
        [](void* with) noexcept { static_cast<Liverpool*>(with)->EndSection(SectionCut::NoPipeline); }, this);
    sections->recorders = std::min(asked, Vulkan::MaxRecorders);
    const char* const env = std::getenv("SHADGT_RECORDERS");
    for (const char* at = env; at; at = std::strchr(at, ',')) { // "3,1", "3,2,1"
        if (*at == ',') ++at;
        const u32 count = std::clamp(u32(std::strtoul(at, nullptr, 10)), 1u, sections->recorders);
        if (!std::ranges::contains(sections->arms, count) && sections->arms.size() < FrameTurns::MaxArms) sections->arms.push_back(count);
    }
    std::ranges::sort(sections->arms);
    const u32 arms = u32(sections->arms.size());
    sections->in_turns = arms > 1;
    sections->turns = FrameTurns{arms, 16};
    sections->pairs = TurnPairs{16, arms};
    const char* const log = std::getenv("SHADGT_RECORDERS_LOG");
    sections->log = log && log[0] == '1';
    if (const char* const lead_env = std::getenv("SHADGT_DRAW_PIPE_LEAD"); lead_env && *lead_env) {
        sections->lead = lead.most[0] == 0 ? 1u << 20 : std::max(lead.most[0], 64u);
    }
    if (const char* const own = std::getenv("SHADGT_RECORDERS_LEAD"); own && *own) {
        sections->lead = std::clamp(u32(std::strtoul(own, nullptr, 10)), 64u, 2048u); // (the pipe holds 4,096 jobs)
    }
    sections->lead_alone = lead.most[0];
}

void Liverpool::StartSections() { // at the first draw: the renderer is made by now
    auto& s = *sections;
    SyncRecorder("sections");
    const auto why = [&]() -> const char* {
        if (!Vulkan::NativeModeRequested()) return "there is no native renderer";
        if (!Common::BindlessOn()) return "there is no bindless";
        if (draw_pipe->HasStage()) return "the buffer stage is on";
        if (early_fences_mode || early_fences_pending) return "early fences are on";
        if (Vulkan::NativeRenderer::PreparedOn()) return "prepared draws are on";
        if (Vulkan::Rasterizer::RepeatsDraws()) return "repeated draws are on";
        if (!StateVersionsOn() || !KeepPassOn()) return "SHADGT_STATE_VERSIONS or SHADGT_KEEP_PASS is off";
        if (!Common::PerfFeatureEnabled(62) || !Common::PerfFeatureEnabled(65)) return "PERF-047 or PERF-050 is off";
        if (const char* const native = rasterizer->Native()->WhyNoSections()) return native;
        return rasterizer->MakeRecorderViews(s.recorders) ? nullptr : "the renderer cannot be seen at a second address";
    }();
    if (why) {
        s.state = Sections::State::Refused;
        Common::recorders_refused = true;
        LOG_WARNING(Render, "PERF-SGT-516 (SHADGT_RECORDERS): one recorder, because {}", why);
        return;
    }
    s.smooth_mirror = rasterizer->Native()->SmoothsMirror();
    for (auto& slot : s.slots) slot = std::make_unique<SectionSlot>();
    for (u32 who = 1; who < s.recorders; ++who) {
        s.states[who] = std::make_unique<RecorderState>();
        s.states[who]->versions.last = RegVersions::NewSpace();
        s.states[who]->versions.Touch(RegVersions::All);
    }
    for (u32 who = 1; who < s.recorders; ++who) {
        s.helpers.emplace_back([this, who] { HelpWithSections(who); });
        while (s.ids[who].load(std::memory_order_acquire) == std::thread::id{}) std::this_thread::yield();
    }
    s.state = Sections::State::Running;
    LOG_WARNING(Render, "PERF-SGT-516 (SHADGT_RECORDERS): long passes are recorded by {} threads together{}, {} draws ahead", s.recorders,
                s.in_turns ? fmt::format(", in turns of 16 frames of {}", fmt::join(s.arms, ", ")) : std::string{}, s.lead);
}

/// One that found nothing to decode, at a wait that is not over, takes under a microsecond.
[[gnu::noinline]] void Liverpool::NoteLook(u64 ticks) noexcept {
    if (ticks < 2048) polled += ticks;
}

/// What the renderer's threads have waited for one another, in all: the names are ThreadLoads::WaitNames.
std::array<u64, 10> Liverpool::WaitsOf() {
    const auto& w = Common::thread_waits;
    const auto read = [](const std::atomic<u64>& sum) { return sum.load(std::memory_order_relaxed); };
    const auto kept = [](KeepClose& keep, double& sum) { return u64((sum += keep.Take().us) * TicksAUs()); };
    return {kept(lead.keep, sections->kept[0]) + kept(sections->keep, sections->kept[1]), polled, read(w.decoder_drain),
            read(w.recorder_dry), read(w.recorder_chunk), read(w.recorder_ends), read(w.recorder_alone), read(w.recorder_ring),
            read(w.commands_dry), read(w.commands_chunk)};
}

void Liverpool::SectionFrame() {
    auto& s = *sections;
    s.frame = frames_decoded;
    const auto now = std::chrono::steady_clock::now();
    s.on_frames += s.on; // the one that just ended
    const u32 arm = s.in_turns ? s.turns.Begin(frames_decoded, now) : 0;
    if (const bool plain = Vulkan::NativeRenderer::PlainDisplay(); plain != s.plain_display) {
        EndSection(SectionCut::Display);
        s.plain_display = plain, s.target_marks = ~0u, s.cb_extent = {}; // (its targets are looked at anew)
    }
    const u32 together = s.in_turns ? s.arms[arm] : s.recorders;
    if (s.on && together != s.together) EndSection(SectionCut::Turn);
    s.together = together;
    const bool on = together > 1;
    if (lead.count < 2) lead.now = on && s.lead_alone != 0 ? std::max(s.lead / 2, s.lead_alone) : s.lead_alone; // PERF-SGT-549
    if (on != s.on) {
        EndSection(SectionCut::Turn);
        if (on) {
            s.since.MarkAll(); // RecordDraw took marks without telling
            s.target_marks = ~0u;
            s.pass_draws = s.run = 0;
        } else {
            PayMain();
        }
        s.on = on;
    }
#ifdef _WIN32
    if (s.log && s.in_turns && frames_decoded % 16 == 0 && frames_decoded >= 16) {
        s.loads.TurnEnded(u32((frames_decoded - 1) / 16 % s.arms.size()), 16, WaitsOf());
    }
#endif
    if (s.in_turns) {
        s.pairs.Begin(frames_decoded, now);
        if (const auto arms = s.turns.Take(now, std::chrono::seconds{10})) {
            const auto pairs = s.pairs.Take();
            const auto& one = (*arms)[0];
            for (u32 i = 1; i < s.arms.size(); ++i) {
                const auto& several = (*arms)[i];
                LOG_WARNING(Render, "PERF-SGT-516 turns in 10 s: ms a frame (frames): {} {:.3f} ({}), {} {:.3f} ({}); "
                                    "difference {:+.3f} +- {:.3f} over {} pairs of turns; turns with a hitch {} and {}",
                            s.ArmName(0), one.Mean(), one.frames, s.ArmName(i),
                            several.Mean(), several.frames, pairs[i].difference, pairs[i].error, pairs[i].pairs, pairs[0].hitches,
                            pairs[i].hitches);
            }
#ifdef _WIN32
            for (u32 i = 0; s.log && i < s.arms.size(); ++i) {
                LOG_WARNING(Render, "PERF-SGT-516, processor time, ms a frame, {}: {}", s.ArmName(i), s.loads.Tell(i, TicksAUs() * 1000));
                if constexpr (Common::CountsWaits) {
                    LOG_WARNING(Render, "PERF-SGT-516, waiting, ms a frame, {}: {}", s.ArmName(i), s.loads.TellWaits(i, TicksAUs() * 1000));
                }
            }
#ifndef RYGT_REPLAY // (it counts a flight as a whole)
            if (s.log) s.loads.Begin();
#endif
#endif
        }
    }
    if (!s.log) return;
    if (s.told == std::chrono::steady_clock::time_point{}) {
        s.told = now;
        s.on_frames = 0;
    }
    if (now - s.told >= std::chrono::seconds{10}) {
        s.report_due.store(1, std::memory_order_release); // the next section answers
        s.told += std::chrono::hours{24};
        return;
    }
    if (s.report_due.load(std::memory_order_acquire) != 2) return;
    s.report_due.store(0, std::memory_order_relaxed);
    const double frames = double(std::max<u64>(std::exchange(s.on_frames, 0), 1)); // (not those of one recorder in between)
    const double ticks_a_us = TicksAUs();
    const auto taken = [](std::atomic<u64>& counter) { return double(counter.exchange(0, std::memory_order_relaxed)); };
    std::string text;
    for (u32 who = 0; who < s.recorders; ++who) {
        auto& c = s.counts[who];
        const double draws = taken(c.draws), ticks = taken(c.ticks), late = taken(c.late);
        text += fmt::format(" [{}] {:.0f} draws, {:.2f} us each, {:.1f} sections", who, draws / frames,
                            draws != 0 ? ticks / draws / ticks_a_us : 0.0, taken(c.sections) / frames);
        if (who != 0) text += fmt::format(", too late {:.1f};", late / frames);
        if (who == 0) {
            text += fmt::format(", waits at their ends {:.3f} ms, alone {:.1f}, cut {:.2f}, opening them {:.3f} ms, closing {:.3f} ms;",
                                taken(c.wait_ticks) / ticks_a_us / 1000 / frames, taken(c.alone) / frames, taken(c.cut) / frames,
                                taken(c.open_ticks) / ticks_a_us / 1000 / frames, taken(c.close_ticks) / ticks_a_us / 1000 / frames);
        }
    }
    std::string cuts;
    for (size_t i = 1; i < s.cuts.size(); ++i) {
        if (const u64 count = std::exchange(s.cuts[i], 0)) cuts += fmt::format(" {} {:.1f},", CutNames[i], count / frames);
    }
    LOG_WARNING(Render, "PERF-SGT-516, a frame ({:.0f} frames): sections {:.1f}, draws in them {:.0f}, others {:.0f}, no free place {:.2f}; "
                        "recorders{} ended by{}",
                frames, std::exchange(s.opened, 0) / frames, (s.pushed - std::exchange(s.told_draws, s.pushed)) / frames,
                std::exchange(s.ordinary, 0) / frames, std::exchange(s.no_slot, 0) / frames, text, cuts);
    std::string away;
    for (size_t i = 1; i < s.away.size(); ++i) {
        if (const u64 count = std::exchange(s.away[i], 0)) away += fmt::format(" {} {:.1f},", CutNames[i], count / frames);
    }
    LOG_WARNING(Render, "PERF-SGT-516, a frame, draws turned away because of{}", away);
    LOG_WARNING(Render, "PERF-SGT-516, the renderer, over these {:.0f} frames: {}", frames, s.native_report);
    s.told = now;
}

void Liverpool::StopSections() noexcept { // the pipe is gone: nobody begins a section any more
    if (!sections) return;
    sections->begun.fetch_or(Sections::Stop, std::memory_order_release);
    sections->begun.notify_all();
    sections->helpers.clear(); // joins them
    delete std::exchange(sections, nullptr);
}

} // namespace AmdGpu
