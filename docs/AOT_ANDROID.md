# Android AOT development workflow

The experimental Android backend uses the same AOT dispatcher and guest state as the PC prototype. It reuses the port's ARM64 veneer registry and AAPCS64 host-call stub, routes host-to-guest calls through AOT, and retains FEX's CPUID model for development. `BB_CPU=aot` skips FEX translation and cache generation. The default FEX execution path is still available. The AOT backend is strict and stops on missing code or incompatible unit bytes. The collection menu and initial gameplay of all three games have executed on the Galaxy S25 Ultra. Full gameplay compatibility remains under evaluation.

Packages target CUSA02320 update 1.02 at 640x360, 960x540, 1280x720 or 1920x1080 internal resolution, with the Snapdragon 8 Elite/Oryon feature set and scalar x86 TSO lowering. The launcher checks the game, resolution, original linked image, patch and compiled library SHA-256, and the runtime checks the CPU features, ABI and every unit's live bytes. Imported packages are stored read-only in the development app's private storage. The Android loader and launcher are distributed without converted game binaries.

## Desktop preparation and compilation

Build the port's desktop preparation executable with `CC=clang bash build.sh`. This build itself launches no game. The compiler is a separate checkout of the pinned Bloodborne Android Rebuild Tool revision described in [the reference compiler instructions](../android/scripts/reference_compiler/README.md). Apply patches 0001, 0002 and 0003 in that order. Patch 0003 changes the locally built ARM64 libraries' Android loader dependency to `libmain.so`. Build `bb-recomp` using the reference tool's CMake configuration and Android NDK r30.

Use the existing prepared `boot-linked.bin`, `content.bin` and a 1280x720 patch for each game. The compiler's original ELF and PRX headers must be from the same game/update. See `android/scripts/inventory/prepare_inputs.py` for extracting those headers and linking the modules. The following example assumes U1's prepared files are in `prepared-u1`, the extracted ELF and modules are in `headers-u1`, and the base and update folders are supplied by the user.

```bash
BB_RECOMP=/path/to/bb-recomp \
BB_ANDROID_LOADER=/path/to/android-build/libmain.so \
NDK=/opt/android-sdk/ndk/30.0.16248370 JOBS=4 ALL_RESOLUTIONS=1 \
bash android/scripts/aot/build_android_game.sh u1 \
  prepared-u1/boot-linked.bin prepared-u1/content.bin prepared-u1/u1-1280x720.bin \
  /path/to/Uncharted /path/to/Uncharted-UPDATE \
  headers-u1/eboot.elf headers-u1/sce_module out/compiled-u1
```

Repeat with `u2` and `u3` and their own matching inputs. Each game's default build creates `uN-universal-aot.zip`, which uses one ARM64 library for 360p, 540p and 720p. Pass `ALL_RESOLUTIONS=1` to additionally compile the native 1080p executable layout and publish `uN-all-resolutions-aot.zip` containing both libraries. The 1080p build retains the original movie allocation and texture setup code, whereas all lower resolutions share the existing movie fixes. Each layout is compiled once. Individual native and universal ZIPs are also importable. To retain the older constant-specialized build for comparison, use `BB_AOT_DYNAMIC_RESOLUTION=0 RESOLUTION=960x540` with a matching preset and separate output directory. FPS caps, sharpening, upscaling and frame generation are runtime settings and require no further compilation.

The ten resolution-dependent immediate stores in each game's 1.02 initialization function are converted to fixed relative jumps into the existing thunk arena. The thunks preserve registers and flags, load the requested resolution from a read-only runtime data pool, execute the same stores and return to their original next instruction. The compiler input zeros the pool bytes as it does for ordinary host-pointer pools. The package verifies the thunk layout and stores the SHA-256 of the exact launcher-generated BBPATCH2 preset for every lower resolution. The Android loader selects the appropriate library for the current resolution, validates the exact patch checksum and continues to check every lifted unit's live machine code. Format-1 single-size packages remain supported. A format-3 all-size bundle publishes its active manifest only after both libraries pass checksum and ELF validation. Clearing a shared package clears it for all of its supported sizes.

The wrapper sets `BB_AOT_DUMP_ONLY` and `BB_AOT_ANDROID_PATCHES`, so it skips GPU initialization and exits before guest execution. It reproduces Android's mouse-hook exclusion, U1 floating-point thunk, job-lock validation and default worker scheduling patches. The loader's pointer pools are data segments, zeroed in the compiler input and filled by the live runtime. This makes cross-process code hashes independent of host pointer values. The U1 physics thunk returns via a relative branch, and Android reserves the executable and its thunk arena together to preserve the compiled relative layout and keep the FEX persistent cache available.

The compiler saves completed shards under `work/` and supports restart with `--resume`. Its progress lines are recorded in `compile.log` and printed as it runs. The wrapper verifies the unit ranges and the compiler-input and live-dump hashes, and, if `BB_ANDROID_LOADER` is provided, checks that the runtime exports the required AOT symbols. Only a passing build and matching verification report can publish the game-specific ZIP. The output ZIP is atomically replaced. It contains `manifest.json` and `libbbaot.so`; keep those locally and transfer them only to the user's test device.

## Development APK

The existing Android build process remains the entry point. Reuse the established dependency cache and explicitly choose an isolated package identifier. For the tested Arch Linux installation with SDK build-tools 35.0.0 and NDK r30:

```bash
WORK=/path/to/uncharted-android-work \
SDK=/opt/android-sdk NDK=/opt/android-sdk/ndk/30.0.16248370 \
BUILD_TOOLS=35.0.0 S25=1 APP_ID=dev.unchartedandroid.aotdev \
APP_LABEL='Uncharted AOT Dev' VERSION_SUFFIX=-aot-dev \
bash android/scripts/build_all.sh
```

`APP_ID` keeps the development install and its saves separate from the existing application. The locally signed APK must contain `libmain.so`, `libbbgpu.so`, `libbbprepare.so` and the existing Android dependencies. It does not ship `libbbaot.so`. Install only the development package on an authorized test device. Prepare the original extracted base/update files through the launcher, select any supported size, and import the three matching game-specific universal or all-resolution ZIPs in Native CPU. Import progress and cancellation are available; a failed import leaves the previously published package selected. The clear-library action removes the chosen game's cache for the selected size, including shared packages covering that size. AOT selection takes effect at game start and at collection-menu transitions. An incompatible import or live image stops AOT startup with a diagnostic; select FEX for comparison or recompile the matching configuration.

## Automated checks without opening the game

```bash
AOT_QEMU=/path/to/qemu-aarch64-static python -m pytest -q tests/test_aot_*.py
NDK=/path/to/ndk BB_RECOMP=/path/to/bb-recomp \
FEX_BUILD=/path/to/fex-android ANDROID_BUILD=/path/to/android-build \
bash tests/aot/build_android_runtime_smoke.sh out/aot-android-runtime-smoke
ARM_SYSROOT=/path/to/aarch64-glibc-sysroot ARM_GCC_DIR=/path/to/aarch64-gcc-libdir \
QEMU=/path/to/qemu-aarch64-static \
bash tests/aot/test_qemu_runtime.sh out/aot-android-runtime-smoke
```

The first command checks the ARM64 host-call bridge under QEMU as well as existing desktop tests, deterministic compiler input, package publication, fiber stack boundaries, indirect dispatch cache collision handling and incompatible image rejection. The second builds a synthetic Android FEX/AOT differential runner, without user-owned game files. The third runs the production AOT core under ARM64 Linux/QEMU against the same compiler-emitted objects and compares its results against native x86. It also rejects a deliberately modified fixture image, and runs generated SysV and Microsoft x64 guest calls through the ARM64 bridge (16 integer arguments, nested callbacks and per-thread TLS). This is Linux/QEMU execution with a test veneer registry, not Android device validation.

On the physical test device, the synthetic directory can be copied into an isolated `/data/local/tmp` folder and run with `LD_LIBRARY_PATH=.`. Compare `BB_CPU=fex ./android-cpu-smoke` and `BB_CPU=aot BB_AOT_LIB=./libbbaot.so ./android-cpu-smoke` output against `native.txt` after removing backend diagnostics. The `host/` subdirectory contains `android-host-test` and its own `libbbaot.so`. Run both modes there with `LD_LIBRARY_PATH=..`, including `BB_CPU=aot BB_AOT_LIB=./libbbaot.so` and `BB_CPU=fex`. Each must print the PASS result for its host-call, nested-callback and TLS checks. Then launch the actual games through the development APK. The original installation, save directories and original game data should be kept separate during testing.

## Initial physical-device validation

On the Galaxy S25 Ultra (SM-S938U), the isolated development APK ran the synthetic ARM64 differential fixture in both FEX and AOT modes. Both produced all 136 native-x86 reference outputs, and both passed SysV and Microsoft x64 host arguments, nested callbacks and per-thread TLS. The games were compiled for Snapdragon 8 Elite at 1280x720. Offline verification passed for U1 (28,649 units), U2 (42,451 units) and U3 (57,504 units), with no reported unsupported instruction traps. The actual U1 library loaded with all 28,649 live unit hashes matching and no fallback. The first one-minute loaded gameplay capture averaged 52.45 FPS with a 60 FPS cap; battery temperature rose from 33.2°C to 35.5°C. Initial FEX runs occurred at higher temperature and one ran with its cache disabled; they are diagnostic captures. No controlled comparative performance conclusion is established.

## Galaxy S25 Ultra gameplay measurements (2026-12-18)

CUSA02320 1.02, 960x540 internal rendering, 30 FPS cap, FSR 3.1 and sharpening off, frame generation off, bundled Turnip 26.2.5. Each capture started after the user confirmed the checkpoint had loaded and lasted 60 seconds with no camera input from the test harness. CPU utilization is process user plus system time from /proc/PID/stat across the first and last 5-second samples (100% = one logical CPU). Slowest frame is the maximum of twelve logged five-second windows. PSS is Android dumpsys meminfo at the end of each capture. Battery temperature is the reported battery sensor. Warm FEX runs mapped persistent caches before gameplay. These are single samples, with small thermal differences and manually selected checkpoints, so variance and CPU/GPU frame-time breakdown remain unmeasured.

| Game | Mode | Native FPS | CPU usage | Slowest frame (ms) | End PSS (MiB) | Battery °C start → end | Presentation drops |
|---|---|---:|---:|---:|---:|---|---:|
| U1 opening boat | AOT | 30.0 | 227.4% | 36.2 | 4107 | 38.2 → 38.6 | 0 |
| U1 opening boat | FEX warm | 30.0 | 227.3% | 34.5 | 4453 | 38.8 → 38.9 | 0 |
| U2 opening train | AOT | 30.0 | 156.6% | 35.0 | 2989 | 32.3 → 32.7 | 0 |
| U2 opening train | FEX warm | 30.0 | 157.0% | 35.0 | 3362 | 34.4 → 34.8 | 0 |
| U3 initial gameplay | AOT | 30.0 | 263.4% | 36.2 | 3430 | 35.8 → 36.4 | 0 |
| U3 initial gameplay | FEX warm | 30.0 | 269.1% | 34.4 | 4065 | 36.1 → 36.5 | 0 |

All three AOT libraries passed live unit validation, with 28,650 U1 units, 42,452 U2 units and 57,505 U3 units. Strict execution used no FEX translation fallback. All three sustained the cap. U1 and U2 process CPU usage were effectively equal across modes. U3 measured about 2.1% lower CPU usage in AOT, within the uncertainty of a single run. End-of-run PSS was lower in AOT in all three captures. The 60 FPS trials had substantially different thermal conditions and occasional dropped presentation frames in both backends; they cannot establish a performance advantage.

The dark water in U1 at 960x540 was reproduced in the older profiler APK (revision d5921dacfc93) at guest image base 0x400000, and in current FEX and AOT at 0x12000000. Current FEX at 640x360 rendered brighter water correctly. This resolution-dependent rendering defect predates AOT, and the user elected to defer it. The separate PC explosion ring remains uninvestigated on Android.

Raw local captures: `out/aot-phone-smoke/`, prefixes `u1-540p30-aot`, `u1-540p30-fex-warm`, `u2-540p30-aot-retry`, `u2-540p30-fex-warm`, `u3-540p30-aot`, and `u3-540p30-fex-warm`. Water reference screenshots and logs are under `out/aot-phone-smoke/water/`. The local compiled packages are under `out/aot-arm64/u{1,2,3}/android-540p/`; generated game code remains outside source control.

## U3 museum CPU sampling

Three 60-second Simpleperf captures at 540p30, with the same graphics settings, used `cpu-clock` at 500 Hz. All recorded zero lost samples. The user loaded the museum before each capture. Samples are weighted equally at 2 ms of scheduled CPU time. The indexed lookup change in de84612d replaces binary search with an immutable open-addressed exact-entry index and avoids atomic claims for occupied inline-cache slots. It does not change the compiled game library ABI.

| Backend | CPU samples | Sampled CPU time (s) | Job-worker lookup samples | Lookup share | Battery °C start → end |
|---|---:|---:|---:|---:|---|
| Warm FEX | 65,358 | 130.716 | — | — | 36.4 → 36.9 |
| AOT before | 72,290 | 144.580 | 5,265 | 7.28% | 37.1 → 37.6 |
| AOT indexed | 68,641 | 137.282 | 458 | 0.67% | 37.1 → 37.5 |

The indexed run reduced sampled CPU time by 5.0% relative to the previous AOT run and reduced job-worker lookup samples by 91.3%, while holding 30 FPS. Optimized AOT still spent about 5.0% more sampled CPU time than the earlier warm FEX capture. Temperatures for the AOT pair were closely matched; the FEX capture started cooler. Repeated alternating runs are needed to quantify variance. GPU recording and command-processing threads are now the largest individually identified symbols; further CPU recompilation optimization should focus on the remaining guest execution and runtime transition costs rather than changing renderer behavior.

Raw profiles, reports and logs: `out/aot-phone-profile/u3-museum-{fex,aot,aot-indexed}/`.

## Detailed U3 museum comparison, December 20

The optimized runtime (74b3f883) with the previously validated 540p library completed one AOT and two warm-cache FEX captures in the museum. All used detailed profiling, 30 FPS, 960x540, the same scene, and 500 Hz CPU-clock sampling. Each recorded zero lost samples.

| Metric | AOT | FEX 1 | FEX 2 |
|---|---:|---:|---:|
| Average FPS | 30.03 | 30.04 | 30.04 |
| 1% low FPS | 26.97 | 26.23 | 26.65 |
| P99 frame interval (ms) | 34.54 | 34.93 | 34.60 |
| GPU busy (ms/frame) | 21.74 | 21.80 | 21.81 |
| Sampled CPU time (s) | 115.82 | 119.74 | 120.77 |
| Process CPU utilization (one core = 100%) | 223.6% | 224.1% | 227.5% |
| Mean device battery discharge (W) | 4.52 | 4.94 | 4.73 |
| Peak sampled PSS (MiB) | 4079 | 4214 | 4451 |
| Battery C start/end | 29.3/30.6 | 30.7/31.5 | 30.4/31.3 |
| Peak CPU sensor C start/end | 59.4/61.0 | 60.2/63.7 | 63.7/62.1 |
| Peak GPU sensor C start/end | 49.0/51.3 | 50.9/53.6 | 50.2/52.1 |

AOT used 3.7% less sampled CPU time and 6.5% less mean device discharge power than the mean of the two FEX runs. Process CPU time shows a smaller difference. Temperature and single AOT sample limit the conclusion. The GPU had about 11.5 ms idle per frame in all runs. Raw profiles are in `out/aot-phone-profile/u3-museum-{aot-full,fex-full,fex-full-repeat}/`.

The experimental profile-clustered library failed strict execution at 0xda83e8 and subsequently 0xda7e66. Both offsets are valid call-return sites in the dumped guest image. The initial disassembly incorrectly used offsets into the BBPROBE5 container, which contains a header and relocation tables before the mapped image. The actual fault was an unsorted `bbr_funcs` table: profile clustering reordered the compiler work list, and table emission used that order even though the runtime uses a binary search. The failed library has 38 descending function records, while both baseline and cache-only libraries have zero. The compiler now sorts the emitted function records and the verifier/runtime reject unsorted or inconsistent tables. Hashing the 1,908 sampled compiled function entries with the actual dispatch hash gives 738 entries sharing a bucket at 4,096 slots versus 216 at 16,384 slots. This is a collision estimate from sampled code addresses; indirect call-target frequency requires separate measurement.

## CPU efficiency experiments

The runtime now caches the active emulated fiber's bounds until `aot_context_set` replaces the context and forwards full, validated stack argument ranges directly to resolved host bridges. The fallback still copies and zero-pads short ranges. The native-host benchmark repeats a 16-argument SysV call within guest code, with and without a nested guest callback. Five rounds of five 100,000-call measurements on the S25 show median 18.582 → 16.480 ns/call for the plain call and 111.517 → 107.746 ns/call for the nested case. These synthetic timings include the guest call loop, host dispatch and native call. The fiber bounds cache avoids repeated dynamic TLS lookups even for guest stack changes within a fiber.

The compiler now avoids duplicate caller dirty checks for direct calls across LLVM modules and skips reloading RAX, RSP and XMM0 after a register-result call. The clustered direct-call fixture moves the callee into the same module and emits an inlined clean path; the dirty path still calls the callee. The five-round medians were 1.838 ns/iteration without grouping and 1.768 ns with grouping, with appreciable clock/run variance. A separate old-versus-new fixture comparison measured direct 1.745 → 1.836 ns and indirect 2.803 → 2.826 ns, so there is no demonstrated speedup from the cross-shard change alone. Static metrics for the full game library and a controlled museum profile are needed.

The opt-in TSO loop pass versioned the aligned path of `bbrc_e8f130`: the baseline search loop has `and`, `cmp`, `b.hi` before `ldapr` every iteration; an aligned fast loop now uses `ldapr` directly after a one-time `tst` before entering. The unaligned loop retains the original check and barrier fallback. In an affine eight-byte-stride synthetic kernel with initialized memory, median time was 0.504 → 0.323 ns at offset 0, 0.505 → 0.374 ns at offset 8, 0.812 → 0.832 ns at offset 1, and 0.823 → 0.830 ns at offset 12. All 136 native output records matched Android FEX and both AOT variants, including aligned and unaligned inputs. Ordered-memory litmus passed one million publications and two million atomic increments at offsets 0, 4 and 12. Both compiler instruction-suite modes reported 1,754 passes, 6 existing failures, 192 unsupported and 53 skipped (plus separate x87 80-bit results).

Full U3 static comparison (48 profiled units):

| Library | ARM64 instructions | Host stack load/store instructions | Calls | Load/store instructions | Library MiB |
|---|---:|---:|---:|---:|---:|
| Cache-only | 91660 | 14713 | 688 | 34760 | 169.99 |
| Cross-shard/register-result changes | 90740 | 14694 | 661 | 34557 | 165.39 |
| Combined, with clustering and loop versioning | 92460 | 14707 | 688 | 34819 | 166.37 |

The combined variant trades static code duplication for a shorter aligned hot path. Stack accesses include ABI saves/restores and cannot all be attributed to spills. The table fix was verified against the failed U3 output (38 ordering errors), a clustered synthetic library, and a deliberately unsorted synthetic library rejected by the Android runtime. The combined U3 library built in 618.2 seconds at 9.18 GB peak RSS. All 57,505 units, function ranges, live byte hashes, and runtime symbols passed verification. Package SHA-256 of the library: `944e56968c814e11ce7a41c6c3fec3c3fb915d61fdd173d3aa08355109e45831`.

Raw data: `out/aot-cpu-efficiency/`. The tests cover synthetic kernels and representative game disassembly. The changes have not yet established a full-game speedup. The combined library subsequently completed a 60-second detailed museum profile on the S25 at 540p30 (zero dirty units, fallbacks, or lost CPU samples). The actual loaded SHA-256 was 944e5696…e45831. The intervening runtime-only capture used the old game library (ec94dc09…d7bef).

| Metric | Previous AOT | New runtime only | Combined AOT | FEX mean (2 runs) |
|---|---:|---:|---:|---:|
| Sampled CPU time (s) | 115.818 | 115.188 | 113.202 | 120.256 |
| Process CPU utilization (%) | 223.6 | 223.3 | 218.0 | 225.8 |
| FPS | 30.035 | 30.039 | 30.035 | 30.037 |
| P99 frame interval (ms) | 34.538 | 34.872 | 35.377 | 34.763 |
| GPU busy (ms/frame) | 21.744 | 21.846 | 21.763 | 21.804 |
| Peak sampled PSS (MiB) | 4079 | 4170 | 3899 | 4333 |
| Mean battery discharge (W) | 4.520 | 4.641 | 4.982 | 4.835 |
| Battery start/end C | 29.3/30.6 | 28.9/30.1 | 30.9/31.8 | varies |

Combined AOT used 2.3% less sampled CPU time than the prior AOT and 5.9% less than the mean FEX captures. `bbr_lookup_c` samples dropped 500 → 114 (77.2%), the search loop `bbrc_e8f130` 612 → 575, and dynamic TLS resolver samples 763 → 661. The combined run started warmer and drew more reported device power; it does not establish an energy efficiency gain. Raw profiles are in `out/aot-phone-profile/u3-museum-aot-{efficiency-full,combined-full}/`.

## Further AOT hotspots in the indexed museum profile

The complete symbol report for the 68,641-sample indexed run groups 20,461 samples (29.8%) in the compiled guest library, 30,024 (43.7%) in the renderer, 4,659 (6.8%) in the runtime and 4,533 (6.6%) in Turnip. The following targets are supported by the profile and by inspecting the generated ARM64 instructions.

| Target | Samples | Share of whole process | Source evidence and next change |
|---|---:|---:|---|
| AOT runtime dispatch `Run` | 690 | 1.01% | The compiled dispatcher helpers have the state pointer already but previously called `Current` via Android dynamic TLS. Commit fcd6e624 directly recovers the owning thread using the state at offset zero, verified by QEMU and cross-building. Physical-device measurement remains pending. |
| Dynamic TLS resolver (all callers) | 746 | 1.09% | The profile identifies the linker resolver; some use also comes from runtime fibers and other host facilities. Measure the change above before attempting further TLS optimizations; the entire 746 samples cannot be attributed to AOT dispatch. |
| Host bridge (AotIsHost, AotCallHost, aot_arm64_call_host, bb_call_host) | 794 | 1.16% | The veneer registry is checked twice per host transition and the generic bridge marshals eight integer, eight floating and eight stack host arguments. A unified checked host lookup and bridge specialization based on known signatures could cut work; must preserve variadics, stack arguments, callbacks, fiber switches and return values. |
| Remaining indirect lookup | 470 | 0.68% | The existing compiler emits a 4,096-slot direct-mapped inline cache. Entries are published once, so colliding targets use the runtime index for the process lifetime. Profile-guided initial population, more slots or associative cache lookup merit a controlled compiler experiment. Preserve release/acquire publication. |
| Hot guest unit `bbrc_e8f130` | 725 job-worker samples | 1.06% | Host offsets 0x7a7e050–0x7a7e08c show a tight 8-byte-stride search loop with per-iteration 16-byte boundary checks before LDAPR. Investigate guarded loop versioning or proven alignment in LLVM, retaining the split access fallback for unaligned guest memory. |
| Hot guest unit `bbrc_12e8a20` | 485 job-worker samples | 0.71% | At 0x9b9df20–0x9b9df7c the compiled prologue reserves 288 bytes, saves host callee-saved registers, checks the dirty byte, loads image base and reloads guest state. This supports investigating a more complete register-call ABI, targeted interprocedural liveness, and profile-guided cross-shard inlining. |

The compiler currently emits LLVM modules grouped into address-ordered shards, each optimized at O3 before native object emission. Cross-shard calls cannot benefit from current module-local inlining. Prioritize a bounded hot-call clustering or ThinLTO experiment after measuring call edges. Check generated text size, spill instructions and instruction counts alongside CPU time. Avoid removing memory-ordering safeguards based only on their frequency; compare differential instruction tests, the TSO litmus test, and game behavior.

Full symbol CSV and sampled instruction addresses are in `out/aot-phone-profile/u3-museum-aot-indexed/`. The remaining renderer samples are outside these CPU-backend optimizations.

## Remaining validation

- Extended Android gameplay validation for audio, graphics, guest fibers, saves, lifecycle, progression and game switching. Initial gameplay is verified for the three titles above.
- Compare against warm-cache FEX, with the same game checkpoint, settings, fixed camera, controller input policy, resolution, temperature and measurement window. Capture at least one minute of the loaded level per mode before extended gameplay.
- Full instruction, memory ordering, fault recovery and long-run behavior, including renderer page tracking under ARM64 AOT. Native-PC testing does not establish ARM64 compatibility.
- Safe AOT/FEX fallback or separate missing-target collection. `aot-misses-<game>.log` records missing targets, and the compiler accepts them as extra entries for later builds. No live register-state transfer to FEX is attempted yet.
- Standalone runtime without FEX, portable CPU builds, additional resolutions beyond 540p and 720p, and game versions, on-device compilation and production packaging. The PC-derived U1 donut artifact is still open.

## Resolution-independent compilation validation

The build wrapper automatically produces and compares independent Android-layout dumps. For a manual check with the CUSA02320 1.02 prepared files available, produce independent Android-layout dumps using the three below-1080p presets and `BB_AOT_DYNAMIC_RESOLUTION=1`. Run `make_aot_boot.py` against each dump and compare the resulting `boot.bin`, `.entries` and `.unsafe` files byte for byte. The new package's resolution thunk code must be identical for each size. The dimensions live in the runtime pool, which is deliberately zero in the compiler input. Run `verify_android_aot.py` using the same ARM64 library and compiler input against all three live dumps. The generated package is valid only with the corresponding Android runtime update; old APKs cannot interpret format 2 or format 3 manifests.

The desktop native initializer differential can be performed without opening the game. Map the Android-layout image and thunk arena at their original relative offsets in a private executable mapping, call the resolution initializer at its image-relative entry, and compare the 0x98-byte configuration structure with the result of the original BBPATCH2-patched initializer for the same size. This isolates the ten stores from renderer and movie playback. The local helper `python3 android/scripts/aot/verify_resolution_initializers.py u1 prepared-u1/boot-linked.bin out/aot-universal/u1` performs this comparison using the per-resolution dump directories. Physical-device validation must still test each size through menu and gameplay, including original 1080p movie playback and game transitions.

Initial desktop validation on 2026-12-22 confirmed identical compiler images, entry lists and ABI-unsafe ranges at 360p, 540p and 720p for U1, U2 and U3. The original and dynamic initializer outputs matched all 152 bytes in all nine cases. U1 compiler inputs at 30, 60 and 120 FPS also matched byte for byte. The AOT test suite passed 21 tests with the local QEMU executable configured. Full game rendering and sustained performance at each resolution require the physical-device runs.

To execute the actual generated ARM64 initializer bodies under QEMU using the isolated Linux test dispatcher, retain the compiler's `.o` files and run:

```bash
ARM_SYSROOT=/path/to/aarch64-glibc-sysroot QEMU=/path/to/qemu-aarch64-static \
  bash tests/aot/test_qemu_resolution_initializer.sh u1 \
  prepared-u1/boot-linked.bin out/aot-universal/u1 \
  out/aot-universal/u1/1280x720 out/aot-universal/u1/qemu
```

Use the native variant's object directory and pass `--resolution 1920x1080` for its initializer. The test checks generated ARM64 results against the original x86-64 initializer and verifies RDX and stack restoration. The small test dispatcher is intentionally limited to the initializer; production Android callbacks, threads and rendering are covered by separate runtime and phone testing.

The full `ALL_RESOLUTIONS=1` wrapper was also rerun for U1 using 540p as the input preset after its initial 720p build. All 64 cached shards were reused for the universal variant, with zero shards recompiled. The generated ARM64 library SHA-256 was identical to the 720p build. The native 1080p variant also reused all 64 cached shards, and the assembled ZIP passed both variant verifications.
