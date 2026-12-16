# Profiling

A measurement pipeline from gameplay on the phone to analysis on a computer: the game writes a
capture (JSON lines) while it runs; `tools/profiler` on a Linux host (over adb, also headless over
SSH) pulls it as it grows, adds what only adb can read, and summarizes, diagnoses, compares and
serves a dashboard.

```
phone: Uncharted Profiler app (dev.unchartedandroid.profiler)
  game threads ──counters (per thread, relaxed atomics)──┐
  renderer ──events (frames, GPU timings, compiles)──────┤──> writer thread ──> files/profiles/<time>-<game>-<mode>.jsonl
  GameActivity ──battery, thermal status (1/s, JNI)──────┘        ^ control file (pause, resume, mark, stop)
host: tools/profiler/cli.py ──adb──> incremental pull + host telemetry (GPU clock/busy, thermal zones)
      └─> ~/uncharted-profiles/<session>/{capture.jsonl, host.jsonl, session.json}
          └─> analyze / bottlenecks / compare / report (HTML, CSV, JSON) / serve (dashboard)
```

## Installation

The profiler is a separate app beside the release (its own package, saves and settings):

```bash
WORK=... NDK=... SDK=... APP_ID=dev.unchartedandroid.profiler S25=1 APP_LABEL="Uncharted Profiler" \
  VERSION_SUFFIX=-profiler bash android/scripts/build_all.sh
adb install -r $WORK/apk/uncharted-android.apk
python3 tools/profiler/cli.py setup      # copies the release app's prepared files, caches and saves
```

`setup` reads `/sdcard/Android/data/dev.unchartedandroid/files` and writes only into the
profiler app's folder (paths in `args*.txt` rewritten); it refuses to replace saves the profiler
app already has unless `--force`. The game's own files (the dump in `Download/`) are shared, not
copied. It also grants the app all-files access (the dump is read from shared storage).

## Configuration

`BB_PROFILE` (with a capture path) turns the profiler on; the launcher's "Performance profiler"
card or `cli.py config` set it. GameActivity names the capture and writes `BB_PROFILE_PATH`,
`BB_PROFILE_CONTROL` and the metadata (`BB_PROFILE_META`) before the native libraries load.

| Mode | `BB_PROFILE` | Records | Also switches on |
|---|---|---|---|
| Off | 0 | nothing: no writer thread, counters compiled in but not touched | - |
| Light | 1 | frames (present), display timing, memory, CPU clocks, device telemetry | - |
| Detailed | 2 | + subsystem counters, GPU time per pass, per-thread CPU and core, waits, JIT, host calls (1 in 64 timed) | `BB_GPU_PROFILE=1`, `BbStats` collection |
| Deep | 3 | + per-function host call times, scheduler run-queue waits per thread, GPU time per pixel shader run, every compile | `BB_GPU_PROFILE=2` |
| Benchmark | 4 | as Light, overlay forced off | - |

Other switches: `BB_PROFILE_OVERLAY` (0-3), `BB_PROFILE_START_PAUSED=1`, `BB_PROFILE_MAX_MB`
(default 256; the recording ends with an `end` line at the limit). `BB_FRAME_STATS=1` still
works but resets some counters every 5 s; the analysis treats a decrease as a reset and the
capture's metadata says it was on. A `BB_GPU_PROFILE` you set yourself is kept.

Retention: the newest 40 captures, at most 2 GiB together (the oldest go first, at each start).
The launcher shows the count and size, exports the latest to `Documents/uncharted-android/profiles`
and clears all (with a confirmation).

## In-game overlay

Off, Minimal (FPS, frame time), Standard (+ 1% low, p99, frame time graph, GPU busy/idle,
battery temperature), Full (+ draws, barriers per frame, faults, RSS, free memory, CPU and GPU
clocks, battery drain, thermal status, dropped events, recording size). The game's panel (swipe
from the right edge) changes the level live and pauses, resumes or marks the recording.
Unreadable values show "n/a". The overlay reads a snapshot the writer makes 5 times a second.

## Command line

```bash
P="python3 tools/profiler/cli.py"         # add --serial <id> with several devices
$P config --mode 2 --overlay 1           # the mode for the next start (env.txt)
$P launch --game u3 --input u3-continue  # phone unlocked; Continue through the pad file
$P live                                  # follow it in the terminal (Ctrl-C to stop)
$P live --serve                          # ... and serve the dashboard
$P record --seconds 60 --name u3-baseline
$P pull [--all]                          # only bytes not yet downloaded
$P list [--remote]
$P analyze latest [--warmup 10 | --start 60 --duration 30] [--json]
$P bottlenecks latest
$P compare <a> <b>
$P report latest [--against <a>]         # report.html (offline), summary.json, frames/samples/gpu.csv
$P serve --port 8765
$P control mark boss-fight | pause | resume | stop
```

Sessions live in `~/uncharted-profiles` (`PROFILER_HOME`), never in the repository. `latest`,
`latest~1`, a session id or a unique part of one name a session.

Adb: one device is picked automatically; wireless adb that drops is reconnected (`adb connect`)
and the download resumes from the bytes already saved. A new capture on the phone (the game
restarted; U2 and U3 restart the process) is followed by `live` as a new session.

## Dashboard over SSH

The server binds to 127.0.0.1. From another computer:

```bash
ssh -L 8765:127.0.0.1:8765 user@host     # then http://localhost:8765
```

It lists the sessions, shows a summary (FPS, 1% and 0.1% lows, P50-P99.9, stutters, missed
budgets, GPU busy, CPU, temperature, drain, energy per frame), the frame time timeline (drag to
zoom; the statistics follow the selection; click a frame for its guest frame's draws, faults,
uploads, waits, nearby compiles and marks), the histogram, CPU/GPU over time, diagnoses,
threads with core placement, renderer counters, waits, the most expensive GPU passes/shaders and
host functions, compiles, memory/uploads/readbacks/faults, device clocks/temperatures/power,
capture quality, and a side-by-side comparison with differences and warnings. "Live" follows the
session `live --serve` records. "Export report" downloads the standalone page.

## Benchmarks

```bash
$P bench --preset quick --game u3                              # 20 s warmup, 60 s measured
$P bench --preset standard --variant A: --variant B:BB_SKIN_BATCH=0 --repeats 3 --cooldown 32
$P bench --preset efficiency                                   # 600 s at a 30 FPS cap
$P bench --preset sustained                                    # 900 s, cools to 33 C first
$P bench --preset quick --cold                                 # without the shader/code caches
```

A run: optional cooldown (battery temperature through `dumpsys battery`), the environment for
the mode and the variant, the game started, the input script (`--input u3-continue` or tokens
such as `"wait:30 cross"`), the warmup, a `measure-start` mark, the measured time, a
`measure-end` mark, the app stopped. A/B repeats alternate ABBA. The results file holds each
variant's mean and 95% interval for FPS, 1% low and p99; comparisons warn when game,
resolution, cap, device, mode, settings, charging or starting temperature differ.

Method: same place (the save, the input script), same settings, phone not charging, cooled to
the same temperature; at least 3 repeats per variant before believing a difference under 3%.
The S25 Ultra loses about a quarter of its GPU clock within two minutes at full load (1200 to
734 MHz in the first capture): compare runs of equal length from equal temperatures.

Builds: give each build its own `BUILD_LABEL` (recorded in the capture's metadata with the
revision, the uncommitted file count, a hash of the diff and the compiler flags).

## Metrics

Times in the capture are CLOCK_MONOTONIC nanoseconds of the phone; host telemetry is mapped onto
them through the meta line (both clocks read at the start).

- Frame time: between consecutive returns of `vkQueuePresentKHR` (what the game hands to the
  compositor). When the driver gives `VK_GOOGLE_display_timing`, "shown" events hold the time the
  display showed each frame; the summary reports both.
- FPS: frames divided by their total time. 1% / 0.1% low: frames over the time of the slowest
  1% / 0.1% of frames. Percentiles: linear interpolation. Stutter: a frame over twice the median
  of the 30 before it (and over 8 ms). Missed budget: over 1.5 times the cap's interval.
- GPU busy / idle: per profiler frame, from timestamps at each pass, dispatch and upscaler run;
  read four frames later, never waited for. "GPU-bound frames": busy at least 90% of the frame.
- Process CPU: CPU time of all threads per second (cores busy). Threads: utime+stime per second,
  the core each was on at the sample, and (deep) the time runnable but waiting for a core.
- Counters (detailed, deep): cumulative sums of per-thread counters, as rates per second and per
  frame. Waits are sums over threads (overlap; "cond" and "semaphore" include idle workers).
- Host calls: all counted; 1 in 64 per thread timed (the mean includes calls that block).
- Fiber switch cost: the host side of a switch (state saved, next set), 1 in 64.
- Battery discharge power: voltage times current while not charging; the whole phone (screen
  included), not the SoC. Energy per frame = mean discharge power / FPS. Some devices report the
  current in mA: values under 10 mA in µA are taken as mA (`current_unit` says which).
- Temperatures: battery (Android), thermal status (0 none ... 6 shutdown) and headroom; SoC, GPU
  and skin zones only over adb.

## Evidence for the 28 optimizations (~/uncharted-perf-findings.md)

Each finding's change has a counter (detailed or deep mode) that shows whether it is doing its
work. Values from the first capture (U3, the museum, detailed mode, 100 s of gameplay):

| Finding | Change | Evidence in the capture | First capture |
|---|---|---|---|
| F1, F2 | host call dispatch, argument copies | `hle_calls`, sampled `hle_sample_ns`; deep: per function | 101 M calls in 100 s; 13 µs mean incl. blocking calls |
| F3, F4 | runtime statistics, fiber counter | `fiber_switches`, `fiber_cost_ns` (1 in 64) | 631 k switches; 0.39 µs host side each |
| F5 | semaphores: own lock and lookup | `sem_waits`, `sem_wait_ns`, `sem_timeouts`, `sem_signals` | no blocking waits in the window |
| F6 | buffer hazards ending rendering | `buffer_breaks`, `barriers`, `passes` | 9.8 pass breaks per frame |
| F7 | timer reads per packet with stats off | `pipe_busy_ns` counted only in detailed/deep | n/a (the change removes work outside profiling) |
| F8 | depth-copy preparation resolved once | `image_lookup_saved` | 9.7 k lookups saved |
| F9 | skinning partial workgroups | `skin_vertices`, `skin_tail_lanes` | 230 k vertices per frame |
| F10, F11 | late GPU write guard, small landings | `landing_conflict`, `landing_forced`, `landing_spill`, `landing_ranges`, `landing_bytes` | 2 conflicts, 13.9 k spills, 32.8 k ranges |
| F12 | sampler border colours | `sampler_hit`, `sampler_miss` | 99.5% hits |
| F13 | push descriptor limit | `push_layout`, `heap_layout` | 2 push layouts, 0 heap |
| F14, F15 | readback dependency, end-of-pipe list capacity | `readback_batches`, `readback_bytes`, `readback_ranges` | 9.8 k batches, 1.2 KiB per frame |
| F16, F18 | prepare-worker arrays, draw preparation resync | `prep_hit`, `prep_miss`, `prep_rebase`, `prep_late`, `prep_checksum`, `prep_userdata` | 98.1% of prepared draws used |
| F17 | 8 MiB diagnostics table | `gpu_age_pages` | 0 (no longer touched) |
| F19 | retired pending-write ranges | `prunes`, `retired_ranges` | 190 k prunes |
| F20 | timeline queries per fault | `timeline_queries` | 41 per frame |
| F21 | VideoOut event registration | `flip_events`, `vblank_events` | 4.8 k flips |
| F22 | viewport/scissor rebuilt only on change | `viewport_hit`, `viewport_set` | 86.7% skipped |
| F23 | faults at the end of a GPU mapping | `edge_faults` | 0 |
| F24 | fetch shader cache hits without copies | `fetch_hit`, `fetch_miss` | 100% hits |
| F25 | vertex fetch offsets' top bits | `wide_offsets` | 0 (none needed here) |
| F26 | permutations with vertex offsets/formats | `permutations` | 0 new |
| F27 | identical vertex layouts not re-recorded | `vertex_layout_hit`, `vertex_layout_set` | 97.9% skipped |
| F28 | driver cache save at exit | `pipeline_save_ok`, `pipeline_save_failed` | 2 saved, 0 failed |

F22 and F27 can be switched off live for an A/B in one run: `cli.py toggle 0x4000000000000000`
(BbToggle `DynamicStateSkips`; `cli.py toggle 0` turns them back on; both moments are marked in
the capture). The other changes are correctness fixes or have no cheap switch; A/B them by build
(`BUILD_LABEL`, two captures, `compare`).

## Overhead

Measured on the Galaxy S25 Ultra on 2026-12-14: U3, the museum after Continue, 1280x720, the
profiler app's 120 FPS cap, 30 s per run after loading; FPS from the game's own log (independent
of the profiler; mode Off has no capture). The phone throttled throughout (GPU 734 MHz falling to
342 MHz over the runs; SoC zones 71-85 C), which moved FPS far more than any mode: Off gave 46.0
FPS in the first run and 20.5 in the last. Since the scene is GPU-bound, FPS per GHz of GPU clock
is the comparable figure:

| Mode | FPS | GPU clock | FPS per GHz |
|---|---|---|---|
| Off (first run) | 46.0 | 734 MHz, steady | 62.7 |
| Light | 35.8 | 525 MHz (capture, per second) | 68.2 |
| Detailed | 40.9 | 653 MHz (capture) | 62.7 |
| Deep | 23.5 | 386 MHz (capture) | 60.9 |
| Off (last run) | 20.5 | 389 -> 342 MHz (start, end only) | ~56 |

No mode's cost shows above the spread of the two Off runs (about 10%): that is the resolution of
this measurement, not a claim of zero. Not measured: overhead with the phone cool (first minute),
CPU-bound scenes (where the counters' and host-call sampling's CPU cost would show first), and
repeats. Deep mode's per-shader GPU timestamps change how passes run on Turnip: use Deep to find
expensive work, Light or Benchmark to measure FPS. Dropped events: 0-1 per run.

## Limitations

- GPU clock and busy percentage: readable by the app on the S25 Ultra (devfreq); thermal zones are
  not (adb only). Battery current needs Android's API (the app); adb's shell cannot read it.
- GPU timings are per pass, not per draw; in deep mode per pixel shader run, which on Turnip in
  GMEM mode splits passes for the timestamps and so changes the work it measures.
- Host call times include blocking calls; per-function means are from samples (1 in 64).
- The writer drops events if its queue (8192) is full or its lock is contended at that moment
  (counted as dropped; frames rarely). The overlay's numbers are 200 ms old.
- Loading detection is a heuristic (frames over 150 ms for a second); the dashboard shows the
  ranges it skipped.
- No GPU memory per allocation beyond the texture cache's images and the buffer arenas.

## U3: one-workgroup compute shaders (2026-12-14)

Measured on the S25 Ultra, bundled Turnip, U3 museum, 960x540 (shares of labelled GPU time):

| Shader | What it is | Change | Before | After |
|---|---|---|---|---|
| `eb50d1c7` | ~5 dispatches/frame, one workgroup of 512 threads; from a 1152-byte block the CPU writes, a 512x4 RGBA32F table (64-384 columns used) | `BB_CPU_TABLES=1`: made on the CPU (`renderer_vulkan/hle/hle_eb50d1c7_gen.h`, generated by `tools/hle/gen_eb50d1c7.py` from the shader cache SPIR-V through SPIRV-Cross) and uploaded | 2.7% | 0.2% (the upload) |
| `308607aa` | ~30-65 back-to-back dispatches/frame appending to one 8 KB list through a GDS counter | `BB_APPEND_RUN=1`: no barrier between consecutive dispatches for the list and GDS (1970 of 2000 traced barriers were the list, 30 GDS) | 3.4% | 2.6% |

`BB_CPU_TABLES=2` is a check mode: the GPU still makes the tables and each CPU table is compared with
the GPU's (64 tables, waits for the GPU). Result: 20-25% of values bit-exact, the rest within ~0.02%
(at most 0.5%) relative: Adreno's sin/cos/inversesqrt are less exact than the CPU's libm. Neither
matches the PS4's GCN bit for bit. `BB_TRACE_CS=<hash>[,...]` prints those shaders' buffers, images,
stream order and what forces their barriers. The launcher sets both switches for U3.

## Render-pass loads of full-screen passes (2026-12-14, measured on the PC)

The PC (Linux build, `build.sh`) counts render passes, loads and stores with the same code as the
phone; without `BB_GPU_PROFILE` (its per-shader timing splits passes) U3's museum gives 102 passes a
frame on the PC against 104 on the phone. `BB_OVERWRITE_LOADS=1`: a pass whose first draw is the
full-screen vertex shader `f585649d` or the bloom chain's `4f38cbc0` (3-6 vertices, one instance) with a pixel shader that cannot
discard, no depth or stencil test, viewport and scissor over the whole target, does not load the
color targets it writes without blending and with all channels (`loadOp` DONT_CARE). Loads 190 ->
178 a frame (`attachment_load_none` 10.3). `BB_OVERWRITE_LOADS=2` clears those targets to magenta
instead: none was left in the picture, so the draws cover their targets (a GPU that keeps
old contents on DONT_CARE, like NVIDIA, would hide a mistake that the phone's tiler shows).
Depth (2026-12-15): the same switch also skips loading the depth of a pass whose first full-screen
draw writes depth everywhere (test "always", writes on, no stencil or depth bounds test); stencil is
still loaded. Marked in the depth attachment's otherwise unused `clear_value[2]`. Check mode clears
that depth to 0: no change in the picture. Museum, PC: 12.1 loads a frame skipped (10.3 color,
1.8 depth), loads 191.5 -> 182.5.

## Effect switches in Uncharted 3 (2026-12-15)

The ini/launcher/menu effect switches only drove Bloodborne patches (`patches/Bloodborne.xml`): in
Uncharted they did nothing. The renderer now switches three live (`EffectReplacement`,
vk_rasterizer.cpp), found on the PC by replacing passes with clears (live debug file
`BB_SHADER_DEBUG_FILE`: `white <hash>` / `black <hash>`, `uncharted-work/pc-skiptest.sh`):

| Switch | Passes | Off |
|---|---|---|
| `effect_ssao` | cs a0b87e41 (computes), 99086cd4 / 302d11fa (blur), 71c040c9 / 006d71bb (filter over frames); RGBA8 full size | each image cleared to white (the lighting reads an intermediate one too) |
| `effect_dof` | ps d05ebf63: per-pixel blur amount, R8 full size; its blurred half-size copy of the scene: ps 7b9c669b, cs 1c3672c5 (rows), cs 8b10b4cb (columns) | blur amount cleared to black, the blur passes skipped (unused then: white in their place changed nothing). PC: GPU 8.04 -> 7.77 ms a frame |
| `effect_bloom` | ps b1032a3f: the glow chain, 640x360 down to 2x2, added over the picture (white there hazes the whole picture) | cleared to black |
| `effect_sun_shadows` | the sun's 2048x2048 cascade shadow map (D16, depth only) | not drawn, cleared to the near plane: everything in the sun's shadow (to the far plane the sun lit the inside of the museum); outdoors no direct sun |
| `effect_dynamic_shadows` | smaller square depth-only shadow maps (256-1024; the museum has one 512x512, drawn once a frame) | not drawn, cleared to the far plane: the dynamic lights shine unshadowed. Unverified in a scene: the museum shows no difference even with that map cleared to the near plane |

Museum, PC 1440p: GPU 8.55 -> 8.26 ms a frame, passes 104 -> 97, loads 180 -> 169. Motion blur: the
game's own Options > Display > Motion Blur (Off / Object / Object and Camera). Chromatic aberration
and the game's AA: not found as passes of their own yet. `BB_LOAD_REPORT=1` prints which passes
load their targets (every 10 s).

## CPU call graphs on the PC (2026-12-15)

`perf record -e cpu-clock --call-graph dwarf` (needs `kernel.perf_event_paranoid` <= 1) on the
three renderer threads, U3 museum, 1440p, 5 s:

- GPU command thread (shadPS4:GpuComm): PostDraw ~70% of the thread, CollectRingBindings ~55%:
  the per-draw copies of the game's constant buffers into the constant ring. Their dedupe hash
  (XXH3, libxxhash) ~18% of the thread, the copies themselves ~2%. `BB_DEDUPE_STATS=1`: ~800k
  buffers/s, ~2 GB/s hashed (22 MB a frame, mostly 1-16 KiB), 50-60% spared in every size class
  (~1.1 GB/s not copied). On the GPU-bound phone the dedupe likely pays (less memory traffic for
  the GPU); revvv991 measured U3 faster without it on the CPU-bound G2. Phone A/B needed:
  `BB_STREAM_DEDUPE=0`.
- Draw recording thread (bb:DrawRec): 22 of 34% recording work; AddSkinJob ~14% of the thread,
  62% of it the general BindResources (descriptor writes the batch does not use; it needs only
  the buffers resident and their addresses).
- Recorder thread (bb:VkRecorder): two thirds of its samples are its wait loop; on the phone that
  loop idles in WFE (low power), on the PC it spins. The rest is the Vulkan driver's recording.
- MovieDecodeThread exists only while a movie plays (the menu); it is not a gameplay cost.
- Skin batcher binding (2026-12-15): AddSkinJob's BindResources skips the image copy / metadata
  clear / image clear checks (`BB_SKIN_FAST_BIND=0`: as before). PC call graphs, draw recording
  thread: AddSkinJob 13.3% -> 12.5%, IsComputeMetaClear 1.6% -> 0.3%. The rest of its binding is
  ObtainBuffer (finding and synchronising the buffers), which the batch needs.

## Pass resumes (2026-12-15)

The capture's `pass_resume_causes` (vk_runtime.cpp NoteResumeCause) names the barriers that end a
pass which then resumes with the same attachments (layouts raw, as VkImageLayout numbers). U3
museum, PC, per frame: images written by compute (GENERAL) sampled mid-pass 3.5; the depth/stencil
target between "depth read-only, stencil attachment" and "depth and stencil read-only" 3.4 each
way; buffer-only barriers 2.6.

- `BB_EAGER_SAMPLE` (on): images whose GENERAL -> sampled transition broke a pass are learned; a
  dispatch writing one moves it to "sampled" right after the dispatch, between passes. Resumes
  11.9 -> 8.7, passes 103 -> 99, loads 170 -> 160, stores 132 -> 127 a frame; picture unchanged.
- Tried and reverted: keeping the depth target in "depth read-only, stencil attachment" for
  read-only draws and depth sampling. The barrier tracker is per image, not per aspect: the
  stencil writes then made depth sampling a read-after-write barrier (resumes 11.7 -> 14.9).
  Needs aspect-aware tracking.

## Wasted stores (2026-12-15)

`BB_STORE_REPORT=1` (vk_runtime.cpp StoreTrackPass): each stored attachment is a pending guest
memory range; a read overlapping it (sampling at the four binding sites, any Transit with a read
access, a later pass loading it) settles it; a later pass clearing or not loading it counts the
store as wasted. Ranges, not image objects: render targets, textures of the same memory, aliases
and mip chains are different objects. U3 museum, PC: ~72 stores a frame, ~3 wasted: 2 of the 3
stores of the 2048x2048 shadow map (one pass key for all three) and the 640x360 depth copy
(ps ca8d55a3). Reads through buffer copies (the copy shaders) are not seen, so these may be
read after all. Not acted on: too few, and a wrong skip shows only on the tiler.

## Guest mutexes in U2 (2026-12-15)

`BB_MUTEX_REPORT=1` (src/runtime_mutex.c): every 10 s the most waited-on guest mutexes, with name,
locks, contention, wait/hold totals, histograms, and the game code holding and waiting (call
sites as image offsets). `BB_DUMP_IMAGE=<file>` writes the loaded image for disassembly
(`objdump -D -b binary -m i386:x86-64`, offsets = addresses). U2's train scene on the PC:

- `jobSysLock` (Naughty Dog's job system, corelib mutex-ps4.cpp wrappers inlined, the mutex at
  +0xd50 of the job system object; sites +0xb3ca89, +0xb3dfe9, +0xb29467, +0xb29d98): ~272,000
  locks/s (~1,500 a frame), 31.7% contended, 223 ms/s of waiting. Holds: 96.7% under 1 us
  (0.2 us average). Waits: 58% under 1 us, 27% 1-5 us, 15% 5-20 us. No preemption (job workers:
  ~180 involuntary switches/s) but ~79,500 voluntary ones (futex sleeps and wake-ups) a second.
- A 20 us spin halves those sleeps (34,100/s) and contention (16.4%) but not the waiting time
  (216 ms/s: spinning replaces sleeping); the PC's FPS is set by the renderer threads either way.
- Everything else is small: `JobSysPowerSave` 8 ms/s, other job system instances 1-5 ms/s; one
  unnamed lock held 86 us on average (+0x4e2b77) has no waiters.

Own futex locks (BB_GUEST_LOCK, default own; `pthread` for the host's), S25 Ultra, U2 train scene
at 640x360 uncapped, own/pthread/own/pthread, 60 s each, 90 s between (2026-12-15):

| run | FPS | GPU MHz | battery C | mutex wait ms/frame |
|---|---|---|---|---|
| own 1 | 130.7 | 725 | 32.6-34.7 | 1.79 |
| pthread 1 | 115.3 | 525 | 37.0-38.3 | 6.00 |
| own 2 | 103.7 | 482 | 39.3-40.2 | 2.65 |
| pthread 2 | 81.5 | 221 | 40.9-41.4 | 6.82 |

The guest's lock waits fall 60-70%; the FPS follows the GPU clock (throttling over the series,
the pauses did not cool the phone), all four on one curve: no FPS gain shown in this GPU-bound
scene. CPU 4.9-5.1 cores either way.

At a 60 FPS cap (U2 train scene, back to back after a 2-minute warm-up, all at ~400 MHz GPU):
pthread 1% low 43.8 / 43.4 (start / end), lock waits 4.0 / 3.9 ms a frame; own with no wait in
place: the same (42.3, 3.9); own with 10 / 50 us: lock waits 1.45 / 1.27, but 1% lows 39.3 / 38.8,
CPU +0.1 core (the job workers waiting in place). Energy per frame 76-86 mJ, within the noise of
the two pthread runs (86, 79). The own locks stay off by default (BB_GUEST_LOCK=own).
