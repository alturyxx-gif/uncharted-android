# Uncharted Android: optimization scan (2026-12-21)

Scan of `claude/project-thread-xamf2z` (f2111b7, s25-perf + the 3 renderer commits). Five parallel
reviewers (record/submit, draw prep + shaders, GPU side on Adreno/Turnip, caches + memory + AOT
runtime, waits + pacing + Android defaults), then each top item checked against the source here.
Read-only: no code changed, nothing built, nothing run on the phone. Items already in
`docs/RENDERER_CPU_RESULTS.md` (dedupe compare, register checksum, copy audit) and the accepted
recorder/pipe parking are not repeated.

Legend: **[src]** = confirmed by reading the source on this branch. **[phone]** = gain can only be
known from a phone capture. **[env]** = testable with `env-u3.txt` / launcher, no rebuild.

## 0. Free checks on data AL already has (no phone, no build)

These decide the order of everything below. All from `out/aot-phone-profile/u3-museum-aot-renderer-waits/`.

1. `window-summary.json`: `host_copies_wait_ns`, `copy_threads_wait_ns`, `pipe_drain_ns` per frame
   (items B3, A2).
2. `report-thread-symbols.csv`: share of `bb:DrawPrep*` + `bb:DrawScan` (A3), of
   `Shader::(anon)::Execute` / `RunSrtWalkerInterpreted` on GpuComm (B2), of the TLS resolver
   symbol (B10), of `bb:window` (B13).
3. `report-addresses.csv` + the matching archived ELF: GpuComm samples on the WFE inside
   `DrainDrawPipe` (A2).
4. `game.log`: the "Present pacing: ..., refresh X ms" line. 8.3 ms means the panel runs at 120 Hz
   during a 30 FPS game (B12).

## A. Phone A/Bs with existing switches (no code change)

| # | What | Switch | Risk | Why it might pay |
|---|---|---|---|---|
| A1 | GMEM (binned) rendering on the A830 | `TU_A8XX_GMEM=1` (then `TU_DEBUG=gmem` as upper bound) | High (hangs) | Biggest GPU power lever available |
| A2 | Stage A drain without the 50 us WFE spin | `BB_DRAIN_SPIN_US=0` | Low | Last Android spin the wait change left on |
| A3 | Fewer draw-prep workers at the 30 cap | `BB_PREP_WORKERS=0/1/2` vs default 4; `BB_PREP_COMPUTE=0` | Low | Duplicate work on idle cores |
| A4 | Display scales instead of the GPU | `BB_SWAPCHAIN_SIZE=960x540` | Med | Present pass runs at panel size |
| A5 | Fewer mid-frame submits | `BB_MIDFRAME_FLUSH=20/30` + `BB_STREAM_REUSE_CHECK=1` | Med | G2-tuned default, ~18 submits a frame |
| A6 | Attribute VkRecorder's memmove | toggle `0x80000` (PoolSmallCopies) for half the window | None | Settles "Turnip or port copies" |
| A7 | Measure in profiler mode 4, not 2 | `BB_PROFILE=4` vs 2, same scene | None | Detailed mode adds TLS calls + GPU timestamps |

**A1. GMEM on the A830.** [src] `android/scripts/port-arm64/patches/mesa-0025-a8xx-sysmem-by-default.patch`
makes `use_sysmem_rendering` return true for every `chip == 8` unless `TU_A8XX_GMEM=1` or
`TU_DEBUG=gmem`. The patch text says the hangs were seen on the A825 and "reports from the A840
look the same"; the A830 itself is not named as tested. In sysmem every depth test, blend and
attachment write goes to DRAM; binning keeps them on chip. It also means the PC load/store work
(`BB_OVERWRITE_LOADS`, store drops) saves almost nothing on the phone today.
Risk: hangs (KGSL recovery 0013 can hide them, so grep logcat for kgsl faults); patch 0026's IB
alias workaround is described as sysmem-only. No image-quality risk.
Measure: capped ABBA; GPU busy ms, GPU MHz, discharge W, logcat. If it holds, A4, B9 and the
depth/stencil pass breaks (profiling.md "Pass resumes") become worth more. [phone]

**A2. `BB_DRAIN_SPIN_US=0`.** [src] `vk_draw_pipe.h:117-120` defaults to 50 on all platforms, while
the recorder (`vk_scheduler.cpp:631-635`) and stage B spins are 0 on Android. The park path below
the spin is the same one the stress harness passed with `BB_DRAIN_SPIN_US=0`. GpuComm rose
32.5 → 34.7% in the accepted A/B, consistent with drain cost landing on stage A (not proven).
Watch `pipe_drain_ns`, GpuComm samples, P99. If it holds, make 0 the Android default. [env][phone]

**A3. Draw prep at the cap.** [src] `vk_draw_prep.cpp:56-63`: `Available()/2` = 4 SCHED_IDLE workers
+ scanner on the S25, sized for uncapped desktops. Each prepared draw replays registers three
times (stage A, scanner, worker) and runs the SRT walk twice. SCHED_IDLE doesn't stop those cores
from clocking up. Could go either way: stage B saves work from prepared sharps. Compare summed
CPU-s, per-thread CPU, `prep_hit/miss/late`, P99, discharge W. `BB_PREP_COMPUTE=0` separately:
compute prep (vk_draw_prep.cpp:438-560) is discarded in steady state because `GetComputePipeline`
recomputes everything; watch for new GPU-thread compiles. [env][phone]

**A4. `BB_SWAPCHAIN_SIZE=960x540`.** [src] `present_rotate_pass.cpp:121` clears the whole swapchain
(loadOp CLEAR) then draws the 16:9 rect; unrotated path clears + blits (`vk_presenter.cpp:1064-1071`).
Repo comment at `vk_presenter.cpp:1232-1236`: a screen-sized pass cost 0.48 ms/frame on the S25.
Only worth it if `adb shell dumpsys SurfaceFlinger` shows DEVICE (not CLIENT) composition for the
scaled layer; on the G2 it was CLIENT and the gain was ~0 (patch 0171). Visual check needed
(display scaler vs bilinear, overlay text scaled). [env][phone]

**A5. `BB_MIDFRAME_FLUSH`.** `Launcher.java:1380` sets 10 for every game (G2 tuning). ~531 submits/s
in the museum (patch 0125); each submit ends with the ALL_COMMANDS → HOST_READ barrier (0098) and
`dynamic_state.Invalidate()`. A longer interval widens `StreamCopyReuse`'s per-tick window, so run
`BB_STREAM_REUSE_CHECK=1` at the new value. `BB_ADAPTIVE_FLUSH=1,3` is the other existing knob. [env][phone]

**A6. PoolSmallCopies.** [src] `buffer_cache.cpp:1907-1915` sends small guest copies to
`scheduler.RecordHostCopy`, which runs them on **VkRecorder**. Its comment says "the thread spins
for work anyway", which is no longer true on Android since `BB_RECORDER_SPIN_US=0`. So some of
VkRecorder's ~1,026 `__memmove_aarch64_nt` samples are likely the port's own copies into
write-combined staging, not Turnip (corrects RESULTS 3.2). `cli.py toggle 0x80000` mid-run: if
memmove samples move to the copy threads, that's the answer. Pair with `buffer_upload_bytes` /
`image_upload_bytes`. Diagnostic only. [env][phone]

**A7. Profiler mode.** `bb_profile.h:126-137` counters use a `static __thread` per TU, so every
host call (~1M/s), guest mutex op and sampler hit adds a TLS-resolver call in detailed mode, plus
per-pass GPU timestamps (`vk_gpu_profiler.cpp:83,115`). Sub-1% candidates (like the register
checksum) can't be separated from that. Run primary CPU/power A/Bs in mode 4, diagnostics in mode 2.

## B. Code changes, ranked (expected gain x confidence, then risk)

**B1. Skip `NoteGuestReads` when its only consumer is off.** [src] Low risk.
`vk_rasterizer.cpp:825-870` (called per stage per draw at :1295; index/indirect notes at
:1311-1320) reads every buffer and image sharp, calls `memory->ClampRangeSize` (into libmain) and
pushes/merges into `pending_reads`. The only reader is `PendingGuestRead` (:872), called only from
`ScalarCopyAheadHLE` (`vk_shader_hle.cpp:511`), which returns at once unless
`BB_SCALAR_COPY_AHEAD=1` (opt-in since 0131, set nowhere in launcher or env files). Change: gate
the whole note path on that same flag. Image bounds are oversized on purpose, so `ClampRangeSize`
often misses its fast path and takes `read_lock` + binary search. Gain: unknown, guess a few % of
GpuComm. Measure: GpuComm samples in `NoteGuestReads`, `NotePendingGuestRead`,
`runtime_memory_clamp`. [phone for size]

**B2. Cheaper SRT walker interpreter (ARM64 only).** [src] Low-med risk.
The "shader interpreter" on GpuComm is not GCN emulation: it's the ARM64 interpreter for the
small x86 resource-walker routines (patch 0010, `shader_recompiler/ir/passes/srt_interp.cpp`).
It runs per stage per draw on a prep worker and again on GpuComm (`vk_pipeline_cache.cpp:694` /
:1600), and per compute dispatch; ~200k walks/s in U3 (patch 0169). Results can't be cached: the
inputs are guest memory rewritten every frame. Two changes:
- Lower common op shapes at `Prepare()` (pointer load + mask as one op; scattered
  `mov r10d,[base+a]; mov [rsi+b],r10d` pairs on one base as one Gather op with an offset table),
  keeping the per-pair fallback after a fault, as `Copy` already does.
- `g_walks.fetch_add` (:538) is one global RMW from GpuComm and up to 4 workers, used only to
  expire `zero_until`. Replace with a `cntvct_el0` deadline read only when an op has a nonzero
  `zero_until`.
Evidence: x86 microbench of the verbatim `Execute` (54-dword walker): 103 ns fused today, 27 ns
lowered; with 3 other walking threads 256-390 ns, the counter RMW alone 5 → 78-104 ns (VM with
hyperthreads, so not clean). `BB_SRT_CHECK=1` already cross-checks fused against pair-by-pair.
Gain: if `Execute` is X% of GpuComm, roughly 0.5-0.75X saved there, plus worker time. Measure with
`BB_SRT_STATS=1` (ops/walk) and samples in `Execute`. [phone for size]

**B3. Park instead of `sched_yield` spinning in host-copy waits.** [src] Medium risk (lost wakeup = hang).
`vk_scheduler.cpp:499-512` `WaitHostCopies` loops `yield()` until the recorder catches up;
`WaitDeferredSignals` (:465-497) loops `BbCopy::WaitAsync(); yield()`; `bbport_copy.cpp:79-99`
`WaitAll` likewise. Called at EOP/EOS, WriteData and submission ends. With nothing else runnable,
`yield` returns at once: full-speed spin plus a syscall a round. Same problem the accepted change
fixed for the recorder. Change: keep help-first, short spin, then park with a waiter flag using the
same seq_cst protocol as `DrawPipe::Drain`; writers notify only when the flag is set. Old desktop
profile: ~9% of the GPU thread, ~130 waits a frame (parallel_gpu.md "Second pass"). Check
`host_copies_wait_ns` first (section 0): 2-4 ms a frame would be 6-12% of a core. Stress-test
like the draw-pipe harness.

**B4. Skip rebinding the same pipeline.** [src] Medium risk.
`bindPipeline` is recorded unconditionally at `vk_rasterizer.cpp:3031, 3206, 3813, 3878`; no
last-bound tracking exists. U3's append shader 308607aa runs 30-65 back-to-back dispatches a
frame. Whether Turnip early-exits a same-pipeline bind is unverified (read `tu_CmdBindPipeline`);
if not, it re-emits program/shader state each time. Change: track last handle per bind point,
reset on new command buffer and at the ~18 other bind sites (blit, tile manager, shader HLE, skin
batch, scene resolution, fault manager, passes). One missed reset = wrong pipeline, so add a
counter first, then a toggle and a debug cross-check. Same idea, lower risk, for vertex/index
binds (`vk_rasterizer.cpp:4266-4310, 4482-4487`). [phone]

**B5. PGO for the Android renderer.** [src] Low risk.
`gpu/CMakeLists.txt:32-79` has `BB_PGO=generate|use`; `build_gpu_android.sh` never passes it.
Desktop: GPU-thread us/draw 7.58 → 7.35 with LTO+PGO (-3%, parallel_gpu.md "LTO and PGO").
Instrumented APK, play U1/U2/U3 scenes, merge, rebuild with `use` on top of oryon-1/-O3/LTO.
Expected ~2-4% of the port-code part of GpuComm and DrawRec. Pure build change, no behaviour change.

**B6. Notifies with no waiter (bionic futex).** Low risk, small gain (~0.5-2% of a core, estimate).
Bionic's `pthread_cond_signal/broadcast` make a futex syscall even with no waiter (reviewer's
reading of bionic; not checked on device). [src] Sites: `recorder_idle_cv.notify_all()` every time
the queue empties (`vk_scheduler.cpp:675`, only waiter is `SyncRecording`); `submit_cv.notify_one()`
on every guest submit (`liverpool.cpp:2682, 2712`, ~3k/s); `Publish` notifying while `sleeping`
is still true (`vk_draw_pipe.h:198-204`). Change: waiter flag/count under the existing mutex;
`sleeping.exchange(false)` in Publish.

**B7. Draw prep wakes every helper on every notify.** [src] Low-med risk (a missed wake only
means `prep_late`). `vk_draw_prep.cpp:240-250` (`Enqueue`) and the scanner use one cv with
`notify_all` for scanner + 4 workers, twice per guest submission (~100 a frame). Give the scanner
its own cv + `notify_one`; wake one worker per scanned buffer; keep `notify_all` for rebases and
compile assist. Overlaps A3: if A3 shows fewer workers is better, this matters less.

**B8. CP idle backoff grows past 50 us.** [src] Low risk. `liverpool.cpp:193-208` sleeps 50 us
repeatedly after 256 idle rounds (up to ~20k timer wakeups/s while waiting on a CPU-written label).
Grow to 100/200/250 us after N consecutive sleeps; park on existing wake paths for host-written
labels. Measure first with `BB_WAIT_STATS=1` ("backoff N yields, N sleeps").

**B9. Present: clear only the letterbox bars.** [src] Low risk, ~0.1-0.3 ms GPU/frame (estimate).
`present_rotate_pass.cpp:121` loadOp CLEAR over the full panel, then the rect is written again; in
sysmem that's a full-screen DRAM write. DONT_CARE + `vkCmdClearAttachments` on the two bar rects
(or a shader that writes black outside the rect). Similar tiny one: `pp_pass.cpp:201` clears a
target it fully overwrites. Independent of A4; moot if A4 wins.

**B10. Remaining dynamic-TLS lookups on hot paths.** Low risk, ~0.2-0.6 CPU-s/60 s (guess).
libbbgpu and libmain are dlopen'd, so each `thread_local` is a TLSDESC resolver call (661 samples
"all callers" in AOT_CPU_EFFICIENCY_PLAN). [src] `src/runtime_mutex.c:28-41`: every guest mutex
lock/unlock/wait reads `_Thread_local initialized/slot` even with `BB_FRAME_STATS` unset; check a
process-global flag first. Also `texture_cache.cpp:~1254` sampler memo, `buffer_cache.cpp:~2417`
StreamCopyReuse table, `bbport_copy.cpp:256`, and the per-draw `num_checkpoint_buffers = 0` write.
Fix pattern already in the repo: `BbThreadSlot` / `bb_thread_pointer` (0167).

**B11. Small duplicated work in draw prep.** Low risk, each small:
- Worker passes the `GraphicsPipeline*` it found (+ a generation bumped by `ReplaceShader`), so
  stage A skips the shared lock + XXH3 of a ~350 B key (`vk_pipeline_cache.cpp:599/624/703`).
- Scanner stores the per-draw register checksum; workers skip re-hashing (`vk_draw_prep.cpp:406`
  vs :536/591). The checksum depends only on packet words and start value.
- `make_unique_for_overwrite` + recycling for the 64 KiB FlatArena chunk and `PreparedDraw[]`
  (`vk_draw_prep.cpp:83, 409`), ~1.5 MB/frame of memset.
- Precompute the texture-set memo key on the worker (`vk_rasterizer.cpp:5575`).

**B12. Tell Android the frame rate.** Medium risk for pacing. No call to
`ANativeWindow_setFrameRate` / `Surface.setFrameRate` anywhere [src]. At a 30 cap the LTPO panel
may sit at 120 Hz. Only worth doing if the section-0 log line shows 8.3 ms. Present pacing reads
`refresh_ns` once per swapchain (`vk_swapchain.cpp:111-120`), so re-read it after a mode switch.
Whole-device power, not process CPU.

**B13. Smaller items.**
- `ZoneText`/`TracyMessageC` stubs evaluate their arguments [src] (`gpu/shim/tracy/Tracy.hpp:12,16`),
  so `TRACE_HINT(fmt::format(...))` at `texture_cache.cpp:1138` formats a string per image refresh
  with tracing compiled out. Make the stubs `(void)sizeof(...)`. Free.
- libmain lacks `-Wl,-Bsymbolic-functions` (bbgpu has it, `gpu/CMakeLists.txt:309`, "~3%" there).
- SDL event thread polls every 2 ms (`bbgpu.cpp:304-306`): 4-8 ms or wait-with-timeout.
- ADPF performance hint session for GpuComm/DrawRec/VkRecorder at 33.3 ms (needs matched-temp A/B,
  it can also raise clocks).

## C. Larger or riskier, worth knowing about

- **UBWC/LRZ/fast-clear status on the game's targets.** [src] `texture_cache/image.cpp:27-52, 173-174`:
  every colour image gets STORAGE (+ feedback-loop) usage, every image MUTABLE_FORMAT|EXTENDED_USAGE
  with no format list. Turnip may disable UBWC or fast clear for some of these; unverified for a8xx.
  One diagnostic run with `TU_DEBUG=perf` + `BB_IMAGE_LOG=1`, then `TU_DEBUG=noubwc` / `nolrz`
  A/Bs: if GPU busy doesn't move, the feature isn't working now. Fix would be format lists and
  late STORAGE. Potentially large, unknown. [phone]
- **Shader ALU: NoContraction on every float op.** [src] `emit_spirv_floating_point.cpp:11-13`;
  GCN `v_mad/v_mac` become separate mul + add (`vector_alu.cpp:756-768, 1388-1393`); SZInfNan
  preserve requested. Relaxing for fragment/compute only (keep vertex exact) lets the driver fuse.
  Medium risk (last-bit differences; NaN guards from 0103 depend on NaN behaviour). Check top-20
  shader instruction counts first (`IR3_SHADER_DEBUG=disasm`). [phone]
- **Push descriptors vs sets.** `BB_NO_PUSH_DESCRIPTORS=1` exists (`vk_graphics_pipeline.cpp:574`) but
  the descriptor-heap sizes (`vk_pipeline_cache.cpp:52-58`, `vk_resource_pool.h:68`) are desktop
  values that would thrash pools; fix sizing before an A/B. Turnip push-descriptor memcpy size is
  from memory, unverified.
- **AOT host-call trampoline** for `scePthreadMutex*` (AOT_RUNTIME_PLAN 1.6 already proposes it).
  ~1M host calls/s; maybe 0.5-1 CPU-s/60 s. Needs compiler/runtime ABI bump. Medium risk.
- **Stream copy reuse past one submission tick** (`buffer_cache.cpp:2400-2446`). Only if
  `BB_BUFFER_STATS=1` shows large stream volume in U3. Medium risk (ring lifetime).
- **Job workers' 1 ms idle wake** (`src/probe.c:2964-2978`, game's own value 10 ms). A/B
  `BB_JOB_SLEEP_MS=2/4` on FEX first: on AOT it changes the patched image, so it needs a rebuilt
  library. Medium risk (0161 hitches).
- **RefreshImage hashes whole mips** of GPU-written targets per CPU-dirty refresh
  (`texture_cache.cpp:1166-1181`). Only if `BB_REFRESH_LOG=1` shows it often. 0091 guard, careful.
- **`bbr_processor_id`** makes a real getcpu syscall per guest RDTSCP/RDPID (`src/aot/aot_core.cpp:788-792`).
  Count first; likely rare.

## Prerequisite telemetry

- Per-thread voluntary/involuntary context switches in detailed mode: `bb_profile.cpp:144-156`
  reads `/proc/self/status`, which on Linux gives the main thread's counts, not the process's
  (reviewer's reading). Read `/proc/self/task/<tid>/status` per thread. Needed to measure B3, B6,
  B7, B8 and B13 as wakeups per frame.
- One `--call-graph fp` capture (already planned in RESULTS 3.2) also settles A6 and the XXH3
  caller split.

## Side note (correctness, not speed)

`vk_scheduler.h:351` records `setAttachmentFeedbackLoopEnableEXT`, but the graphics pipelines'
dynamic-state list (`vk_graphics_pipeline.cpp:154-177`) has no
`ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT` [src]. That breaks a validation rule; driver behaviour then
depends on bind/set order. Worth one validation-layer run on the PC.

## Dropped

Sampler memo, fetch-shader cache, skin-batch fast bind, render-state and texture-set memos
(already high hit rates); `vkResetCommandPool`, `vkQueueSubmit2`, closure fusion in
`RecordChunk::Execute` (under ~1%); dropping the 0098 host-read barrier or robustness features
(correctness); D24S8 (PS4 depth is Z32F); pinning to prime cores (issue #8, was worse); audio
mixing (negligible); hot pages (0074 clobbering).

## Suggested order

1. Section 0 reads on the PC (minutes, no phone).
2. One phone session of env-only A/Bs: A2, then A3, then A1 (separate, watch for hangs), A6 as a
   diagnostic. Mode 4 for the performance runs (A7).
3. First code candidates, each its own commit: B1 (clear waste, low risk), B2, B3 (if section 0
   shows real wait time), B5 (build only).
4. Then B4 with its counter, and the UBWC check from C.
