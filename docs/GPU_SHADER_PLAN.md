# GPU shader plan: compile ahead of first use, better translated shaders

Status: plan only, written 2026-12-17. Start after the CPU AOT backend runs the games well (`docs/AOT_DESIGN.md`).

Two independent tracks:

- **Track A, compile ahead of first use:** no pipeline is compiled during play. This removes first-visit stutters. It does not raise FPS, because a pipeline compiled earlier is the same code as one compiled late.
- **Track B, better translated shaders:** the translated SPIR-V gives the driver less work to do, so the GPU executes fewer instructions per pixel or vertex. On the phone that means more FPS or the same FPS at lower clocks and heat. On the PC it helps only where the GPU is the limit.

Track A is lower risk and gives a guaranteed, visible result, so do it first. Track B is open-ended and needs measurement before anything else.

## Current state

How a PS4 shader reaches the GPU today:

1. The game hands the GPU a GCN shader program. `shader_recompiler/` (shadPS4-derived) decodes it, builds its IR, runs its passes (`shader_recompiler/ir/passes/`: constant propagation, dead code, SSA repair, resource tracking, buffer format lowering, wave64 lowering and others) and emits SPIR-V through `sirit`. The output depends on the shader, its runtime info (resource bindings, formats) and the device **profile** (`vk_pipeline_cache.cpp` ~L360: for example `needs_clip_distance_emulation` on NVIDIA, `needs_buffer_offsets` depending on storage alignment).
2. `PipelineCache` builds a Vulkan pipeline for a `GraphicsPipelineKey` (`vk_graphics_pipeline.h`: stage hashes, vertex formats, color/depth formats, blend, samples, primitive state) or a `ComputePipelineKey`. The driver (Turnip on the phone, NVIDIA on the PC) compiles SPIR-V to machine code. This is the expensive step (up to 89 ms per pipeline in the U3 PC session).
3. The disk cache (`video_core/cache_storage.cpp`, `Storage::DataBase`) stores per device tag (`vendor-device`) the `ShaderMeta`, `ShaderBinary` (`.spv`), `PipelineKey` and `ShaderProfile` blobs, plus the driver's own `vulkan_driver.vkc`. `StartWarmUp` preloads every stored pipeline on background threads at startup (631 pipelines in 66 ms on the PC with a warm driver cache).
4. Draw-preparation workers build most pipelines off the GPU thread already. The rest block the GPU command thread: these are the stutters.
5. WIP `2cea0523`, setting `async_shaders` ("Compile shaders in background", off by default): a pipeline that is not ready is queued to `bb:AsyncShader` and the draw is skipped until it is built. Not yet measured; its A/B test was interrupted.

What we measured: in the U3 PC play session, 45 of 46 stutters were within 150 ms of one of 182 compiles (2.45 s of compiling in total). In the second visit to an area: none. On the phone, compiles are slower, and Turnip's pipeline cache only fits one exact driver build (the bundled one, so that is stable for us).

Tools that exist: profiler `compile` events and the `compiles` analysis (`tools/profiler/analyze.py`), per-shader GPU time by hash in detailed/deep mode, PC screenshot comparison scripts (`pc-skiptest.sh`, image diff), effect replacement by shader hash (`EffectReplacement` in `vk_rasterizer.cpp`), `PipelineCache::ReplaceShader`.

## Track A: compile ahead of first use

### A0. Baseline (0.5 day)

- Record per game, PC and phone, from an **empty** cache: a fixed route (U1 boat ambush, U2 train, U3 museum then Cartagena), 5 minutes each. Count compiles, compile ms, stutters over 33 ms, time to first frame.
- Repeat with a warm cache. That warm run is Track A's target: Track A succeeds when a first run looks like it.
- Script it like the lock benchmarks (`uncharted-work/tools/phone-lock-runs60.sh`): mirrored order, fixed 60 FPS cap so heat does not decide.

### A1. Finish background compiling (1–2 days)

Goal: a pipeline that is missing costs a brief pop-in, never a stall.

- Finish the interrupted A/B of `async_shaders` (U3 museum, empty cache, off/on): stutters, compile time on the GPU thread, visible pop-in (screenshots every 100 ms in the first seconds of a new area).
- **A draw must not be skipped when the result is persistent.** Skipping a color draw for a frame is harmless. Skipping a pass whose output later frames read (a shadow map that is only redrawn when the light moves, a one-time clear, a compute pass that fills a buffer, a reduction) can break the picture for longer. Classify by what the existing barrier tracker sees: output read in the same frame, or only written once (store tracker, `BB_STORE_REPORT`). The second kind must wait synchronously (keep today's behavior for it).
- Compute dispatches: the same rule. Skip only when the output is per-frame (overwritten each frame).
- Priority: async queue in order of first request, with the worker below normal priority (as now). Add a cap so the queue cannot hold a stale backlog after a fast camera turn.
- Count and report: `async_skips`, `async_queued`, `async_built` already exist in `bb_profile.h`. Add "frames with a skipped draw" to the profiler summary.
- Default on only after the PC and phone A/B show no lasting artifacts in all three games.

### A2. Pipeline manifest: what each game needs (2–3 days)

Goal: a list of every pipeline a game uses, independent of any one device.

- The disk cache already stores each pipeline's `PipelineKey` plus the shaders' `ShaderMeta`. Define a **manifest** export of those: per game (title ID + executable hash), per recompiler version, a list of entries `{key, stage hashes, runtime info}`. No SPIR-V and no driver binaries in the manifest, so it stays small and device-independent.
- **Find out which key fields depend on the device.** Vertex formats, color formats and the profile can differ between the PC (NVIDIA) and the phone (Turnip). For each field decide: identical on both, translatable (a mapping), or device-only (the PC cannot predict it, the phone must collect it). Write a check that compares manifests from a PC run and a phone run of the same route and lists the differences. This decides whether PC play can produce phone manifests.
- Merge tool: manifests from several sessions merged and de-duplicated, with a count of how often each pipeline was seen (for ordering).
- **Legal note:** a manifest holds hashes and state, not shader code, but it is derived from the game. Generate it locally from the user's own game files and play. Do not ship manifests or SPIR-V in the APK or the repository.

### A3. Precompile from the manifest (2–3 days)

Goal: everything in the manifest is compiled before it is needed.

- At game start, after the preload (`StartWarmUp`), compile every manifest entry that is not in the cache yet: translate the shader (needs the guest shader code: see A4), build the pipeline, store it. Run it on background threads at low priority and with a budget so it never competes with the game's own work during play.
- Order: the current level's pipelines first (manifest entries tagged with the level or area they were first seen in), then by how often they were seen.
- **During loading screens, go faster:** the game is mostly idle then. Use the loading state the profiler already detects.
- A launcher option "Prepare shaders now" (per game, with progress, cancellable) that does the same before play, like the CPU AOT compile in `docs/AOT_DESIGN.md` Phase 6. On the phone, measure how long a full manifest takes with the bundled Turnip (expect minutes) and its battery cost.

### A4. Where the shader code comes from (investigation, 1–2 days)

Translating a shader needs its GCN code, which the game uploads at run time (from its data files or generated). Options, in order of preference:

1. **Store the guest shader code locally** (a new `BlobType`, next to `ShaderMeta`) the first time a shader is seen. Then the phone can rebuild a pipeline for any manifest entry it has seen once, for example after a driver or recompiler update invalidated the compiled cache. Simple, local, no legal issue.
2. **Extract shaders from the game files offline.** Uncharted's shader containers would need reverse engineering per game. Only worth it if option 1 leaves too many first-visit compiles.
3. **Import a manifest made on the PC** (if A2 shows the keys translate) and fill the code from option 1 on the phone. Covers areas the phone has not visited only when the code is also available, so it depends on 2.

Decide after A2's device-difference check and a coverage measurement: what share of a level's pipelines a short PC run already lists.

### A5. Driver cache robustness (0.5 day)

- `vulkan_driver.vkc` is only valid for one driver build. When the bundled Turnip changes, the SPIR-V cache stays valid but every pipeline compiles again: A3's precompile then rebuilds them in the background instead of during play.
- Keep a size cap and a rebuild path for a corrupted file (a guard like the FEX cache's).

### A6. Tests and acceptance

- Unit: manifest round trip, merge, version rejection (wrong title, executable or recompiler version), corrupted file handling.
- PC: empty cache plus a manifest from an earlier run of the same route: compiles during play close to 0, stutters close to the warm-cache baseline. Screenshot comparison against a run without async/precompile: no lasting differences.
- Phone: the same, plus the battery and time cost of precompiling.
- Acceptance: on a first run with a prepared manifest, at most a handful of compiles during play per route (PC and phone), and no picture difference that lasts longer than one frame.

## Track B: better translated shaders

### B0. Measure first (2 days)

Nothing in Track B starts before this. Per game, one route per area type:

- **GPU time per shader:** the profiler's per-shader GPU timing (detailed/deep mode) gives ms/frame by shader hash. Rank the top 20 per game: from earlier captures, a few full-screen post-processing passes and big compute passes dominate.
- **What the driver made of each:** `VK_KHR_pipeline_executable_properties` (Turnip supports it) reports instruction count, register use and, from that, occupancy (how many waves fit on a core), per pipeline. Add a debug dump (`BB_SHADER_STATS=1`) that writes those statistics for every pipeline it builds, keyed by shader hash. Turnip's `TU_DEBUG` and `ir3` shader dumps give the final Adreno assembly for the top shaders.
- **What it should take:** for each of the top 10, estimate the minimum work (texture fetches, ALU ops) from the GCN source and compare it with the driver's count. A large gap marks a shader worth working on. A shader that is already close is limited by bandwidth or fetches, not by the translation: leave it.
- On the PC, NVIDIA's shader statistics are not easily available. Use the phone numbers as the guide; check PC GPU time per shader for regressions.

### B1. Generic SPIR-V optimization (1–2 days, measurable quickly)

- Run SPIRV-Tools' optimizer (`spvtools::Optimizer`, performance passes) on the recompiler's output before it reaches the driver, behind a switch. Cache the optimized SPIR-V as today.
- Expected gain: small. Turnip's NIR already does most generic optimization, and SPIRV-Tools adds compile time (on the phone during A3's precompile, not during play once Track A is done). Keep it only if B0's per-shader numbers improve on the top shaders.
- Check correctness with A6's screenshot comparison on all three games.

### B2. Recompiler output fixes (main work, 1–3 weeks, driven by B0)

Candidates to check against B0's findings. Each is a separate, measurable change:

- **16-bit math.** GCN shaders often use packed 16-bit operations or values that are 16-bit in nature. Adreno runs FP16 at twice the rate of FP32 and with half the register cost (better occupancy). Where the GCN code is 16-bit, emit 16-bit SPIR-V (`shaderFloat16` is available on Turnip) instead of widening to 32 bits. Possibly the biggest single win on the phone. Must keep exact results where the GCN code relies on them.
- **Relaxed precision.** Mark values that the GCN code computes at 16-bit precision with `RelaxedPrecision`, so the driver may use half precision.
- **Buffer access.** `lower_buffer_format_to_raw` and `needs_buffer_offsets` add address math and format conversion per access. Check the top shaders for loads that could use typed or structured access directly, and for repeated bounds checks.
- **Descriptor and resource indirection.** Check how many instructions each texture and buffer access spends on resource lookup (SRT reads) and whether the same lookup repeats in a shader.
- **Wave64 lowering.** GCN waves are 64 lanes; `lower_wave64_pass` emulates wave operations (ballot, readlane, cross-lane ops). Check its cost in compute shaders that use them, and whether Adreno's subgroup size can be matched more cheaply.
- **FP64 lowering** (`lower_fp64_to_fp32`): rare in games, check only if a top shader uses it.
- **Register pressure.** If B0 shows low occupancy on a top shader, look for values kept alive longer than needed (the recompiler's SSA and phi handling) and for large local arrays.

Process per change: implement behind a switch, measure the top shaders' instruction counts and GPU time (phone, fixed clocks or a fixed FPS cap so heat does not decide), check pictures on all three games, then make it the default.

### B3. Hand-tuned replacements for the hottest shaders (per shader, 0.5–2 days)

- For a shader that stays expensive after B2, write a replacement by hand: SPIR-V (from GLSL) loaded by shader hash, per game. The mechanism exists in pieces (`EffectReplacement`, `PipelineCache::ReplaceShader`). Add a directory of replacements keyed by hash and recompiler version.
- Examples: full-screen post-processing passes, large compute passes (U2's compute shader `308607aa` ran 73 times per frame).
- Validate against the original by rendering both and comparing the images (PC harness), with a tolerance for floating-point differences.
- Ownership: replacements are code we write and may keep in the repository; they contain no game code.

### B4. Driver-side options (0.5–1 day, phone only)

- Per-pipeline Turnip behavior worth measuring with B0's tools: whether specific heavy passes run better in direct (sysmem) or tiled (gmem) mode, and whether low-resolution passes are hurt by UBWC compression or LRZ. The earlier whole-game `TU_DEBUG` runs were inconclusive because of heat. Repeat them per pass at a fixed FPS cap.

### B5. Tests and acceptance

- Per change: instruction count and GPU time of the top 20 shaders before and after (phone, fixed cap), image comparison on fixed routes in all three games, no new validation-layer errors.
- Acceptance for the track: a measurable drop in total GPU time per frame on the phone at the same settings (target: 10% or more in the heaviest scenes), or the same FPS at a lower average GPU clock, with no visible differences.

## Order and effort

| Step | Effort | Depends on |
|---|---|---|
| A0 baseline | 0.5 day | – |
| A1 background compile | 1–2 days | A0 |
| A2 manifest + device differences | 2–3 days | A0 |
| A4 shader code source | 1–2 days | A2 |
| A3 precompile | 2–3 days | A2, A4 |
| A5 driver cache | 0.5 day | A3 |
| B0 measurement | 2 days | – (can run in parallel with A) |
| B1 SPIR-V optimizer | 1–2 days | B0 |
| B2 recompiler fixes | 1–3 weeks | B0 |
| B3 hand replacements | per shader | B2 |
| B4 Turnip options | 0.5–1 day | B0 |

Suggested sequence: A0 → A1 → A2 → A4 → A3 → A5, with B0 done alongside A2 (both need play sessions). Then B1 as a quick experiment, then B2 in order of B0's ranking.

## Risks

- **Skipped draws with lasting effects** (A1): the classification can miss a case. Mitigation: keep synchronous compiling for anything not proven per-frame, and screenshot checks on long routes.
- **Device-dependent keys** (A2): if many fields differ, PC manifests do not help the phone and coverage needs phone play. That is fine, just slower to fill.
- **Recompiler changes invalidate caches** (A, B): every Track B change changes SPIR-V and therefore pipeline hashes. Version the cache and manifest by recompiler version, and let A3 rebuild in the background.
- **Heat hides small gains** (B): measure at a fixed FPS cap and compare GPU clock and busy time, as in the lock benchmarks; never compare raw FPS across runs.
- **Exactness** (B2 16-bit math): some effects depend on exact 32-bit results. Image comparison catches most; check depth and position math especially.
