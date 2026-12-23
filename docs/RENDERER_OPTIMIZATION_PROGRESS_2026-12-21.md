# Renderer optimization progress, 2026-12-21

Follow-up to `fix-plan-2026-12-21.md` and `optimization-scan-2026-12-21.md`. The current source baseline is `da2f7218` (accepted Android renderer waits). The scan's base `f2111b7` and the three cited renderer commits were not present in this checkout, so we used the accepted source and the existing weighted game library. The prior dedupe experiment APKs under `out/renderer-dedupe-4k/` and `out/renderer-stream-dedupe-4k/` were preserved. The new candidates do not incorporate their uncommitted source modifications.

The user selected the important items B1, B13a, B2, B10, A3, A5, B4 and B5. The primary acceptance remains the same native FPS, graphics and frame pacing with less active CPU work at 540p30. Phone-dependent measurements are pending user readiness. No game or save data changed, no PC game launched, and no AOT recompilation was necessary.

## Implemented source changes

- **B1:** `ScalarCopyAheadEnabled()` is shared by `ScalarCopyAheadHLE` and the two rasterizer read-noting paths. When the scalar-copy-ahead experiment is off (default) or incompatible small-sync mode is on, no buffer/image sharp scanning, range clamping or pending-read deque maintenance is needed. Verified the only reader is `PendingGuestRead` in `ScalarCopyAheadHLE`; write notes remain intact. If scalar-copy-ahead is enabled, the original tracking still runs.
- **B13a:** the port overrides the upstream Tracy macros through `gpu/shim/common/debug.h` and `gpu/shim/tracy/Tracy.hpp`. Their arguments are now unevaluated. The actual hot call `TRACE_HINT(fmt::format(...))` previously still constructed its string during image refresh. Reviewed the call sites for side effects.
- **B2a:** removed shared `g_walks.fetch_add` from every SRT walker execution. Faulted loads now temporarily yield zero until a 20 ms monotonic deadline. Only a previously faulted load touches a clock; expiry clears the deadline using compare-exchange and cannot erase a newer concurrent fault deadline. A faulting MOV is accepted for retry only when loading memory into a register. Copy/Gather faults disable the fused operation and retry its original pairs. Concurrent faults can also retry; exceeding the bounded retry budget explicitly fails rather than returning a partially populated buffer.
- **B2b:** `FuseCopies` emits a Gather for scattered dword load/store pairs on the same source/destination register bases. A single switch dispatch loops through the offset table, preserving individual load/store ordering and final 32-bit register value. Original instructions remain for differential and fault recovery. Consecutive runs still use the existing Copy op. `BB_SRT_GATHER=0` selects the original fusion strategy, `BB_SRT_COPY=0` disables both, `BB_SRT_CHECK=1` compares against pair-by-pair execution, and `BB_SRT_STATS=1` reports gathers.
- **B10:** process-wide mutex statistics gate precedes TLS accesses when frame statistics are off. Checkpoint-only TLS reset runs only if checkpoints were configured. Android DrawRec uses per-cache sampler and stream reuse tables guarded by the existing `DrawPipe::OnStageB` identity check; other callers keep their thread-local tables. Stream reuse also skips accessing the table when the toggle is off. No new cache-key omissions or extended reuse window. The cache changes require real-game visual/reuse validation; especially run `BB_STREAM_REUSE_CHECK=1` separately. Copy-worker TLS was left alone pending actual profiles and caller evidence.
- **B4 diagnosis:** local Turnip source `../uncharted-work/mesa/src/freedreno/vulkan/tu_cmd_buffer.cc:5528` confirmed there is no same-handle early-out; compute binds emit shader state and graphics binds mark multiple state groups dirty and emit state packets. Added diagnostic counters for guest graphics/compute bind count and matching-handle candidates in the scheduler. The diagnostic resets across render pass changes (graphics), submissions, raw command-buffer access and known host pipeline recordings. This is a conservative candidate-frequency measurement, not a proof that matching handle binds are safe to omit. The actual bind commands remain intact. Counters appear in mode 2. If candidate rate and actual CPU samples justify it, review command state, dynamic-state and binding compatibility thoroughly before skipping any bind.
- **B5 preparation:** Android GPU build script now exposes `GPU_PGO=generate|use` and `GPU_PGO_DIR`; the existing LLVM instrumentation/write/merge infrastructure is retained. `GameActivity` applies the environment file before `super.onCreate`; set an existing writable app files path for `LLVM_PROFILE_FILE` before training. Train only once the source candidate is stable, across all three games, in a separate build directory. No real profile-guided build or gameplay training has run yet.

## Desktop evidence

The actual interpreter (compiled on x86-64 under `BB_SRT_INTERP_TEST`) passed scatter/consecutive, concurrent 4-thread walks, negative and nonconsecutive offsets, aliasing order, final register value, fault in a fused op, pair-by-pair fallback and retry after the page becomes readable. Both normal mode and `BB_SRT_CHECK=1` passed. No ARM64 device execution of these tests yet; Android compilation succeeded. The 54-dword scattered synthetic benchmark measured five rounds each, median aggregate wall time per walk, identical x86 input and `-O3`:

| Build | 1 thread ns/walk | 4 threads ns/walk aggregate |
|---|---:|---:|
| Accepted source, original interpreter | 306.34 | 91.07 |
| New deadline only (`BB_SRT_GATHER=0`) | 305.93 | 90.20 |
| Deadline + Gather | 37.16 | 10.11 |

Approximately 8.2x faster on the constructed scatter-heavy input. This is neither a measured Oryon gain nor a proportional whole-game gain. Deadline-only change was within noise on this host. Profile distributions are necessary to see how often gathers apply to actual game walkers. Raw results are in `out/renderer-srt-bench/`.

Reproduce (host compiler, system Zydis/fmt and vendored Xbyak):

```bash
clang++ -std=c++20 -O2 -pthread -I gpu/shim -I gpu/shadps4 -I gpu/third_party/xbyak \
  tests/test_srt_interp.cpp gpu/shadps4/common/decoder.cpp -lZydis -lfmt -o /tmp/test_srt_interp
/tmp/test_srt_interp
BB_SRT_CHECK=1 /tmp/test_srt_interp
clang++ -std=c++20 -O3 -pthread -I gpu/shim -I gpu/shadps4 -I gpu/third_party/xbyak \
  tests/bench_srt_interp.cpp gpu/shadps4/common/decoder.cpp -lZydis -lfmt -o /tmp/srt-after
BB_SRT_GATHER=0 /tmp/srt-after
/tmp/srt-after
git show da2f7218:gpu/shadps4/shader_recompiler/ir/passes/srt_interp.cpp | \
  sed 's/^#if defined(__aarch64__)$/#if defined(__aarch64__) || defined(BB_SRT_INTERP_TEST)/' > /tmp/uncharted-srt-baseline.cpp
clang++ -std=c++20 -O3 -pthread -I gpu/shim -I gpu/shadps4 -I gpu/third_party/xbyak \
  '-DSRT_SOURCE="/tmp/uncharted-srt-baseline.cpp"' tests/bench_srt_interp.cpp \
  gpu/shadps4/common/decoder.cpp -lZydis -lfmt -o /tmp/srt-before
/tmp/srt-before
```

Profiler regression suite 31/31 passed (localhost HTTP tests required sandbox network permission). Targeted AOT host ABI, fiber stack and Android image/package tests 7/7 passed. Android renderer and loader built in the existing NDK 30 Oryon O3 ThinLTO build. Build emits existing ignored-nodiscard and unused-variable warnings.

## APKs and next phone tests

Separate signed local APKs and matching archived ELFs:

- `out/renderer-read-trace/apk/uncharted-android.apk`: B1 + B13a.
- `out/renderer-srt-tls/apk/uncharted-android.apk`: above + B2 + mutex/checkpoint TLS gates.
- `out/renderer-srt-tls-bindstats/apk/uncharted-android.apk`: all current changes, additional DrawRec cache TLS optimization and pipeline-bind telemetry. Signed APK verification passed. Use this cumulative candidate when the user is ready, with `BB_SRT_GATHER=0` as an isolated Gather control if needed. Build ID and hashes in its `symbols/` directory. The existing weighted U3 AOT ZIP remains compatible.

No APK has been installed as part of this continuation yet. The phone's previous state must be checked before testing. For A3, the earlier stage prep workers plus scanner consumed 26.44% of a core with a 99.94% hit rate; compare four, two, one and zero workers at the fixed scene, then `BB_PREP_COMPUTE=0` separately. For A5, prior 704 submissions/s (23.44 per frame) justify testing `BB_MIDFRAME_FLUSH=20` then 30 vs 10. Run `BB_STREAM_REUSE_CHECK=1` with winning interval in a separate correctness capture. A3/A5 use the existing launcher per-game env file and require no new APK or recompilation. Do not change default worker count or submission interval without measured stable FPS, frame times, GPU timing and correctness.

B4 counter results should decide whether a pipeline-bind optimization is worth implementing. The existing phone benchmark cap and temperature matching rules are in `RENDERER_CPU_OPTIMIZATION_HANDOFF.md`. Mode 2 is retained for comparable diagnostic capture; test low-overhead mode 4 (A7) separately if needed. After the user confirms the phone is cooled, use the same 540p30 museum checkpoint, fixed camera and warm AOT library. Compare to the accepted `renderer-cpu-waits` baseline (102.18 sampled CPU-s, 205.9% process CPU, 30.039 FPS, P99 33.99 ms). Do not interpret synthetic speedup or build success as phone efficiency evidence.

### Additional validation

The desktop `CC=clang BB_JOBS=6 bash build.sh --test` successfully rebuilt `libbbgpu.so` and `out/bb-probe`. The test sequence stopped at the existing `tests/test_pad.c` link failure (`bbgpu_input_sample`, `runtime_ndgi_open`, `probe_ndgi_begins`, `guest_call` unresolved). Those references and the test link command are present in the pre-change source. A direct build of `tests/test_runtime.c` was also blocked by unresolved runtime/guest CPU stubs (`runtime_quit`, `guest_cpu_emulated`, `guest_call`, others). Neither test failure is attributed to the new renderer code.

A focused test of the modified mutex statistics counter passed with four concurrent threads, both with `BB_FRAME_STATS` unset and enabled:

```bash
clang -std=c11 -O2 -pthread -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -I. -Isrc tests/test_mutex_stats.c -o /tmp/test_mutex_stats
env -u BB_FRAME_STATS /tmp/test_mutex_stats
BB_FRAME_STATS=1 /tmp/test_mutex_stats
```

The pipeline diagnostic's last-handle state was subsequently made atomic to prevent a diagnostics-only data race across recording ownership changes; normal non-detailed profiling does no tracking. The final Android candidate is rebuilt after that change.

The final candidate `out/renderer-srt-tls-final/apk/uncharted-android.apk` was built, verified and installed successfully over `dev.unchartedandroid.aotdev` after the user confirmed the phone was cooled. It includes the atomic diagnostic tracker and deferred sampler TLS initialization. Matching ELF build IDs and hashes are archived. ARM64 disassembly of `TextureCache::GetSampler` confirms the stage-B path branches around both sampler TLS resolver calls. The compiler still speculatively resolves the trivial stream-reuse fallback table before selecting the stage-B member, so that particular TLS-elimination attempt has no demonstrated benefit and needs a separate follow-up if profiles warrant. GPU/CPU clocks, frame pacing and gameplay gains are pending the actual museum run. At installation the phone was unplugged at 80% battery and approximately 27.2 C battery temperature. Existing `env.txt` retains `BB_MIDFRAME_FLUSH=10` and detailed profiling; the existing AOT ZIP can be used without reimporting.

### First full phone capture, U3 museum 540p30

The final APK ran for 59.991 s under detailed profiling, with the exact weighted AOT library SHA-256 `06d1117ab75bb51474d53742a7cddc663a24e265f47faaeffbb47c26684dc4bc` in the sampled DSO path, zero dirty units/fallbacks and zero lost CPU samples. Raw capture, configuration, thermal telemetry, matching symbols and reports are in `out/aot-phone-profile/u3-museum-aot-renderer-srt-tls-final/`.

| Metric | Accepted waits | SRT/TLS/read tracking candidate |
|---|---:|---:|
| Sampled CPU s | 102.18 | 101.73 |
| Process CPU (one core = 100%) | 205.91% | 205.10% |
| FPS | 30.039 | 30.037 |
| 1% / 0.1% low FPS | 29.14 / 28.54 | 28.94 / 26.54 |
| P50 / P95 / P99 ms | 33.288 / 33.634 / 33.986 | 33.289 / 33.632 / 33.979 |
| Mean GPU busy / idle ms | 22.333 / 10.933 | 22.269 / 11.002 |
| Average whole-device discharge W | 4.955 | 4.823 |
| CPU hottest sensor start/end/peak C | 61.0 / 62.9 / 63.7 | 59.0 / 63.3 / 69.9 |
| GPU hottest sensor start/end/peak C | 50.9 / 52.9 / 52.9 | 48.6 / 51.7 / 51.7 |
| Battery sensor start/end C | 29.7 / 30.8 | 28.4 / 29.4 |
| Median CPU policy0/policy6 MHz, GPU MHz | 2745.6 / 1017.6 / 342 | 2745.6 / 1017.6 / 342 |
| Mean RSS MiB | 2457 | 2522 |

The net CPU sample/time reduction is only 0.44%, within one-run variance. The individual read-note and memory-clamp symbol group dropped 1.160 → 0.200 sampled CPU-s and dynamic TLS resolver 1.440 → 1.152 sampled CPU-s. GpuComm process thread share fell 34.70 → 33.33% of a core; DrawRec 29.51 → 28.65%; VkRecorder unchanged 22.96%. SRT interpreter and entry function remain at 4.422 CPU-s on the candidate. A precise accepted-waits SRT comparison is unavailable because the matching old unstripped ELF was overwritten; the old APK's stripped symbols do not expose all static symbols, and the earlier pre-wait weighted baseline is not the same run. Gather's synthetic gain cannot be extrapolated to gameplay. Diagnose `BB_SRT_STATS=1` and compare `BB_SRT_GATHER=0` if justified. Power was 2.6% lower with a colder starting device and higher battery charge level, so no conclusive energy gain. All primary capture settings match; no PSS sample was present, report RSS only.

**B4 diagnostic:** 1,822.78 graphics binds/frame and 1,078.87 matching-handle candidates/frame (59.2%); 114.03 compute binds/frame and 85.61 candidates/frame (75.1%). These rates exceed the proposed 30% investigation threshold and justify a safe reduction experiment, especially compute. Matching candidates are not automatically removable; graphics dynamic state and all host pipeline paths still matter. Draw preparation workers/scanner continue to use about 26.8% of a core together with 99.95% prepared-draw hit rate. Submits remained 22.82/frame (685.35/s), making the A3 and A5 env-only experiments particularly relevant next.

## B4 follow-up — remove redundant pipeline binds

The full museum counter run found approximately 1,164 matching guest binds per frame (34,930 per second at 30 FPS), with 59.2% graphics and 75.1% compute candidate rates. The Turnip driver does real work for repeated binds. The implementation now tracks the pipeline state on the actual Vulkan recording thread, in command execution order, rather than deciding at the producer before `Record()` queues a closure. This matters because deferred submissions can replace the command buffer in the middle of a chunk. The graphics and compute slots are independent. No global lookup or dynamic TLS resolver is necessary: scheduler-local state and the recorder thread slot are used.

- `BindGuestPipeline` emits the first pipeline bind and subsequent different handles. It skips same-handle guest binds on the deferred recorder unless forced, and increments actual skip counters. Direct recording always emits the bind because a raw command-buffer holder can issue commands outside tracking.
- Tracking is cleared after raw `CommandBuffer()` access transfers ownership, at actual command-buffer creation/recreation (direct and deferred submission), and for graphics at actual render-pass begin/end. The latter preserves drivers' attachment-dependent state calculation. The five host pipeline binds that run inside deferred `Record` closures route through `BindHostPipeline`, which always binds and invalidates the relevant guest slot. Other raw host passes obtain their command buffer through `CommandBuffer()`. No shader-object or secondary command buffer execution paths currently exist in the renderer.
- The original descriptor updates, push constants, dynamic state commands, draws/dispatches, host-pipeline commands, resource barriers, and submit behavior remain in place. Regular guest graphics dynamic states are declared in `vk_graphics_pipeline.cpp`; a feedback-loop enable command is emitted outside that list, so the corresponding draw forces its original bind when that state is updated. No changes to feedback-loop extension behavior itself.
- Android default is enabled. `BB_SKIP_SAME_PIPELINE=0` disables both; `BB_SKIP_GRAPHICS_PIPELINE_BINDS=0` or `BB_SKIP_COMPUTE_PIPELINE_BINDS=0` disables one point. Desktop defaults off and can explicitly opt in with `BB_SKIP_SAME_PIPELINE=1`. Detailed profiling records actual guest requests, matching handles, and skipped binds separately by bind point. Device A/B must measure skips and resulting renderer CPU/GPU time rather than extrapolating candidate counts.
- New isolated `pipeline-bind-test` target exercises the production scheduler on a Vulkan device. Test shaders write deterministic compute-buffer values and graphics pixels with changing push data, descriptors, scissor, pipeline handles, host binds, forced binds, render-pass changes, deferred submissions and raw command-buffer handoffs. A 35,000-request repeated-bind stream additionally stresses chunk boundaries. No game assets are required. Compare both opt-in and opt-out modes using `BB_DEFERRED_SUBMIT=1 BB_PROFILE=2 BB_PROFILE_PATH=<file> BB_SKIP_SAME_PIPELINE=0/1 out/gpu/pipeline-bind-test`.
- Android build succeeded and the signed APK was packaged at `out/renderer-pipeline-binds/apk/uncharted-android.apk`, with matching symbol files, binary hashes and build IDs under `symbols/`. This candidate uses the existing accepted weighted AOT game library. No new ZIP is required. The earlier diagnostic APK remains available for rollback.

### Desktop validation and device candidate

The new desktop `pipeline-bind-test` was built and ran successfully on the NVIDIA GeForce GTX 1660 SUPER (Vulkan 1.4.357), both with same-pipeline skipping disabled and enabled. Compute storage outputs and all 16 graphics pixels matched exactly in both runs, including deferred submissions, raw and host pipeline binds, forced binds and dynamic scissor changes. The detailed profile's final sample was checked against the exact expected counters:

| Bind point | Requests | Matching candidates | Baseline skipped | Optimized skipped |
|---|---:|---:|---:|---:|
| Compute | 35,009 | 35,004 | 0 | 35,003 |
| Graphics | 15 | 8 | 0 | 7 |

The intentionally repetitive 35,000-bind stress stream crossed many recording chunks; all its redundant requests were eliminated. One matching request at each bind point deliberately forced emission. This is synthetic correctness evidence, not measured game performance. The GPU's Vulkan validation layer was unavailable on this desktop; the tests used actual GPU execution and exact output checks. The profiler test suite passed 31/31. Build and raw test logs are in `out/pipeline-bind-desktop-build.log` and `out/pipeline-bind-tests/`.

The APK `out/renderer-pipeline-binds/apk/uncharted-android.apk` was installed successfully in `dev.unchartedandroid.aotdev` with the game stopped. Native GPU/loader build IDs are `4bcaf4c8b083af7c30d6ca053a086dbfe2239881` and `a368ebc8caf3d52c544491a77064a10d5e59a8a6`. Device gameplay and performance validation are pending. Start U3 at 540p30 with the existing weighted library and fixed museum camera. Use mode 2 for the first run, compare actual `graphics_pipeline_binds_skipped` and `compute_pipeline_binds_skipped` per frame and CPU/driver/GPU profile to `renderer-srt-tls-final`. If a rendering anomaly is found, compare individual graphics and compute switches in the same APK. Do not change game files, saves, graphics features or frame cap. Repeat with low-overhead mode 4 after diagnostic verification if useful.

### B4 actual U3 museum capture, 540p30

The new APK `renderer-pipeline-binds` was verified in the loaded museum with weighted AOT, 59.9884 seconds of `cpu-clock` sampling at 500 Hz, no lost samples, and zero dirty units/fallbacks. Raw data and matching symbol reports: `out/aot-phone-profile/u3-museum-aot-renderer-pipeline-binds/`.

| Metric | SRT/TLS diagnostic baseline | Pipeline binds optimized |
|---|---:|---:|
| Sampled process CPU time | 101.730 s | 100.792 s |
| Process CPU utilization | 205.10% | 204.12% |
| VkRecorder sampled CPU time | 12.176 s | 10.928 s |
| VkRecorder memmove sampled CPU time | 2.116 s | 1.524 s |
| GPU busy / idle per frame | 22.269 / 11.002 ms | 21.476 / 11.833 ms |
| FPS (entire interval) | 30.037 | 30.000 |
| 1% / 0.1% low FPS | 28.94 / 26.54 | 25.44 / 14.48 |
| P99 frame interval | 33.979 ms | 34.114 ms |
| Whole-device discharge W | 4.823 | 4.880 |
| Median CPU policy0 / policy6 MHz, GPU MHz | 2745.6 / 1017.6 / 342 | 2745.6 / 1017.6 / 342 |
| Hottest CPU sensor start / last / peak C | 59.0 / 63.3 / 69.9 | 79.5 / 62.1 / 79.5 |
| Hottest GPU sensor start / last / peak C | 48.6 / 51.7 / 51.7 | 51.7 / 51.7 / 51.7 |
| Battery sensor start / last C | 28.4 / 29.4 | 29.2 / 29.7 |
| Mean app-reported RSS MiB | 2522 | 2299 |

Actual bind counts: 31,914.15 skipped graphics/s and 2,570.09 skipped compute/s, total **34,484.25 per second** or roughly 2.07 million during the capture. This is 98.6% of the previous 34,977/s candidate estimate. All actual recorded matching candidates were skipped in this scene. Graphics requests fell by 58.3% and compute requests by 75.3%; graphics and compute requests otherwise stayed at similar rates. Recorder sampled CPU time fell by 10.25%, and its memmove samples fell by 28.0%. Total sampled CPU time fell 0.92%; GPU busy time fell 3.56% despite slightly lower average GPU clocks (349.2 versus 356.0 MHz). Total power increased 1.17%, so no energy claim.

The new capture added three `dumpsys meminfo` PSS snapshots during the interval, unlike the preceding run. All three frame intervals above 45 ms occurred in the first second during the first memory snapshot (45.24, 57.95, 80.18 ms). The CPU sensor start peak also occurred in that initial interval; later thermals were closer to baseline. The timing correlation makes the PSS measurement a likely confound, not a confirmed causal attribution. Keeping the full result above, the same first-second-excluded sensitivity check on both captures gives FPS 30.037 vs 30.038, P99 33.984 vs 34.011 ms, 1% lows 28.914 vs 28.501, 0.1% lows 26.541 vs 26.634 and worst frame 39.33 vs 37.60 ms. No later frame exceeded 45 ms. PSS samples were 4,032.7 / 3,812.96 / 3,796.9 MiB (start/mid/late); PSS is unavailable for the immediately preceding run. For the next controlled comparison, collect heavy PSS snapshots immediately outside the 60-second interval rather than concurrently; retain app RSS, CPU/GPU clocks, power, and temperatures during it. Repeat at matched loaded-level temperatures for sustained energy and frame-pacing conclusions. The actual skipped bind counts and recorder time reduction already demonstrate reduced work.

### B4 repeat and A3 baseline

A clean 59.9794-second U3 540p30 repeat used the same optimized binder APK, default four draw-prep workers, and `BB_MIDFRAME_FLUSH=10`. Heavy `dumpsys meminfo` was moved after the capture. No CPU sample loss, dirty units, fallbacks or malformed profiler records; weighted AOT library hash confirmed in sampled DSO. Raw data and reports in `out/aot-phone-profile/u3-museum-aot-renderer-pipeline-binds-repeat/`.

The repeat measured 100.720 sampled CPU seconds, 201.09% process CPU utilization, 30.038 FPS, P50 33.290/P95 33.566/P99 33.978 ms, 1%/0.1% lows 28.944/28.176 and worst frame 35.54 ms. Mean GPU busy/idle 21.712/11.556 ms; 34,035.51 guest binds/s skipped (31,461.45 graphics and 2,574.06 compute), all matching candidates. Average whole-device discharge 4.718 W. Median CPU clocks 2745.6/1017.6 MHz and median GPU 342 MHz; mean GPU 345.13 MHz. Hottest CPU start/last/peak 57.1/60.6/61.7 C; GPU 47.8/51.7/51.7 C; battery 29.7/30.5/30.5 C. Mean app RSS 2787.2 MiB; after-capture dumpsys PSS 4051.76 MiB, swap PSS 109 KiB. Recorder thread CPU share 21.13%, GpuComm 32.87%, DrawRec 28.48%. Four workers/scanner combined ~25.75% of one core, prepared-draw hit rate 99.97%, submits 686.21/s. This run is the immediate reference for A3 experiments. Preserve the cap and all graphics options.

The per-game `env-u3.txt` was backed up in the capture directory and `BB_PREP_WORKERS=2` appended for the next test, preserving all other settings. The development app was stopped. To restore the original four-worker behavior use the backup or remove the single override. No APK rebuild or game ZIP import is needed. The two-worker run is pending user navigation to the museum and start signal.
