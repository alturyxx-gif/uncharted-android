# Uncharted ARM64 AOT development

## Baseline

Checkout `2cea0523189f9f8a253bd7b8fd064b6af1acca59`. The FSR submodule had local changes before this work. The Android builder pins FEX `f2b679f6028ce1c38875233aecfcf5d3f8ebecec`, Mesa `mesa-26.2.5`, and libadrenotools `8fae8ce254dfc1344527e05301e43f37dea2df80`. The local Android build reused those dependency caches and used NDK `30.0.16248370`, platform 35, and build-tools 36.0.0.

- Linux `bash build.sh` stopped on GCC's format-truncation warning in `src/runtime_trophy.c`. `CC=clang bash build.sh` completed.
- Android built and the debug signature verified. The alternate package ID was `dev.unchartedandroid.aotdev`. The artifact contains the baseline FEX execution path.
- The pre-change Python suite reported 161 passed, 19 skipped, 13 failures, and 4 errors. Failures covered Windows path handling, synthetic mods and restart fixtures, and missing launcher translations. All four profiler errors involved the sandbox denying localhost sockets.
- ADB listed zero devices after the server started. Device startup, FPS, memory, and thermal results are unavailable.

For a fresh Android build, install the prerequisites at the top of the script and use:

```sh
WORK="$HOME/uncharted-android-work" NDK=/path/to/ndk-r30 SDK=/path/to/sdk \
  APP_ID=dev.unchartedandroid.aotdev bash android/scripts/build_all.sh
```

The script defaults to build-tools 35.0.1. Set `BUILD_TOOLS=36.0.0` to reproduce the local SDK choice. Keep the separate package ID when installing alongside the released app. Re-run the regression tests with `python -m pytest -q tests tools/profiler/tests`.

## Execution path and CPU boundary

The Android launcher resolves the base and update overlay, checks its preparation stamp and invokes `prepareGame` for each executable. JNI calls the C preparer. The desktop counterparts are `scripts/prepare.py`, `scripts/link_modules.py`, and `scripts/content_profile.py`. Preparation extracts ELF information, lays out the main executable and game modules, resolves module imports and relocations, applies preparation-time rewrites, and writes `boot-linked.bin` and content metadata. The loader also applies runtime relocations, import thunks and patch recipes. An inventory of the original executable therefore represents earlier bytes than the ones that actually execute.

`src/probe.c` initializes the CPU API, maps the image and reserves nearby thunk space, initializes the Vulkan renderer, finishes patches and registers executable spans with the CPU backend. It invokes the entry point through `guest_call_on_stack` with the guest argument block and a guest-callable exit callback. `runtime.c` and the PS4 library replacements provide native implementations for imports. The renderer uses `gpu/shim` and the shadPS4-derived video core. The signal path consults the CPU first, then the renderer's page-tracking handler, then speculative memory-read recovery. An AOT backend must maintain this ordering and retain guest-PC information for fatal diagnostics.

Android's `main` target links the FEX backend. FEX owns the executable veneers for `guest_host_function`, call marshalling, per-thread CPU state and translated-PC recovery. Threads set guest stack and GS through the existing API and configure floating-point behavior. ARM64 fibers capture and replace the guest context inside a veneer, including resumption before its return. Kernel wait diagnostics query guest stack and register state. The x86-64 backend calls native guest code and uses its native signal path for the instruction workarounds in `cpu_patch.c`. The Android build scripts, package notices, launcher cache controls, diagnostics and benchmark scripts also refer to FEX directly.

### FEX baseline cache

The cache is enabled by default when kernel support and 4 KiB pages allow it. Its identity includes the fixed image base, image size, executable spans and bytes, and a separate CPU/configuration ID. Runtime-varying import and patch slots are excluded from the byte hash, and blocks reading those values as instruction immediates are marked ineligible. Unstable thunk placement prevents cache reuse. A guard file records failed cache use for recovery. The settings include `BB_FEX_CODE_CACHE`, `BB_FEX_CACHE_LOAD`, `BB_FEX_CACHE_GEN` and `BB_JIT_STATS`.

Measure cold-cache and warm-cache FEX separately. Confirm the warm run actually loaded compiled blocks. For each comparison use the same title/version, checkpoint, repeatable camera sequence, patch settings, driver, resolution, frame cap and shader cache condition. Disable generated frames. Repeat runs under comparable temperatures and report frame-time percentiles, low FPS, CPU/GPU frame timing and utilization, memory, compilation duration, artifact size, and fallback time where available. Include sustained gameplay runs of at least 30 minutes after shorter correctness passes.

## Reference implementations and license decisions

| Reference | Reviewed revision | Application here |
| --- | --- | --- |
| [Bloodborne compiler](https://github.com/ducvd89/Bloodborne-android-rebuild-tool) | `6ebb33b0c729a3942fddaa03965360c699d7d900` | FEX frontend, separate LLVM lowering, sorted image-relative unit table, FDE discovery with secondary and gap entries, switch recovery and native/LLVM and FEX ASM differential runners. Its GPL-3.0-or-later license carries section 7 terms for notices and modification marking. Consider it as a separately built tool with its own notices if generalized inputs become available. |
| [Bloodborne runtime](https://github.com/ducvd89/Bloodborne-Android) | `d9750900a6472eedc511748e1e640a8798533075` | GPL-2.0-or-later CPU backend demonstrates per-thread register state, ARM64 bridge assembly, indirect dispatch caching, unwound returns, and dirty entries based on changes to executable bytes. Unit ABI, game-specific hooks, runtime image layout and assumptions in bridge signatures need verification or adaptation. |
| [God of War III fork](https://github.com/erickmendes22/gow3_android_daedalus_fork) | `c09b82fbea4415490b7f19c5053cf7f84d1f9e2f` | This checkout carries a FEX CPU backend and a GPLv2 license text. Its CPU glue is a portability reference. |
| [Second Son AOT branch](https://github.com/erickmendes22/iss_android/tree/feature/second-son-arm64-aot) | `0caf8a3e5d2139313bbc1185840b2a860f008b4b` | Local preparation uses title-specific input/module/compiler hashes. CI stages components from separate artifacts and patches an upstream native CPU implementation. Audit the license of each staged artifact before considering reuse. |
| [FEX](https://github.com/FEX-Emu/FEX), [LLVM](https://github.com/llvm/llvm-project), [Uncharted PC](https://github.com/Supermedo/uncharted_pc) | See baseline and [Android notices](../android/LICENSES.md) | FEX is MIT, LLVM is Apache-2.0 with LLVM exception, and the port's PC-derived sources are GPL-2.0-or-later. Keep component notices for any distribution. |

Bloodborne's compiler docs describe an image-relative ABI with LLVM functions over a shared guest state and an exported unit table. FDEs supply initial bounds, with secondary entries and gap units providing additional targets and dirty-code guards detecting runtime variation. The differential runner compares return registers, stack, vectors and modified memory, and tracks inputs that fault or time out. For Uncharted, collecting skips separately and testing callbacks, fibers and exception resumes requires dedicated coverage. Bloodborne's offsets, identifiers and TSO choices are title-specific. This change imports no source from the reference repositories.

## Desktop experiment

The checkout already includes `ps4lift`, a Remill-to-LLVM lifter, a PS4-specific Remill semantics overlay, a trace dispatcher, and an existing libc differential harness. `build_aot.py` makes the inventory-to-shared-library step repeatable with bounded concurrency. It records the input image, range list, lifter and output SHA-256 digests, the target and load base, and per-chunk counters. It requires a new output directory and publishes it only after successful linking. It rejects reported lift failures, missing blocks, error stubs, x87 stubs and async hypercalls. Indirect dispatch and synchronous hypercalls require runtime coverage. Function seeds and trace counts alone cannot establish executed or executable coverage.

Build the existing patched Remill using `android/scripts/wsl/setup_remill.sh` and `android/scripts/remill/apply.sh`. The setup targets LLVM 22 and the overlay references Remill `56918a8c2554088e93389e97d292f4035286506c`. Use a compatible LLVM for the lifter and code generator, including matching bitcode versions. Build the lifter with the Remill install and patched dependency prefixes:

```sh
cmake -S android/tools/ps4lift -B /tmp/ps4lift-build -G Ninja \
  -DCMAKE_PREFIX_PATH="/path/to/remill/install;/path/to/remill/dependencies/install" \
  -DCMAKE_CXX_COMPILER=clang++-22 -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/ps4lift-build
python android/scripts/inventory/extract_code.py /path/to/extracted/game /tmp/ps4-inventory
python android/scripts/lift/build_aot.py /tmp/ps4-inventory/eboot.json /tmp/eboot-native \
  --ps4lift /tmp/ps4lift-build/ps4lift \
  --codegen-clang "$(command -v clang-22)" \
  --clang /path/to/ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/clang
python -m pytest -q tests/test_aot_build.py
```

The same inventory script can identify big2, big3, libc and libSceFios2. Each invocation handles one unlinked, single-executable-segment image at a fixed guest load base. The output is an experimental `ps4rt` library for the harness. The tests exercise packaging and failure handling with a substitute lifter. A separate cross-link smoke run used the real NDK Clang and existing runtime, with synthetic LLVM bitcode standing in for lifted code. AArch64 ELF format and successful linking were verified on desktop. The local NDK uses LLVM 21 and CMake could not locate the patched Remill package for the LLVM 22 lifter. Guest translation and native execution still need verification with the real lifter and an ARM64 runner.

## Runtime integration and remaining validation

Use the prepared image layout, module identities, and effective patches as compiler inputs. Runtime-generated veneers need stable guest identities or validated indirection. Record immutable code fingerprints and track writes to executable pages, including renderer-related protection. A cache manifest for the eventual launcher must reject mismatched images, versions, patch sets, CPU requirements and ABI before loading. Digest integrity alone cannot establish who produced an imported native library.

Keep the renderer and the current CPU call sites stable. Extend the guest state and ABI to cover full flags, vector and FP state, segment bases and arbitrary valid resume points. The existing `GuestContext` is sufficient for its present fiber interface but is only a subset of architectural state. Verify signature-aware import and callback bridging, float and aggregate results, TLS, stack restoration, memory ordering and split atomics. Validate software faults, native-to-guest PC reporting, game unwinding, renderer page protection, and dynamic invalidation before gameplay. Prefer separate FEX profiling and recompilation until a complete state transfer can be demonstrated.

The prototype has no launcher integration or gameplay backend. Physical device tests, instruction differential results, full collection support, and standalone gameplay benchmarks remain open.

## Phone comparison (S25 Ultra, 2026-12-17)

The first comparison timed seven tiny kernels (4–10 x86 instructions) one guest call at a time. Under QEMU that put the reference compiler 3.5x ahead of Remill, but each timing was dominated by the cost of entering guest code (state setup, dispatch), not by the translated code. `tests/aot/kernels.S` now also has looping versions (`aot_loop_*`): one guest call runs the workload n times, so a timing is the translated code's own cost per iteration. They are checked against the native x86 oracle like the other kernels (all variants match on desktop QEMU and on the phone). `AOT_LOOPS_ONLY=1` skips the per-call timings. The FEX harness crashes after ~100k short calls (jump to address 1 in the second kernel); not investigated, the loop timings avoid it.

Pinned to a prime core (`taskset 80`, 4.47 GHz), median of 5 rounds, ns per loop iteration, all checksums equal:

| Variant | integer | flags | SIMD | memory | atomic | direct call | indirect call |
|---|---|---|---|---|---|---|---|
| FEX, warm cache, TSO (port default) | 1.26 | 0.93 | **0.90** | 2.98 | 7.19 | **1.27** | **2.21** |
| FEX, warm cache, no TSO | 1.13 | 0.93 | 1.01 | 1.83 | 7.20 | 1.28 | 2.21 |
| Reference (FEX frontend + LLVM), relaxed | 1.48 | **0.52** | 3.38 | 1.58 | 7.19 | 3.86 | 4.94 |
| Reference, conservative ABI | 1.51 | 0.45 | 3.37 | 1.58 | 7.19 | 4.08 | 5.29 |
| Remill, intrinsics inlined | 1.52 | 0.68 | 5.55 | 3.01 | 7.20 | 3.82 | 7.47 |
| Remill, inlined + ABI dead stores | 1.23 | 0.65 | 5.54 | 3.00 | 7.19 | 3.82 | 6.13 |
| Remill, separate runtime (unpinned run) | 15.5 | 14.8 | 5.6 | 20.3 | 15.5 | 16.2 | 25.3 |

Rounds varied by up to ±35%; the differences above that are larger than that are real. Logs: `uncharted-work/aot-bench/phone-loop-1805/` (full harness, unpinned, 3 rounds) and `phone-loop-pinned/`.

Findings:

- **Warm-cache FEX is not the slow baseline the plan assumed.** Neither compiler beats it overall. The reference is faster only on flag-heavy code (1.8x) and, without TSO, on memory (the fair comparison there is FEX without TSO: 1.83 vs 1.58). It is 3.7x slower on SIMD, 3x on direct calls and 2.2x on indirect calls.
- **Why, in the reference's ARM64 output:** an XMM register is an `i64` pair in LLVM, so the SIMD loop moves both halves between general and vector registers every iteration (4 cross-domain moves). At every guest call it stores the guest registers to the state block, pushes the return address, calls the unit, reloads, and compares `rip` with the expected return. FEX keeps guest registers in host registers across blocks (static register allocation) and links blocks directly.
- **Remill is out:** slower than the reference everywhere except flags, and 10x slower without cross-module inlining.
- **Consequence for game code:** U1 alone has ~117k direct and ~33k dispatched calls, plus a lot of SIMD math, exactly where the reference loses most. As it stands, switching the game to it would likely make the CPU side slower than today's warm-cache FEX.
- **What it would take to win:** keep vectors as LLVM vectors across blocks; a calling convention that passes guest registers in host registers between units (no state-block round trip per call); and only then whole-function optimisation can pay off. Those are changes to the compiler's lowering and ABI, not tuning.

The phone is GPU-bound in the scenes measured so far (FPS follows the GPU clock), so even a faster CPU backend would mostly lower CPU load and heat, not raise FPS directly.

## Reference compiler improvements (patch 0002)

The causes found above were fixed in the reference compiler (`android/scripts/reference_compiler/patches/0002-uncharted-performance.patch`, description in its README): XMM values kept in vector registers, `-O3` with inlining inside a shard, alias tags separating the guest state from guest memory, the callee's dirty test at the call site, a register calling convention between units (`--reg-calls`: arguments, `rsp` and the results in host registers; the state stays complete) and an inline dispatch cache (`--dispatch-cache`).

Phone, prime core, median of 5 rounds, ns per loop iteration (logs `uncharted-work/aot-bench/phone-v6`, `phone-v7`):

| Variant | integer | flags | SIMD | memory | atomic | direct call | indirect call |
|---|---|---|---|---|---|---|---|
| FEX, warm cache, TSO | 1.31 | 0.95 | 0.90 | 2.98 | 7.20 | 1.27 | 2.21 |
| Reference, original (relaxed) | 1.52 | 0.45 | 3.38 | 1.58 | 7.19 | 3.86 | 4.80 |
| `-O3` (vector fix, inlining, tags, call-site dirty test) | 1.31 | 0.52 | 0.89 | 1.58 | 7.19 | 1.35 | 4.80 |
| `-O3 --reg-calls --dispatch-cache` | 1.54 | 0.45 | 0.89 | 1.58 | 7.19 | 1.35 | 1.58 |

- The integer loop is the same code in every variant and moves between 1.31 and 1.54 ns from build to build (FEX's figure moves the same way across runs); most likely code alignment. Not investigated.
- Memory is not a like-for-like comparison: the reference runs without TSO, FEX's no-TSO figure is 1.83.
- Indirect calls: the hardware counters (`simpleperf stat`, user mode) showed fewer instructions than FEX (480M vs 572M) but 7x the backend stall cycles (143M vs 21M) and no branch misses. The callee loaded `rsp` from the state right after the caller stored it, and the core replayed that load on every call. With `rsp` in the convention the stalls dropped to 2M.

Whole linked U1 image (eboot + libc.prx + libSceFios2.prx, 24,952 functions, 28,554 units), 4 threads:

| | `-O2` | `-O3 --reg-calls --dispatch-cache` |
|---|---|---|
| lift failures / trap units | 0 / 0 | 0 / 0 |
| `.text` | 25.3 MB | 33.1 MB |
| library | 28.5 MB | 38.2 MB |
| wall time | 70 s | 136 s |
| peak RSS | 1.65 GB | 2.38 GB |

Correctness checks, all against the original compiler or the native x86 result:

- FEX ASM test suite through the in-process JIT at O2, O3 and O3 with register calls: 1,754 pass, the same 6 fail as with the original compiler (x87 precision). Null, resume, hook and variant self-tests pass in every mode.
- Loop and call kernels: every variant matches the native oracle under QEMU and on the phone; with each of the 14 units marked dirty in turn (`AOT_DIRTY_UNIT`) the results stay correct and the dirty entry counts match the original compiler's.
- Differential tests on every 10th function of U1, U2 and U3 (2,164 / 3,113 / 4,441 functions, 8 random inputs each) at O1, O3 and O3 with register calls: identical results to the original compiler. The 6 mismatches are all in functions using `rcpps`/`rsqrtps`, whose approximations differ between x86 implementations by design. Most functions are skipped because random inputs make them fault; the test covers the rest.
- `bb-recomp-difftest` workers are now not dumpable: each expected seccomp kill used to start systemd-coredump, and about 30,000 of them froze the PC (it restarted at 18:33 on 2026-12-17).

Still missing for the game: the runtime side (load the library, provide `bbr_lookup_c`, `bbr_dispatch*`, `bbr_unwound`, `bbr_dirty_entry`, fill the dispatch cache, fall back to FEX for missing code), the TSO choice (the port runs FEX with scalar TSO; the reference's TSO mode needs its unaligned handlers validated) and game benchmarks.

## CPU tuning and memory ordering (Oryon)

- Until now every build generated **generic ARMv8.2** code: `--host` only reached the FEX frontend, LLVM always used `generic` with `+v8.2a,+lse`. `--host oryon` now selects LLVM's `oryon-1` model, whose extension list matches the phone's `/proc/cpuinfo` (LSE2, RCPC2, FlagM2, FRINTTS, FP16, DotProd, I8MM, BF16; no SVE). The register file is fixed by the architecture (31 general, 32 vector registers on every Armv8/9 core); what is tuned is instruction selection and scheduling.
- On the loop kernels the scheduling model makes no clear difference (indirect 1.69 vs 1.58 ns, direct 1.39 vs 1.35, rest equal): too small to show it. Decide on real game code.
- **TSO is required:** the strengthened litmus test (`tests/aot/tso_litmus.*`, continuous message passing, 20M checks per run) catches reordering in 5 of 6 runs of a relaxed build on the phone (2–25 reads per run saw data < flag); the sixth gave no output (probably a timeout). The game must use the TSO lowering, as FEX does today.
- **Unaligned ordered accesses on the phone:** LDAPR/STLR work at any address inside a 16-byte block and raise SIGBUS across a 16-byte boundary (measured). FEX backpatches such a site after the first fault; a read-only AOT library cannot, so the LSE2 lowering tests for a crossing inline (2 instructions and a predictable branch) and uses a plain access plus a barrier for it.
- Results, ns per iteration, memory loop (unaligned loads and stores): FEX TSO 3.00, original reference TSO lowering (natural-alignment check, helper call when unaligned) 5.14, **LSE2 TSO lowering 1.98**, relaxed 1.78. Other kernels unchanged by TSO. Litmus test with the LSE2 TSO build: 6/6 runs pass, aligned and with the data slot across a 16-byte boundary.
- Whole U1 with the final settings (`--host oryon --scalar-tso -O3 --reg-calls --dispatch-cache`): 0 lift failures, 0 trap units, `.text` 48.2 MB (library 53.3 MB), 169 s, 2.9 GB peak. A first try left 596 trap units: with FRINTTS the frontend emits `Vector_FToISized`, which the lowering lacks, so the frontend no longer gets FRINTTS (LLVM still does). TSO alone grows `.text` from 25 to 40 MB at `-O2` (a check and a fallback block per heap access; stack accesses are already non-TSO in FEX's frontend, `IsNonTSOReg`). Whether the size costs anything through instruction-cache misses has to be measured in the game.

## PC runtime correctness follow-up (2026-12-17)

The U1 music and dialogue failure was reproduced using isolated copies of the same save, the same 60 FPS cap and `BB_AUDIO_TRACE=2`. Native x86 execution produced 14,409 decoder records in a 90-second run, with no zero-output records. The existing O3 x86 AOT library produced 14,586 zero-output records. A separately compiled O2 library (resume entries and ABI-unsafe ranges enabled, register calls and dispatch cache disabled) produced 14,496 zero-output records. This rules out the tested optimization settings as the cause of this failure.

The AOT host-call bridge clipped stack arguments using the suspended thread's stack limit, including when a fiber had switched to a separate heap stack. `sceAjmBatchJobRunSplitBufferRa` receives its output-buffer information in those stack arguments. The fix obtains the current fiber's checked stack limit and uses it when the guest stack pointer belongs to that fiber. The first repaired ATRAC9 jobs produced the same PCM byte and frame counts as native execution. A subsequent 90-second AOT run produced 14,357 decoder records with no zero-output records. An isolated four-minute AOT run through the collection menu, U1 menu and boat combat produced 199,430 decoder output records, no zero-output record with nonzero input, and no AOT STOP record. In a subsequent PC AOT playtest with a controller, the user confirmed that both music and voice lines play correctly. The user also confirmed that the donut-shaped ring during explosions persists. Its cause remains unknown.

The PC AOT host bridge now also respects registered Microsoft x64 ABI callbacks, including RCX/RDX/R8/R9 argument placement and stack shadow space. The regression tests exercise the actual fiber-bound calculation and host bridge, including stack truncation, fiber switching, mixed integer/floating-point Microsoft ABI arguments and SysV stack arguments.

Verification: `CC=clang bash build.sh` succeeded and `python -m pytest -q tests/test_aot_*.py` passed all 11 tests. The broader `build.sh --test` invocation encountered unresolved symbols while linking the existing pad test harness. These results are PC x86-64 validation only. They do not establish Android ARM64 gameplay compatibility or a comparative FPS improvement.

## U2 PC AOT smoke test (2026-12-18)

After a reboot, restored the pinned reference compiler checkout and build tree from the local backup, applied performance patch 0002 to the already patched 0001 source, and rebuilt `bb-recomp`. Compiled U2 from the 1.02 linked runtime image and recorded extra entry/unsafe ranges with `--target x86_64 --host oryon --scalar-tso -O3 --reg-calls --dispatch-cache --resume-entries --verify-llvm --jobs 4 --mem-fraction 0.35 --resume`. The compiler completed all 64 shards in 510.7 seconds, with 34,497 functions, 42,466 units, zero lift failures and zero unsupported-operation trap units. The library was 166.25 MB according to the compiler (158.40 MB text), peak RSS 3.70 GB. Local artifacts are in the ignored `out/aot-u2/` directory so they survive a reboot. The converted library is private game-derived code.

At 1280x720 internal resolution and a 60 FPS cap, native x86 U2 reached the title screen and the saved opening train checkpoint. The AOT run matched all 42,466 unit image hashes with zero differences. Strict AOT mode (no fallback) reached the same title screen and train scene, and scripted lateral movement moved Drake along the hanging train. During approximately two minutes of runtime there were 22 FPS log samples, predominantly 60 FPS, no AOT STOP or missing-code log, and 167 successful ATRAC9 initializations. The game opened the train-climb music stream. The native and AOT screenshots and logs are retained locally under `out/aot-u2/validation/`. Audio playback, completing the train climbing sequence, later chapters, and the Android ARM64 backend remain unverified. These frame rates are smoke-test observations under a cap, with compilation running concurrently during the native reference; they are not a controlled performance comparison.

### U2 120 FPS profiled gameplay (2026-12-18)

Ran the same 1280x720 opening train checkpoint for 60.022 seconds after loading, with the frame cap raised to 120, frame generation disabled, detailed JSONL profiling (`BB_PROFILE=2`, `BB_PROFILE_OVERLAY=0`, `BB_PROFILE_PATH`), audio trace level 2 and scripted lateral/climbing inputs. Stopped the game at the end of the interval. The rendered scene and movement were checked by screenshots.

| Metric | PC x86-64 AOT |
|---|---:|
| Native frame events | 7,169 |
| Average FPS | 119.44 |
| 1% low / 0.1% low FPS (inverse mean of slowest intervals) | 88.56 / 72.66 |
| P50 / P95 / P99 / P99.9 frame interval (ms) | 8.333 / 8.451 / 10.120 / 12.771 |
| Longest frame interval (ms) | 15.06 |
| GPU busy time, mean / P95 (ms) | 3.114 / 3.252 |
| Process CPU utilization (equivalent logical cores) | 3.99 |
| Mean RSS / reported peak RSS (MiB) | 2,832 / 2,982 |
| Dropped profiling records | 0 |
| AJM jobs / zero-output jobs with nonzero input | 42,320 / 0 |
| AOT stops / missing-code logs | 0 / 0 |

The raw capture, timestamps delimiting the gameplay interval, configuration and log are under the ignored `out/aot-u2/validation/profile120/` directory. These are one checkpoint's PC measurements with the frame cap and diagnostics enabled; Android performance and progression beyond that checkpoint remain unverified.

## U3 PC AOT smoke test and 120 FPS profile (2026-12-18)

Captured a fresh U3 runtime dump with `BB_AOT_DUMP` from the current port at 1280x720. `make_aot_boot.py` restored 74,352 relocations, recorded 72 patched ranges (538 bytes), an 0x8000-byte fixed thunk arena and 48 additional entry points. The compiler used the same O3, resume entries, register calls, dispatch cache, scalar TSO and Oryon settings as U2. It completed all 64 shards in 626.3 seconds, 47,754 functions and 57,506 units, zero lift failures and zero trap units; 211.56 MB library, 201.03 MB text, 4.50 GB peak RSS. Output is saved under ignored `out/aot-u3/`.

Native U3 and strict x86-64 AOT both reached the title screen and the saved Cartagena museum checkpoint at the 60 FPS cap. All 57,506 unit hashes matched the loaded image. Scripted character and camera movement changed the rendered scene. Repeated with a 120 FPS cap and the same detailed profiling and audio diagnostics as U2. The measured interval lasted 60.030 seconds after loading, with scripted character and camera movement. The game was stopped afterward.

| Metric | PC x86-64 AOT |
|---|---:|
| Native frame events | 7,001 |
| Average FPS | 116.63 |
| 1% low / 0.1% low FPS | 80.36 / 48.55 |
| P50 / P95 / P99 / P99.9 frame interval (ms) | 8.363 / 9.575 / 10.437 / 15.721 |
| Longest frame interval (ms) | 28.07 |
| GPU busy time, mean / P95 (ms) | 3.109 / 3.173 |
| Process CPU utilization (equivalent logical cores) | 6.14 |
| Mean RSS / reported peak RSS (MiB) | 3,474 / 3,575 |
| Dropped profiling records | 0 |
| AJM jobs / zero-output jobs with nonzero input | 144,767 / 0 |
| AOT stops / missing-code logs | 0 / 0 |

The raw captures, timestamp boundaries, local configurations, logs and screenshots are retained under `out/aot-u3/validation/`. These results establish strict PC AOT execution of the tested checkpoint, with observed movement and audio decoding. Audio listening, later gameplay progression, the opening fight and ARM64 Android validation remain outstanding. The U2 and U3 scenes differ and the measured results do not establish a speedup over native x86 or FEX.

## Uncapped native x86 versus x86 AOT comparison (2026-12-18)

One 60-second gameplay-only interval per combination, in the U2 train-hanging checkpoint and U3 Cartagena museum checkpoint, on the Intel Core i5-11500 / NVIDIA GTX 1660 SUPER desktop. For both modes of each game, use an isolated copy of the same original save and the same scene-specific warm shader cache, 1280x720 internal resolution, identical renderer settings, frame generation off, `fps_limit=0` / `BB_FPS_LIMIT=0`, 480 Hz guest vblank, and detailed JSONL profiling. Disable AOT-only host-call tracing/dumps and use audio trace level 1 in both modes. Start the timestamped interval only after the scene music has opened, a 15-second settling period has elapsed and a screenshot verifies that the actual level is visible. Leave inputs and camera unchanged during the interval. Verify the end screenshot before stopping each process. All four runs had zero input events, shader compilation events, dropped profiler records, or AOT stops. No missing-code logs were generated.

| Metric | U2 native x86 | U2 x86 AOT | U3 native x86 | U3 x86 AOT |
|---|---:|---:|---:|---:|
| Gameplay measurement time (s) | 60.017 | 60.017 | 60.017 | 60.018 |
| Native frame events | 11,164 | 7,407 | 7,374 | 6,741 |
| Average FPS | 186.01 | 123.42 | 122.87 | 112.32 |
| AOT FPS change | — | -33.65% | — | -8.59% |
| 1% low FPS | 115.95 | 73.53 | 92.32 | 85.09 |
| 0.1% low FPS | 102.69 | 66.72 | 88.03 | 78.57 |
| P50 frame interval (ms) | 6.19 | 8.34 | 8.33 | 8.34 |
| P95 frame interval (ms) | 6.42 | 10.58 | 10.47 | 10.65 |
| P99 frame interval (ms) | 8.45 | 12.64 | 10.65 | 11.31 |
| Longest frame interval (ms) | 12.70 | 16.78 | 12.69 | 13.11 |
| GPU busy per frame, mean (ms) | 3.165 | 3.153 | 3.175 | 3.148 |
| Process CPU utilization (equivalent logical cores) | 5.23 | 4.01 | 5.35 | 6.31 |
| Aggregate CPU time per frame (core-ms) | 28.09 | 32.52 | 43.57 | 56.22 |
| Mean RSS (MiB) | 2,716 | 2,828 | 3,426 | 3,461 |

Aggregate CPU time per frame is process CPU time divided by frame throughput; it includes renderer and host service threads. It rose by 15.8% for U2 and 29.0% for U3. The similar GPU busy times and higher aggregate CPU cost are consistent with CPU-side execution overhead. These are single desktop samples per mode, with no thermal/power measurements or run-to-run variance estimate. Native x86 executes the PS4 instructions directly on an x86 CPU, so these numbers quantify overhead of the PC x86 AOT implementation; evaluation of the production ARM64 AOT architecture will require a warm-cache FEX comparison on Android. Raw captures, interval markers, settings, metrics JSON, screenshots, and the benchmark/analysis scripts are saved locally under ignored `out/aot-comparison-uncapped/`.
