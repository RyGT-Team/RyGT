# Several recorders (PERF-SGT-516)

`SHADGT_RECORDERS=2` to `4` lets several threads of the renderer record a game's long passes together; the launcher's
Renderer list calls it "Native (Multithreaded)". Without it there is one recorder, as before. It needs the native renderer,
bindless and an NVIDIA or AMD card. In GT Sport it works in races, where the command thread chooses the pipelines. In a headset,
or with the UI drawn at screen resolution (`SHADGT_UI_HIRES`; GT Sport on a screen filled from its 16:9 picture has that too), there is one recorder. When something stands in its way the log says what: `PERF-SGT-516 (SHADGT_RECORDERS): one recorder,
because ...` (`MakeSections`, `StartSections` and `NativeRenderer::WhyNoSections`).

On AMD GPUs (`PERF-SGT-606`), `FIX-SGT-573` submits graphics work at most every 64 commands (`SHADGT_BATCH_COMMANDS`). Shared passes still
record their chunks in parallel across recorders, while `OpenSection` and `CloseSection` rotate secondary command lists at
chunk boundaries (`SectionBatchPlan`, `section_batch.h`) and submit each sub-batch separately so no Vulkan submission
exceeds the configured batch limit; `SHADGT_BATCH_AUDIT=1` (on by default in Diagnostics builds) verifies actual
commands per submission. One recorder remains the default everywhere.

One recorder is the default everywhere; several are the player's choice. The launcher's lists advise against them with 6
cores or fewer: the game already fills those, and players with 6 cores fell from about 50 to 30 fps when one renderer
thread took a core for itself (FIX-GT7-165). Not measured there with several recorders.

Measured on 30 Dec 2026 with a Ryzen 7 7745HX (8 cores) and an RTX 4070 Laptop, GT7 at SUGO in the rain with 12 cars, one
drive each with a fixed number: 11.81 ms a frame with `development` before this, 9.67 ms with one recorder, 9.18 ms with
three. Two starts of one version differ by up to 0.4 ms. Comparing by turns (`SHADGT_RECORDERS=3,1`) is finer but not the
same as fixed numbers: a turn's change ends a shared pass, all registers count as changed, a helper comes back with cold
caches, and the turns of one recorder keep what several need.

**GT Sport: experimental.** One race on the same PC, by turns: 9.69 ms a frame with one recorder, 0.25 ms more with two or
three. The main recorder works only some 5.4 ms a frame there and the command thread 5.3, so neither sets the pace. What
does has not been measured yet.

## The threads

| Thread | Work |
|---|---|
| `shadGT:GpuCommandProcessor`, the command thread | reads the game's commands, chooses pipelines, cuts passes into chunks |
| `shadGT:GpuRecorder`, the main recorder | everything as before, and its share of the long passes |
| `shadGT:GpuRecorder2` to `4`, the helpers | chunks of long passes, nothing else |
| `shadGT:VkCommands`, the Vulkan thread | runs what the recorders recorded, in the order of the command thread |

## How a pass is shared

1. The command thread counts plain draws in a row that go into the same targets. After 32 of them, or 48 if the pass was
   that long the last time, it opens a **section** (`Liverpool::OpenSection`). What ends one is in `SectionCut`.
2. It puts the draws into chunks of 16. A chunk starts with the registers that changed since the section was opened, so
   every recorder can begin with any chunk.
3. The main recorder joins in, the helpers take the next chunk that nobody has (`DrawSection`, `draw_section.h`). Each one
   records through its own view of the renderer: the same object at a second address, with some pages of its own
   (`common/object_views.h`, `NativeRenderer::MakeRecorderViews`).
4. Copies and uploads a draw needs go into the **prologue**, a list that runs before the pass.
5. The Vulkan thread plays the chunks in their order, whoever recorded them (`OpenSection` in
   `vk_rasterizer_native_section.cpp`).
6. `CloseSection` brings the helpers' notes together: what was used, what should be made later.

## Rules

- **Order is decided on the command thread.** Recorders only fill in; no waits or order rules between them. The one
  exception is `SectionAlone`: a draw that reads what the pass itself draws waits for the chunks before its own.
- **Nothing writes the game's buffers inside a section,** and no region of memory is made or replaced there. Such wishes
  are noted and carried out in `CloseSection`.
- **Whoever waits for the main recorder never waits for the command thread as well.** `TakeOrCut` ends the section
  instead, and the main recorder records the rest alone.
- Everything works for any number of recorders up to `MaxRecorders`; nothing knows of "two" or "three".
- With one recorder no section exists, and `Liverpool::RecordJob` goes the way it went before.

## Switches

| Switch | Effect |
|---|---|
| `SHADGT_RECORDERS=3` | three recorders |
| `SHADGT_RECORDERS=3,2,1` | takes turns of 16 pictures and writes the difference to the log every 10 seconds |
| `SHADGT_RECORDERS_LOG=1` | what a draw costs on each recorder, how long the threads wait, why sections end |
| `SHADGT_RECORDERS_LEAD` | how many draws of a long pass the command thread may be ahead (512) |
| `SHADGT_SHARE_DISPLAY` | whether the HUD and a shadow map are shared too |
| `SHADGT_REPEAT_DRAWS` | the short way for draws that change little (2 with several recorders) |

To measure, use the turns and not two starts of the game: two starts of the same build differ by more than most changes.

## The offline replay (DIAG-SGT-522)

Built only with the CMake option `RYGT_REPLAY=ON`, never for a package. It records a stretch of GT7 and plays it through the
real renderer without the game, so that one recorder and several can be compared picture by picture.

1. Start GT7 with such a build and `SHADGT_OFFLINE_RECORDER=1`. `Ctrl+Shift+F9` in a race records a series of pictures;
   `ryty-replay record <folder>` has to run beside it and saves the game's memory.
2. `ryty-replay long <folder> --recording <series> --recorders 3 --flight 2` plays it at full speed; `study` compares one
   recorder with three. The head of `renderer/ryty_gpu/tools/replay.cpp` lists all of it.

**Recordings hold several GB of game data. Never commit them or attach them anywhere.**

The replay shows whether pictures are right and what a draw costs. It does not run GT7's own threads, so it cannot show how
a frame's time in the game follows from that: only a drive can.
