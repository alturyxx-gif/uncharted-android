# Lossless Scaling frame generation for Uncharted Android

## Objective and scope

Add an optional native ARM64 Lossless Scaling frame-generation (LSFG) provider to the shared Uncharted Android Vulkan renderer. It will support Drake's Fortune, Among Thieves and Drake's Deception, with the existing AOT and FEX CPU backends. Initial target is the Galaxy S25 Ultra (Snapdragon 8 Elite, Adreno 830, Turnip), running CUSA02320 v1.02 with the existing 540p AOT libraries.

Provide 2x generation first (30 native FPS to approximately 60 displayed FPS when the GPU and display can sustain it), followed by 3x and 4x modes (30 to approximately 90 and 120). Keep native simulation timing, the user-selected native FPS cap, input processing, saves and game executable patches intact. Frame generation is off by default. Existing FSR 3.1, ordinary Vulkan presentation and PC DLSS behavior remain available. Generated frames must be reported separately from native frames. The feature is shared since all three games use the same native renderer and final presentation path; game-specific verification is still mandatory.

The preceding renderer optimization experiment is complete: cached ring memory with conventional hashing is the selected experimental configuration (`BB_PREP_WORKERS=1`, `BB_RING_CACHED=1`, default flush interval 10). The latest museum capture has 30.04 FPS, sampled CPU time 98.844 s, GPU time 21.73 ms and mean phone discharge 4.91 W. The older one-worker baseline had 99.636 s, 22.39 ms, 4.96 W. Exact comparison on the uncached ring regressed sharply; do not enable it. PGO is disabled at the user's request. Document and preserve the accepted work separately before introducing LSFG changes. No GPU or AOT compiler algorithm changes are required merely to add LSFG.

## 1. Source audit and provenance

Local reference checkout: `../gow3_android`. The user supplied `../gow3_android/Lossless.dll` (5,435,904 bytes, PE32+ x86-64). Keep the original file untouched. Use a local private copy only when necessary for testing, and never include it, extracted proprietary shaders or game binaries in source control or distributed APKs. The Windows DLL is read as shader data by the frame-generation engine; executing a Windows DLL on the phone or translating it through FEX is unnecessary.

The currently checked-out GOW3 branch at the time of inspection is de06a29b. Its residual launcher code is not evidence that native LSFG works. The full native integration is available in Git history:

- `1e3350ee`: native Bionic frame generation, Bloodframe build, C ABI, Android AHardwareBuffer transport, presenter changes, and UI/state handling. It is on origin/android and feature/add-native-frame-generation, but is not an ancestor of this checked-out GOW3 HEAD.
- `f904f9fa`: later checkpoint with improved frame pacing, buffer leases, synchronization policies, presenter restructuring and a synthetic framegen test. Audit each change against the initial implementation. Do not cherry-pick the entire commit because it includes GOW3's own presentation bridge and unrelated renderer differences.
- Reference files at these commits: `gpu/shadps4/video_core/renderer_vulkan/gow3_lsfg.{h,cpp}`, `vk_framegen_barriers.h`, `framegen_policy.h`, `vk_presenter.{h,cpp}`, `vk_swapchain_ahb.{h,cpp}`, `gpu/shim/gow3_lsfg_state.{h,cpp}`, `tools/android/lsfg/gow3_lsfg_api.h`, `tools/android/build_framegen.sh`, and `tests/test_gpu_framegen_pipeline.{cpp,py}`.
- Upstream engine is `ducvd89/bloodframe`; reference build pins c29027555cfa8c9fc73c20f03816230becb9f469. The reference identifies it as MIT, derived from GameNative's Android fork of PancakeTAS's lsfg-vk. Fetch and verify the actual pinned LICENSE and dependency licenses, inspect supported DLL shader formats, preserve notices, confirm API header equivalence, then decide if a newer revision is necessary. Pin the chosen revision. Do not copy code whose license has not been audited.

The GOW3 source is a reference only. The user reported its implementation did not work on their phone; do not assume its synchronization, shader selection, settings wiring, refresh policy or presentation timing is validated. Preserve the GOW3 checkout and its existing work.

**Exit:** compile-time dependency manifest, license inventory, API compatibility check, DLL fingerprint and supported-format diagnostics recorded locally. Make an explicit distinction between confirmed local observations and engine behavior still requiring tests.

## 2. Build a standalone native engine

Build `libbloodframe.so` with the existing Android NDK r30, arm64-v8a, API 33, using a separate output directory and bounded compile parallelism. Adapt the reference build script into `android/scripts/port-arm64/` using the existing project's dependency convention. Validate ELF architecture, SONAME, dependencies and C exports (the engine retains upstream `bb_lsfg_*` symbols even if GOW3 renamed some host declarations). Use the host API from the pinned engine rather than a hand-maintained divergent ABI. Add the runtime shared library and notices to the Android packaging scripts, with no mandatory linkage to the engine when the feature is off. Provide a clear diagnostic for an absent or incompatible native engine or DLL.

Run a standalone test first. It should initialize the engine with the target Vulkan driver, import two deterministic input frames, generate one intermediate, and verify that output is finite, nonempty, and demonstrably different from the source frames for controlled motion. Also test identical input, abrupt cuts, missing/invalid DLL, unsupported shader variants, and repeat context creation/destruction. Exercise supported display formats and FP16/FP32 fallback. The actual engine builds pipelines from proprietary shader data, so the test taking the user's DLL stays local; CI can exercise mock inputs and transport without that DLL. Prefer a small Android diagnostic application or command-line test before requiring gameplay. Record successful initialization and shader set explicitly, in particular whether FP16 SPIR-V, FP32 SPIR-V or translated DXBC was selected.

**Exit:** reproducible ARM64 engine build, standalone Android synthetic frame test operational, actionable failures. A host or cross-compiled test alone does not establish Adreno compatibility.

## 3. Integrate the shared presenter

Uncharted already has:

- `gpu/shadps4/video_core/renderer_vulkan/vk_frame_generation.{h,cpp}`: existing FSR 3.1 and DLSS provider machinery, including scene depth, motion vector and optional HUD-less captures.
- `vk_presenter.{h,cpp}`: `Presenter::Present` consumes up to three generated images, shows generated frames before the current real frame, and already handles pacing, skipped present, reused frames, frame-pool backpressure, surface recreation and low-latency IDs.
- `vk_instance.{h,cpp}`: host Vulkan instance/device selection and custom-driver proc-address loading; audit enabled external-memory, AHardwareBuffer and semaphore-fd features.
- `vk_scheduler.{h,cpp}`: queue submission synchronization and timeline semaphores.
- `gpu/shim/bbport_settings.{h,cpp}` and `bbport_overlay_android.cpp`: existing provider enum, provider string serialization, multiplier clamp, settings persistence and Android overlay.
- Android's existing app settings and profile capture infrastructure in `android/scripts/g2/game_app/`.

Do not modify per-game x86-64 code or regenerate AOT libraries. Add a small LSFG host adapter owned by the shared presenter, loaded only when the LSFG provider is selected. Bloodframe's reference API creates a separate Vulkan device on the same physical device, with the host's driver proc-address and matching device/driver UUID. Its frame inputs/outputs are shared with AHardwareBuffers. The existing host FSR/DLSS path generates in the draw command buffer; use LSFG from the *present thread* once the final composed SDR frame is ready, before the overlay is drawn. Do not blindly run the engine from `FrameGenerator::Generate` while the draw command buffer is recording: it would have no valid completed input and can introduce deadlock or excess stalls. Skip unnecessary FSR-specific motion/depth/HUD-less capture in LSFG mode. LSFG consumes finished color frames and needs none of those inputs.

Initial transport:

1. Verify available Vulkan extension and external-memory capabilities for export/import on this driver pair and use the *same* selected driver, including Turnip. Do not assume the system Vulkan loader is the same one used by the game.
2. Allocate the two input AHardwareBuffers and one output for 2x. Use the engine's reported usage flags, compatible image format and exact queried memory requirements. Import/bind on the game device and let the engine import on its device. Track handles, image layouts, queue ownership and format explicitly.
3. After the host final frame's timeline tick, GPU-copy the frame to the next shared input, signal an exportable binary sync-file semaphore and release ownership to `VK_QUEUE_FAMILY_EXTERNAL`. Pass the sync fd to Bloodframe; it owns that fd on transfer.
4. Receive ready sync-fds for the generated output(s) and a batch completion fd for input reuse. Import them into binary semaphores on the host device, wait via GPU submission, acquire external ownership, blit the generated output to the existing swapchain presentation path, then release output ownership when host reading finishes.
5. Track both producer completion and consumer completion before reusing or destroying an input/output. Unused generated results must still be properly acquired/released or discarded according to engine API. Use generation IDs or equivalent buffer-lifetime validation, particularly across resizing and mode changes. Close unused sync fds deterministically. Avoid leaking AHardwareBuffer references, imported handles, fences, semaphores or descriptor sets.
6. Start with the reference's bounded host-wait synchronization fallback if GPU-side sync capability is missing or fails in the synthetic test; do not accept unbounded blocking. Once correctness is established, enable and verify GPU-side synchronization. No heavyweight waits between frames in the production hot path. A synchronization failure disables generation and drains or safely defers outstanding resources before returning to native presentation.

GOW3 uses an additional out-of-process AHardwareBuffer display bridge; Uncharted's direct Android swapchain is different. The **engine transport** can be adapted, while the **final presentation** should remain Uncharted's existing swapchain path. Review Android surface loss, background/resume, rapid resizing and queue-family transfers with the actual Uncharted renderer. Preserve semaphore stage masks and queue ordering. Do not introduce a second display bridge, Vulkan layer or X11 dependency.

**Exit:** 2x LSFG presents generated images and real images in correct temporal order in a synthetic test and then the first real game; no new corruption, resource faults, lost devices, or intermittent black frames. On failure, log the cause and return to ordinary presentation.

## 4. Frame pacing and latency

A 30 FPS source produces a new native frame every 33.33 ms. Generated 2x/3x/4x output targets intervals of 16.67/11.11/8.33 ms where the physical display supports those rates. The 120 Hz S25 can present 60 and 120 FPS evenly; a 90 FPS target may require a supported 90 Hz mode or variable refresh. Check actual refresh rates instead of assuming every requested rate is available. Request a compatible refresh mode through existing Android display APIs, and restore ordinary presentation policy after LSFG turns off.

The presenter's existing drop logic checks frame-pool backpressure, preventing U3's known FrameBegin assertion. Preserve and extend it so late generated frames may be dropped while the latest real frame remains eligible. Warm-up, loading, cutscenes, duplicates, menu transitions, resize and game switch must reset or update temporal history as appropriate. If a requested multiplier is too costly, report the applied multiplier or dropped-generated-frame rate instead of advertising an unattained FPS target. Do not silently turn the native cap down. No generated frame is permitted to trigger game simulation/input/trophy/guest flip counters.

Use actual display timing/present feedback where supported. Avoid extending the current 1.5 ms spin/yield loop to each generated frame on Android without measuring its CPU cost; prefer blocking/timed submission or clock-driven pacing with minimal active spin. The source and displayed frame rates, interval distributions, dropped-generation reason and input-to-present latency must be visible independently. Verify that 30-to-60 actually displays intervening images rather than presenting duplicate real frames. Account for interpolation's unavoidable need for the next source frame and the associated delay; do not claim latency equals native 60 FPS.

**Exit:** sustained paced 2x generation with stable native FPS, then enable 3x/4x through the same path. Measure late and missed present slots, monitor native frame pacing, and test overload and variable native FPS without deadlocks.

## 5. Android UI and runtime configuration

Add LSFG as an explicit provider alongside Off and FSR 3.1 in the existing Android overlay and relevant launcher controls. Maintain current settings identifiers and add a new value (`lsfg`) without renumbering persisted providers. Suggested settings:

- Provider: Off / FSR 3.1 / Lossless Scaling (PC retains its existing DLSS support).
- LSFG multiplier: 2x, 3x, 4x; available modes depend on the engine and display capability.
- Optical-flow scale: engine-supported range 0.25–1.0, with common presets 0.5, 0.75, 1.0. Start with 0.75 and the performance model in the initial test, and compare quality/performance using data. The scale affects motion estimation quality, not native render resolution.
- Quality model: Performance / Quality; actual shader set and selected mode reported in diagnostics.
- Import user-owned Lossless.dll via Android's document picker into a private app-controlled path, using a temporary file and atomic publication. Verify size/header and engine compatibility, report clear errors; preserve it across APK updates. The existing local DLL is sufficient for development, so no Steam account integration is needed initially.
- Native/display FPS counters, effective multiplier and provider status, including disabled/warming up/fallback states.
- Developer diagnostics: path override, synchronization mode, shader precision override when supported, resource allocation format and bounded queue policy; default safe behavior.

Use one settings model across all three games. Reuse existing launcher configuration persistence, environment handoff and game process restart semantics. Initial implementation can require a game restart to switch the provider, multiplier or model so lifetimes are deterministic; runtime switching is a later refinement after teardown is proven. Keep disabled behavior free of engine initialization and large allocations. Do not repurpose the existing AOT ZIP import or alter resolution validation.

**Exit:** user can import the supplied DLL once, select LSFG, and launch any game. Missing/incompatible DLL or unsupported device yields a clear message and ordinary presentation.

## 6. Device verification sequence and performance methodology

Build, package and verify the separate `dev.unchartedandroid.aotdev` APK first. Retain older signed APK and symbol files for rollback. Do not replace the originally working public installation or delete saves. The existing 540p AOT ZIPs remain valid. Do not start the game or change camera automatically without user direction.

### Synthetic Android tests

- Run the standalone engine/transport test at 540p and 720p.
- Verify active Vulkan driver, matching device UUID, external image read/write support, sync-fd import/export and generation timing.
- Validate each format/precision actually available, then choose the fastest visually correct configuration. Start with RGBA8 if supported to reduce bandwidth, compare RGBA16F if required by engine quality/compatibility. Check color space, alpha and channel order.
- Check that missing libraries, invalid/mismatched DLLs, timeouts and context reinitialization exit or fall back predictably.
- Stress repeated initialization/teardown and frame reuse, and verify resource counts, memory growth and FD counts.

### Gameplay validation

1. U3 museum at 540p30, existing renderer baseline and stable identical camera. First verify 2x generation, then 3x/4x when the display supports them. The museum is our established repeatable performance scene.
2. U1 boat and combat, with water, gunfire, explosions, HUD and cinematics. Distinguish the previously observed explosion artifact and darker-water variations from new LSFG artifacts.
3. U2 opening train and later heavy-effect scenes, moving camera, fire, particles and thin geometry. Check collection transitions and native checkpoint behavior.
4. U3 museum plus opening fight and Cartagena market, with UI, high motion, camera cuts and camera rotation. Ensure no FrameBegin assertion or graphics progression regression.
5. Validate menu-to-game transitions, save/load, background/resume, controller input, surface loss/recreation, resolution changes, and switching games.
6. Repeat sustained gameplay on the accepted settings for 30 minutes where practical.

Run timed comparisons with the exact same game, camera, resolution, FPS cap, driver, renderer configuration, graphics effects, refresh policy and shader cache state. For LSFG testing account for a different requested display refresh rate when it is intrinsic to the condition; measure actual refresh and optionally a matching-refresh native-only control to isolate display power. Use comparable CPU/GPU/battery temperatures; record the full telemetry captured in the previous optimization round. Already established baseline directory: `out/aot-phone-profile/u3-museum-aot-renderer-stream-hash-cached/`. Keep `BB_PREP_WORKERS=1`, `BB_RING_CACHED=1`, flush interval 10, FSR/upscaling and sharpening off for the initial 540p30 comparison. Keep frame generation disabled during baseline native FPS benchmarking.

| Metric | Measurement |
|---|---|
| Native FPS and 1%/0.1% lows | Game frame timestamps |
| Displayed FPS and present interval distribution | Actual presented/shown frame telemetry; separately count generated frames |
| CPU usage and sampling | Overall and per-thread CPU time, hot functions, active wait/present pacing overhead |
| GPU time | Native graphics duration separated from generator work and output blits where supported |
| Frame-generation work | Per generation batch timing, per-output count, copy and synchronization timing, skipped/warm-up/late work |
| Latency | Source-frame-to-present timing and input-to-display measurement where practical |
| Memory | RSS/PSS after the timed interval, AHB allocations, generation resource size, GPU/host copy traffic |
| Thermal and power | CPU/GPU clocks and all available sensors, battery temperature, discharge watts, energy per native and displayed frame |
| Correctness | Output screenshots/video, artifact inspection, validation logs, engine/driver errors, AOT fallback and dirty state |
| Refresh | Actual display mode and present timing feedback; separate 60/90/120 Hz tests |

Compare no generation and LSFG 2x in two or more interleaved cooled runs. Add FSR 3.1 2x as a reference under matching conditions if it is functional on the phone; compare 3x/4x only after 2x is usable. Benchmark 540p and 720p, then evaluate higher output sizes. The current 540p museum native GPU busy time is about 21.7 ms out of a 33.3 ms frame budget. Extra work must fit the remaining budget to preserve native 30 FPS; frame generation is not guaranteed to have enough headroom at higher multipliers or resolution.

**Acceptance:** real 30 FPS remains stable within run variance, generated frames are genuinely shown at the achievable multiplier, timing is reasonably even, no new severe artifacts or progression regressions, and power/thermal/latency cost is reported. Do not accept a mode that merely raises an overlay counter or materially lowers native FPS.

## 7. Implementation order and deliverables

| Stage | Deliverable | Verification checkpoint |
|---|---|---|
| A | Preserve accepted renderer work, inspect reference source and licenses, pin engine | Build and provenance report |
| B | Native engine build and standalone synthetic/transport test | Android generated intermediate and validated synchronization |
| C | Shared presenter 2x integration, safe fallback, diagnostics | U3 starts and shows generated frames with existing AOT code |
| D | DLL import, provider and settings, FPS counters and display policy | User can select/launch, errors recover |
| E | 3x/4x, efficient GPU sync and pacing | Measured frame pacing, native FPS and latency |
| F | U1/U2/U3 gameplay verification and interleaved benchmark | Results, visual compatibility, power and thermal data |
| G | Package and documentation | Locally signed APK, instructions, exact dependencies and limitations |

Start with A/B locally and perform desktop compilation and mock/synthetic tests before requesting phone time. Real Adreno external-memory behavior and frame generation must be verified on the phone; no claim of supported gameplay before the evidence exists. The initial 2x integration may be straightforward given the shared presenter and historical reference, but reliable production support depends on engine/DLL compatibility, GPU transport, performance, and pacing. No GitHub push without explicit authorization.

## Implementation checkpoint (2026-12-21)

The first device-test candidate is built. It is intentionally conservative until the S25 validates the transport, and implements the following:

- Engine `libbloodframe.so` built using NDK r30/API 33 from the pinned Bloodframe revision. The old DXBC submodule URL returned repository-not-found. Recovered its preserved source from `AlkaidLab/lsfg-vk-android-legacy` commit `d35751e42ca44e11c46c7c33243faf7f88087081`, whose README identifies the vendored source as the required original commit `78ab59a8aaeb43cd1b0a5e91ba86722433a10b78`. The build script pins this mirror as well and compares the local C API header to the upstream header. Actual license notices (MIT Bloodframe, MIT pe-parse, MIT volk, zlib/libpng DXBC) are included in the APK.
- Native `LosslessFrameGenerator` adapter in `vk_lsfg.{h,cpp}`, selected from `Presenter::Present` only when LSFG is on. It uses the same real-frame compositor and swapchain as the FSR path. It shares input/output AHardwareBuffers with the engine using the selected driver and matching UUIDs. First candidate uses bounded fence and engine waits, and copies generated output into existing host-owned frame images before presentation. This is a correctness-first transport; sync-fd pipelining and eliminating the intermediate output copies remain optimization work after device validation.
- The existing provider settings now include LSFG; launcher and overlay offer multiplier 2/3/4, flow scale and quality/performance. Launcher imports the user's PE x86-64 DLL into app-private storage atomically, and sets the native path. No proprietary DLL or extracted shaders are inside the APK. Existing game data and AOT packages are untouched. The existing overlay receives separate real/generated presentation submission rates. The LSFG path uses timed sleeps for pacing and the existing behind/drop checks. Android display mode negotiation and actual scan-out confirmation for 3x/4x still require device validation.
- Missing/unsupported engine, DLL or AHB capability, generation failures and transport timeouts log the error and disable the provider in memory. Engine initialization and teardown, live settings changes, context resizing and history resets are implemented; their actual driver behavior is untested. If the selected GPU cannot allocate/import the default RGBA16F share images, test `BB_LSFG_FORMAT=rgba8`. The test APK is not yet installed.

### Evidence

- Desktop shader extraction check of supplied DLL SHA-256 `d8bde39e48f7ea12ad3e709354d3c321d3e470ea4db617e3fc64bf0becb3cd43`: 52 recognized shader names. The DLL lacks embedded compatible FP16/FP32 SPIR-V at the expected resource IDs. All 52 required DXBC modules successfully translated to SPIR-V in a separate host executable, using the same engine extraction and translation code. This verifies parsing/translation only; shader execution needs the phone. Details: `out/lsfg/dll-check.txt`, `out/lsfg/dxbc-check.txt`.
- Android ARM64 renderer, loader, and synthetic LSFG transport test cross-compiled successfully. Engine exports the nine expected C API symbols and has AArch64 ELF architecture. Package identity `dev.unchartedandroid.aotdev` verified and APK signed with the existing development key. APK archive includes `libbloodframe.so` and license notices, and excludes Lossless.dll.
- Desktop GPU regression `out/gpu/pipeline-bind-test` passed (compute and all 16 graphics outputs), including submission and binding paths. This test does not execute LSFG.
- Actual Android transport and generated image correctness, frame pacing, native FPS and thermal/power cost remain unverified.

### Artifacts and next device testing

- `out/lsfg/apk/uncharted-android.apk`, signed development APK, ready for isolated install.
- `out/lsfg/lsfg-transport-test`, Android headless synthetic test using the production adapter. For a direct ADB shell test arrange its dependent APK native libraries in an isolated test directory, set `LD_LIBRARY_PATH` to that directory, and pass the private local DLL copy's path. The shell test may use the system driver; actual game testing verifies the selected Turnip driver. The test first sends synthetic moving rectangles, checks warm-up and nonempty/distinct outputs, and tests context cleanup.
- `out/lsfg/symbols/` matching game renderer/loader/engine for diagnostics. Engine build: `bash android/scripts/port-arm64/build_bloodframe_android.sh`; Android application packaging accepts `LSFG_ENGINE_DIR` for local engine and notices.

First phone session: install the isolated development APK, transfer the user's DLL to a local phone download folder, import it via the launcher, and run the synthetic transport test or first diagnostic game launch. Start with LSFG 2x, performance model, flow 0.75, 540p30 and the existing one-worker cached-ring renderer settings. Confirm actual generation, shader set (expected translated DXBC), source and generated presents, logs and visual output. Then proceed to the GPU-side synchronization and output-copy reduction work using measured results. User requested no additional PGO.

### First phone validation and discovered shader issue

The original prototype rebuilt its context each frame because generation latency was included in the inactivity threshold (207 context creations, about 370 ms per frame, 2.5–2.7 FPS). The reset fix measures inactivity from completion of the previous frame and uses a two-second threshold. Updated APK: `out/lsfg-reset-fix/apk/uncharted-android.apk`. Phone logs subsequently confirmed 30 native + 30 generated presents/s, 5.1–5.4 ms transport+generation in the stationary 540p museum and roughly 15.7 ms in the collection menu. This is functional presentation throughput only.

Generated frames alternated between normal and doubled/shifted imagery, including stationary text. The user's 67-second recording in the project root reproduces the problem at 58 seconds during museum gameplay. Extracted consecutive frames: `out/lsfg-reset-fix/user-video/58s.jpg`. The user's 100% flow test did not resolve it, and 3x looked more stable than 2x or 4x.

The pinned Bloodframe's README explicitly documents this specific failure in its DXBC translation path on the Adreno 830 / Snapdragon 8 Elite with Turnip. It reports embedded FP16 SPIR-V resolved the corruption on the Oppo Find N5, with the corruption returning on DXBC. The supplied DLL contains zero SPIR-V magic words, and both the GOW3 copy and the Downloads copy have the same SHA-256. The engine has selected shader set 2 (translated DXBC). Successful host translation is not evidence of correct GPU behavior. The quickest next test requires a legitimate updated Lossless.dll with embedded FP16 SPIR-V, checked locally by the existing extraction test. Import the newer file into the existing app and confirm shader set 0 in the log. Alternative work would require investigating and correcting the upstream DXBC translation/driver behavior using a controlled static-image differential test; neither path is validated yet.

### Translator investigation checkpoint

The root user recording was deleted at the user's request. All 52 baseline translated shader modules pass `spirv-val --target-env vulkan1.3`. A host audit of the original DXVK descriptor binding IDs found no unsorted lists, so ordering of the compact binding renumbering is not a likely explanation. The standalone Android test under ADB shell could not reliably initialize either Vulkan loader (the custom driver crashed inside namespace loading); use the actual app's device context instead. Fixed the standalone test's exported guest stubs and added static RGB MAE/changed-pixel measurement.

The first diagnostic patch `android/scripts/port-arm64/bloodframe-patches/0001-dxbc-diagnostic-options.patch` exposes DXVK's existing workgroup zero-initialization (bit 1), volatile TGSM loads/stores (bit 2), and conservative UAV barrier detection (bit 4) under `BB_LSFG_DXBC_OPTIONS`. The default is unchanged. All 52 modules validate with option masks 0, 1, 2, and 3. The first on-device comparison tries masks 0/1/2/3 separately to isolate shared-memory behavior, using actual Turnip and a deterministic 960x540 static checkerboard and rectangle. Each case runs 24 frames, compares 20 generated frames with identical input using RGB mean absolute error and changed-pixel count, and logs results. No output from synthetic diagnostics is displayed in the game. The diagnostic temporarily selects 2x, and only selects an option automatically if every measured frame has MAE <= 1. Failed candidates are not enabled. This static test is a necessary regression screen; even a passing candidate must also pass moving-image tests and gameplay visual inspection.

Candidate APK `out/lsfg-dxbc-diagnostic/apk/uncharted-android.apk` built, signed and installed over the isolated test app. Launcher was started with prior one-worker/cached-ring settings plus `BB_LSFG_DXBC_DIAGNOSTIC=1`, `BB_FRAME_GEN=lsfg` and `BB_FRAME_GEN_MULTIPLIER=2`. Awaiting user launch to run the actual diagnostic. No claim of a translation fix yet.

### Root cause and automatic workaround (2026-12-22)

Memory-model, arithmetic, optimized-SPIR-V and engine format/model experiments did not resolve the synthetic failure. The stage-readback diagnostic isolated the first unstable texture to the mipmap pass, before optical-flow estimation. Direct shared-image sampling produced 29/32 corrupted static generated frames; copying both imported input images into local GPU memory produced 0/32 failures, all RGB MAE 0.005, with stable input and downstream stage hashes across all complete trace records. Raw captures are in `out/lsfg-stage-readback/phone/` and `out/lsfg-stage-input-copy/phone/`. The user then confirmed ordinary gameplay with copy-input mode had no doubled frames. Logs showed about 30 native + 30 generated presentation submissions/s. The actual defect is correlated with direct sampling of the imported AHB, so changing the DXBC translator alone is unnecessary for this workaround.

The pinned engine patch now automatically selects copy-input transport on the Android Mesa Turnip Adreno 830 path. It uses the existing capability-based transport selector with direct input disabled, allowing direct output where supported and disabling generation if no valid copy path exists. Explicit diagnostic runs can still reproduce the old direct-input transport. All other supported GPUs retain the existing selection. No user workaround variable is required. The library is packaged as `out/lsfg-input-copy-auto/apk/uncharted-android.apk`. The next step is to verify automatic selection and perform controlled capped 540p30 runs at 2x, 3x, 4x; measure actual display refresh and native/display FPS, generation and copy cost, frame times, CPU/GPU utilization, temperatures, RAM, and power. The successful static and visual checks are not a substitute for these benchmarks or U1/U2 validation.
