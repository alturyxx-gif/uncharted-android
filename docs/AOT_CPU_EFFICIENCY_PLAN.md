# Uncharted AOT CPU efficiency development plan

## Objective and baseline

Improve CPU efficiency of the native ARM64 backend for all three games on the Snapdragon 8 Elite, while retaining the architectural and game behavior of CUSA02320 1.02. The initial measurement scene is U3's museum at 960x540, 30 FPS, bundled Turnip, upscaling and sharpening off. The controlled scene and camera position are held constant. The compiler is the existing FEX frontend and LLVM implementation, with the Uncharted patch series in `android/scripts/reference_compiler/patches/`.

The working source baseline is `fcdfd770` (runtime), with the combined library `944e56968c814e11ce7a41c6c3fec3c3fb915d61fdd173d3aa08355109e45831` (57,505 U3 units). The 60-second December 20 capture verified the exact library, no dirty units, zero fallbacks and no lost samples. It recorded 113.202 seconds of sampled CPU time, 218.0% process CPU utilization, 21.763 ms GPU execution per frame, 30.035 FPS, P99 35.377 ms, and 3,899 MiB peak sampled PSS. The previous AOT profile was 115.818 seconds, and the mean of the two warm FEX captures was 120.256 seconds. Device power was 4.982 W in the latest run, with a warmer starting battery than the previous AOT profile. Energy efficiency requires additional temperature-matched repetitions.

Raw profiles are in `out/aot-phone-profile/u3-museum-aot-combined-full/` and the earlier comparable directories. `docs/AOT_ANDROID.md` records the full methodology and results. The current combined build retains strict AOT execution and its validated function table. The runtime and compiler must preserve arbitrary valid resume entries, host callbacks, fibers, guest stack contents, exception state, dirty-code checks and x86 memory ordering throughout these experiments.

## What the current profile indicates

| Sampled symbol | Samples | Scheduled CPU seconds | Relevance |
|---|---:|---:|---|
| `bbrc_12e8a20` | 614 | 1.228 | Guest function with large prologue/state traffic; direct-call and liveness candidate |
| `bbrc_e8f130` | 575 | 1.150 | Guest search/copy loop; aligned TSO checks already optimized, further SIMD and scalar work possible |
| `bbrc_1cfd0` | 397 | 0.794 | Representative hot game unit for register pressure and memory operations |
| `bbrc_da62f0` | 321 | 0.642 | Job/fiber code; resume-entry and call-boundary correctness is especially important |
| `bbr_lookup_c` | 114 | 0.228 | Remaining indirect cache misses; the larger cache already removed most of this overhead |
| `HostCall` | 451 | 0.902 | Native call transition and complete architectural state at the boundary |
| Android dynamic TLS resolver | 661 | 1.322 | All callers combined; stack-bounds caching eliminated a subset |

These are sampled leaf symbols at 500 Hz. They do not count dynamic guest call edges or identify all spill instructions. Function addresses are image-relative; use the raw dumped image or parse the BBPROBE5 header before disassembling. The largest individual CPU consumers are still renderer threads, `memmove` and hashing. Renderer changes will be measured separately from the AOT compiler experiments.

## Ordered implementation work

### 1. Improve direct-call inlining with profile evidence (first)

The existing compiler groups 48 sampled hot roots and their statically observed targets into one shard. The FEX lifter collects direct branch destinations but does not collect per-site execution counts. The current grouping can consume its budget on roots before adding small callees, and LLVM's generic inlining heuristic may reject calls that are locally valuable. The earlier clustered-table bug has been fixed; the compiler must keep the sorted function and granular-resume tables independent of scheduling.

First quantify the generated functions from the actual combined library using LLVM disassembly and symbol sizes. For each hot root, inspect its direct call sites, host stack accesses, register-state loads/stores, helper calls and guest memory access patterns. Distinguish a function call from a jump to a secondary entry. A profile's PC samples identify hot functions, while actual edge frequency requires additional instrumentation or a call-graph capture. Until edge counts exist, profile-root ranking and static call edges are a heuristic.

Implement a bounded small-callee preference within the existing LLVM compilation shards. Prefer known direct call edges out of hot callers, and use a conservative size limit and per-caller budget. Keep the existing opaque dirty path for a modified unit and the full dispatcher path for a missing or resumable target. Restrict forced or weighted inlining to actual local definitions and clean direct paths; avoid recursive cycles, large functions, unknown exits, or repeated expansion across loop bodies. Measure the emitted clean and dirty paths separately and preserve direct calls when an inlined copy increases footprint without saving dynamic work. Cache keys and package manifests must distinguish every compiler option influencing code generation.

Next extend profiling to collect bounded per-thread hot call-edge records, including caller guest RIP and target guest address, with sampling disabled in normal measurement runs. Use the resulting edge weights to place small strongly connected call groups into multiple size-bounded shards, rather than collecting all hot roots into a single shard. Keep compilation RAM bounded. Compare the new grouping with default order and existing clustering using the same game/function set and target options. Measure actual code size, CPU samples and the percentage of profile-weighted direct edges optimized.

Deliverables: compiler patch, reproducible profile format, static code measurements, direct/recursive/dirty/resume differential tests, synthetic inlining benchmark and a U3 candidate if it passes.

### 2. Guest-state liveness and synchronization (in parallel with the direct-call design, after the first experiment)

Current lowering tracks a may-dirty bitmask across IR blocks and spills dirty guest registers at call, return, syscall and exit. It already omits redundant RAX/RSP/XMM0 reloads on a register-result call. A register's value is observable from the full guest state at native host calls, arbitrary resumptions, dirty-code handling, debug/fault paths and cross-thread fiber transitions. An unconditional register-store elimination across such a boundary is unsafe. Guest ABI caller-saved classification alone is insufficient, because register values can be observed on an unusual return or in patch thunks.

Audit the existing dataflow in `lower_llvm.cpp` (`scan`, `prologue`, `spill`, `fill`, `emitExit`, resume dispatch and `finishRegCalls`) and FEX IR's `StoreRegister`, `LoadRegister` and flag operations. Establish precise read-before-write and write summaries for individual clean units, including partial-register semantics, vector lanes and flags. Derive conservative per-edge liveness for known local clean calls. The initial change should remove only stores that LLVM or a summary can prove overwritten before any read through the callee on every reachable path, with the original state materialized before any slow path or exception/host boundary. Resume paths must begin from materialized state. Dirty and unknown calls need the full state. Do not assume that a guest function has a conventional ABI, especially in port patch caves and fibers.

Measure guest-state memory traffic in optimized LLVM IR, stack/register traffic in AArch64 disassembly, and CPU time in direct-call kernels that deliberately exercise live and dead argument registers. Add targeted tests for partial GPR writes, vector upper lanes, unknown function pointers, nested callbacks, dirty code, tail calls and non-local returns. Compare bit-for-bit architectural output against native x86 and FEX for defined state.

A follow-up may implement a dedicated LLVM pass over the tagged GuestState accesses, using MemorySSA and local function summaries. Start with exact redundant loads/stores in the same clean module. Add cross-module summaries only after the call-boundary contract is verified. Retain a conservative compiler option and separate ABI compatibility for changes that alter the externally visible state convention.

### 3. SIMD lowering and vector register transfers

Use the latest profile to identify vector-heavy units and the specific host instructions consuming CPU time. Audit `lower_vector.cpp`, `lower_ops.cpp`, vector helpers and the FEX instruction suite. Count NEON arithmetic, lane insert/extract, integer-vector moves, scalar floating arithmetic, helper calls and stack spills for the hottest guest units. Record x86 instruction patterns from the mapped image. Existing lowering uses `<2 x i64>` as a 128-bit representation, and LLVM often folds vector casts; inspect actual machine code before assuming an IR cast has a cost.

Prioritize changes that preserve exact semantics and have direct ARM64 equivalents: constant lane shuffles, zero-extension of low-width vectors, packed integer operations, bitwise masks, scalar lane insertion, redundant vector-to-integer-to-vector transfers, and reusable NEON intrinsics where the generic lowering emits extra work. Inspect SSE MIN/MAX operand selection for NaNs and signed zero, conversion saturation/indefinite values, MXCSR rounding mode, x87 state, and vector lane preservation. Avoid enabling fast-math or fusing operations unless the original x86 instruction or its defined semantics permit it. Maintain memory ordering and unaligned access behavior when optimizing vector loads/stores.

Create representative shuffle, packed arithmetic, blend, comparison, conversion and mixed scalar/vector kernels and randomized differential tests. Include exceptional floating inputs, negative zeros, subnormals and rounding modes. Use upstream FEX ASM plus native x86 expected results and physical ARM64 execution. Benchmark the hot vector kernels as loops with identical inputs and report actual native instructions, spills and timing. Keep a change only if correctness holds and it removes meaningful generated work.

### 4. Interprocedural register allocation and calling convention

Current register-call ABI transfers guest `rdi`, `rsi`, `rdx`, `rcx`, `r8`, `r9`, `rsp`, `xmm0–3` and returns RAX, RIP, XMM0 and RSP. Other live guest values reside in GuestState; LLVM allocates host registers according to the AArch64 calling convention. The state remains fully materialized at architectural boundaries. A uniform larger signature may increase host stack arguments, register pressure and saves; increasing the register count without evidence could reduce efficiency.

Use the liveness summaries and profile-selected call edges to decide which guest GPRs and vector values are repeatedly transferred across the hottest clean calls. Inspect AAPCS64 register limits and existing LLVM lowering of the return aggregate. Experiment first with local specialized signatures for frequently linked functions (e.g. callee-saved values that the caller already holds live, or XMM4–7 for vector-heavy calls). Preserve the canonical exported entry wrappers and dispatcher ABI. A clean local direct path may use a narrower or extended signature, while the wrapper materializes/restores all required state when invoked from a resume entry or runtime. Keep the current `bbr_units_c` canonical signature stable throughout the initial experiments. Changing it globally requires coordinated compiler/runtime ABI versioning and rejection of incompatible libraries.

Measure actual ARM64 register allocation, callee-saved pushes/pops, spills, signature marshalling, stack frame size and hot-call latency. Test deep calls, recursive and tail calls, fibers, host callbacks, x86 partial-register writes, flags and vector register state. Verify direct and indirect entry paths both execute the full guest semantics. Consider LLVM ThinLTO or imported hot callees only if bounded shard-local specialization leaves important cross-shard edges; measure compile RAM, size and runtime cost before adopting it.

### 5. Indirect dispatch specialization

The current 16,384-slot immutable cache reduced lookup samples from 500 to 114 in the museum. The remaining lookup cost is only 0.228 CPU seconds per minute, so another global lookup optimization has limited direct benefit. Indirect calls also block inlining and may force GuestState synchronization, which can be a larger opportunity than the cache itself.

Analyze indirect call and jump sites in profile-hot units and collect sampled caller/target pairs. Start with sites that repeatedly resolve to one or two validated targets, such as virtual dispatch. Emit an explicit comparison of the actual guest target against a known guest address (image-base-relative), then use a clean direct path with the normal dirty check and complete state contract. All other targets use the existing cache and generic dispatcher. Do not assume a vtable is immutable or specialize solely from an observed target without checking at runtime. Tail paths must preserve bounded host stack depth. Reject targets outside executable code and maintain fallback and resume semantics.

Evaluate a bounded monomorphic/polymorphic fast path versus the current cache. Budget code growth, count hit rate and misses per site, verify correctness after target changes, dirty-code invalidation and cache collisions. Avoid expanding every cold indirect site. If the indirect profile reveals little benefit, keep specialization optional and focus on direct calls and state traffic. Only enable sites with measured repeatability, and preserve the same runtime address validation as the current cache.

## Experiment and validation procedure

1. Preserve the baseline compiler source, library hash, APK revision, source commit, and all input hashes. Apply incremental versioned compiler patches and retain distinct build directories per variant. Never distribute game libraries or APKs containing converted proprietary game code.
2. Compile synthetic and representative game units with identical LLVM settings and target flags (`oryon-1`, scalar TSO, O3, register calls, dispatch cache and resume entries). Make one change per experiment where practical. Record compiler wall time, peak RAM, output size, machine instruction count, stack accesses, call instructions, and GuestState loads/stores. Static instruction totals include cold paths and do not measure runtime execution frequency.
3. Run the repository regression suite, upstream FEX assembly suite, physical ARM64 synthetic differential tests, and memory-ordering litmus tests. The known upstream baseline has six ordinary runnable failures and separately tracked x87/unsupported cases; compare individual failures with the baseline. Reject new incorrect results. On a full build, verify unit ranges, hashes, sorted function records and runtime symbols. Reject an incompatible library before launch.
4. Use the identical 60-second loaded museum profile at 540p30 with a fixed camera. Record CPU-clock samples and per-thread CPU time, average FPS, 1% and 0.1% lows, P50/P95/P99 frame time, GPU busy/idle, CPU/GPU clocks, all accessible CPU/GPU thermal sensors, battery temperature, RSS/PSS, device power and AOT dirty/fallback counts. Capture both compiler and runtime identifiers from the log. Run a baseline and candidate at matched thermal conditions, alternate order where practical, and repeat until variance is understood. No uncapped runs for the primary comparison. Device power is total battery discharge and includes GPU/display/system work.
5. Extend successful variants to U1 and U2 at 540p30 and other supported resolutions. Repeat collection menu transitions, game starts, gameplay checkpoints, fibers, audio, saves and extended play on the development package. Preserve the original installation and saves. Keep prior working libraries available for regression isolation.

## Decision criteria and possible next work

Prioritize total CPU utilization and sampled CPU time with stable frame pacing and equivalent GPU time. Synthetic speedups qualify as compiler evidence, not gameplay results. Track relative improvements against the current combined AOT baseline and warm-cache FEX. Reject changes that introduce correctness regressions or materially increase thermal demand without compensating performance. Report when a change shows no improvement and keep it experimental or remove it.

If the compiler gains become small, investigate the profiled CPU bottlenecks outside the guest backend independently. Vulkan recorder and draw-pipe threads account for approximately 13% of the latest sampled CPU time together. `memmove` and XXH3 hashing account for approximately 9%; inspect their callers before altering them. CPU-side pipeline and descriptor lookup, redundant memory copying, draw preparation, state changes and GPU synchronization may provide larger total efficiency gains. Use renderer-specific correctness tests and GPU timing to ensure the graphics stay equivalent. Future work may collect sampled hardware performance counters, cache misses, branch misses, and call graphs when the Android profiling interface supports them, then tune code layout and instruction-cache usage for Oryon.

## Implementation checkpoint

The first experimental patch set is 0008–0013, with independently selectable options recorded in the compiler resume key and Android package manifest. `BBR_HOT_INLINE` bounds forced clean direct-call inlining to small local callees of sampled roots. `BBR_PRUNE_ARGS` collects exact callee argument usage in the FEX pre-pass and removes unnecessary argument preparation while keeping all state stores. `BBR_VECTOR_LANES` preserves vector types for partial moves, lane operations and narrow ordinary vector loads. `BBR_XMM_ARGS=8` uses the four remaining vector argument registers across compiled guest calls. `BBR_INDIRECT_PROFILE` guards a predicted direct call by the actual runtime target and falls back to the original dispatch path for other values. `BBR_PRUNE_RELOADS` skips register reloads when a full write before the first read is proved in the call-return block prefix. These are optional experiments, pending performance selection.

The direct-call fixture initially showed identical machine code with bounded forced inlining and the existing clustered O3 optimizer; LLVM already inlined the tested small callee. A new vector-call fixture exercises XMM4–7 and reads the returned vector state over repeated guest calls. The indirect fixture alternates between two target functions, exercising both the predicted path and the fallback. All eight AOT configurations (baseline, six individual options, combined) and FEX produced all 136 native x86 output records on S25 hardware. The vector and eight-register convention assembly tests matched the baseline of 1,754 ordinary passes, six ordinary failures, 192 unsupported, 53 skipped and the same separate x87 results. The indirect profile input for this test used a synthetic return address and target; a representative actual-game edge profile is still needed.

### Measured selection of experimental options

Five alternating rounds on a pinned S25 prime CPU core with the same synthetic input and a warm FEX code cache gave the following medians in ns per loop iteration (the clustered baseline already inlines the tiny direct and vector callees):

| Variant | Direct | Indirect | Vector call | SIMD | Memory |
|---|---:|---:|---:|---:|---:|
| Baseline | 1.344 | 2.133 | 1.568 | 1.139 | 1.702 |
| Hot inline | 1.345 | 2.141 | 1.568 | 0.976 | 1.697 |
| Argument pruning | 1.345 | 2.137 | 1.568 | 1.055 | 1.842 |
| Vector lanes | 1.354 | 2.133 | 1.568 | 0.978 | 1.856 |
| Eight XMM arguments | 1.345 | 2.140 | 1.568 | 1.141 | 1.853 |
| Reload pruning | 1.344 | 2.135 | 1.569 | 0.894 | 1.694 |
| Indirect specialization | 1.347 | 1.822 | 1.996 | 0.900 | 1.707 |
| All options | 1.346 | 2.026 | 1.576 | 1.141 | 2.153 |
| Warm FEX | 1.269 | 2.214 | 1.355 | 1.141 | 3.117 |

Several unrelated kernels varied substantially for options that do not affect their machine code. The direct timing and static code comparison do not establish a gain from forced inlining or reload pruning in this fixture. The guarded indirect path saved approximately 14.6% in the alternating-target kernel but the combined variant did not preserve that entire gain. A profile-driven selection is needed before deploying this option in gameplay.

A second experiment separated the caller and callee into different LLVM shards, with seven alternating rounds. This isolates register transfer from inlining. All six configurations matched the 136 native outputs.

| Cross-shard variant | Vector call ns/iteration | Direct call | SIMD |
|---|---:|---:|---:|
| Baseline | 5.998 | 1.837 | 1.227 |
| Argument pruning | 6.695 | 1.831 | 1.225 |
| Eight XMM arguments | 4.426 | 1.838 | 1.236 |
| Eight XMM plus argument pruning | 4.468 | 1.835 | 1.225 |
| Reload pruning | 6.733 | 1.836 | 1.233 |
| Vector lanes | 6.736 | 1.838 | 1.230 |

The eight-XMM convention improved the cross-shard vector call by 26.2% against the measured baseline. The combined eight-XMM and argument pruning changes reduce static caller loads from 27 to 18, and static leaf loads from 12 to 10. The pruning-only variant did not demonstrate a timing gain. Keep argument and reload pruning, forced inlining and vector lane changes optional until representative game code shows a benefit. The next full-game diagnostic library uses XMM8 plus the already validated TSO and profile clustering, with sampled edge recording. It is intended to gather edge evidence and verify game compatibility, and is not a production benchmark candidate.

The edge recorder split 9,858 observed alternating indirect calls between 4,987 and 4,871 samples, so the 90% dominance threshold correctly selected no site. In a separate direct-call run it observed 19,630 cross-function edges across the two hot caller/callee pairs. The weighted grouping experiment colocated all 19,630 sampled edges within its byte budget, and the emitted function table passed ordering and range checks. The profiling tool emits `edges.json`, `hot-functions.txt`, `direct-targets.txt` and `indirect-targets.txt`. The direct weights will guide multiple bounded LLVM shard clusters; indirect specialization uses the measured dominant target only where the runtime guard succeeds.

Reproduce the reduction with `python3 android/scripts/aot/analyze_call_edges.py <edge-log> <output-directory>`. A future production build uses `BBR_DIRECT_PROFILE`, `BBR_INDIRECT_PROFILE`, optional `BBR_HOT_INLINE` and `BBR_XMM_ARGS=8`, with edge recording disabled. Raw synthetic results and machine code are under `out/aot-cpu-efficiency-next/fixture/`.

Five isolated real U3 units were also lowered with the vector-lane option off/on. These units were selected for high counts of vector transfer instructions in the combined museum library. The total instruction count was 16,176 → 16,184, and the selected `fmov`, `umov`, `smov`, lane shuffle/insert/duplicate/table instructions were 374 → 368. The changes were concentrated in `bbrc_f82290` and `bbrc_f7ea40` (three fewer transfer instructions each). This does not establish meaningful SIMD speedup; the option remains off for the next actual-game candidate. The weighted grouping test's two-shard variant also passed its function-table checks and the one-shard variant matched all 136 native outputs, with median direct timing unchanged at 1.832 ns and vector call timing 2.146 → 2.144 ns. The original grouped fixture already inlined its callees.

### Diagnostic U3 build ready for the next gameplay capture

The full U3 540p library with XMM8, the previously validated TSO loop pass and hot-root clustering, and sampled edge recording has completed. It passed verification for all 57,505 units, sorted function table/ranges, live and compiler-input hashes, and runtime symbols. Its SHA-256 is `ffb21876fc397270a76848de3b6666c7d87386677eefabe6f11458b0cdd930fc`. The signed development APK (`b4476e7d`) is installed on the S25. The diagnostic ZIP `u3-540p-aot-edge-profile.zip` is in `Download/Uncharted-AOT-Dev/`. Import it, load the museum and collect a representative 60-second edge interval. The log is `aot-edges-u3.log` in the development app's external files directory; use byte offsets around the interval to exclude menus and loading. This build has instrumentation enabled; final CPU efficiency comparisons will use a separately generated library with recording disabled, with the measured weighted direct and indirect profiles.

### Measured U3 museum call-edge profile

The diagnostic library ran for 59.9886 seconds in the museum with the correct library hash and strict AOT. No CPU samples were lost and the game log held 30 FPS. The byte-bounded edge reduction recorded 285,846 direct and 84,182 indirect call samples, representing 4,748 distinct direct caller/site/target triples and 1,379 indirect sites. The 165 dominant-target candidates account for 70,935 predicted hits, or 84.26% of all sampled indirect calls. The ten most frequently hit candidates account for 45.52%. Two call-return sites (0xd9ec17 and 0xd9eac7) exclusively targeted 0x12e8a20, with 9,949 and 7,382 samples respectively. The weighted grouping selected 1,016 functions in four compilation shards and colocated 256,600 of 285,387 sampled cross-function direct edges (89.91%). Source profiles are in `out/aot-phone-profile/u3-museum-aot-edge/analysis/`, with the exact sample interval in `edges-museum.log`.

The uninstrumented candidate uses these direct and indirect profiles, eight vector arguments, the previous TSO loop pass and bounded hot direct inlining. Argument and reload pruning and the vector-lane experiment remain disabled based on the isolated benchmarks. Its eventual GPU/CPU/energy comparison must use the same 540p30 checkpoint and detailed profiling conditions as the previous combined build.

The weighted production candidate completed compilation and passed every offline verification check, including all 57,505 unit hashes, ordered function records and runtime symbols. Its library SHA-256 is `06d1117ab75bb51474d53742a7cddc663a24e265f47faaeffbb47c26684dc4bc`. The package `u3-540p-aot-weighted-profile.zip` was transferred to `Download/Uncharted-AOT-Dev/`. Gameplay validation and a controlled CPU efficiency run are pending. The instrumented diagnostic profile is retained separately and is excluded from performance comparisons.

### Weighted production museum benchmark

The actual weighted library `06d1117a…dc4bc` ran for 60 seconds in strict AOT mode at 540p30 with the same detailed profiler. All CPU sampling records were retained; zero dirty units and zero fallbacks were reported.

| Metric | Previous combined AOT | Weighted AOT | Warm FEX mean (two runs) |
|---|---:|---:|---:|
| Sampled CPU seconds | 113.202 | 113.860 | 120.256 |
| Process CPU utilization | 218.0% | 220.3% | 225.8% |
| FPS | 30.035 | 30.036 | 30.037 |
| P99 frame interval (ms) | 35.377 | 35.182 | 34.763 |
| GPU busy (ms/frame) | 21.763 | 21.862 | 21.804 |
| Peak sampled PSS (MiB) | 3899 | 3600 | 4333 |
| Mean battery discharge (W) | 4.982 | 4.640 | 4.835 |
| CPU hottest sensor start/end C | 62.5/64.1 | 60.6/62.1 | varies |
| GPU hottest sensor start/end C | 51.7/54.0 | 50.5/52.1 | varies |
| Battery start/end C | 30.9/31.8 | 29.9/31.0 | varies |

Both AOT runs used the same median CPU policy clocks (2745.6 and 1017.6 MHz) and GPU clock (342 MHz). Weighted AOT showed no additional CPU efficiency gain within this single-run variance, but sampled CPU time remained 5.3% below the warm FEX mean. Peak sampled PSS was 299 MiB lower than combined AOT. Power was lower in the cooler run and is not a controlled energy result. The weighted library's `bbr_lookup_c` including linker thunks changed 120 → 98 samples, `bbrc_12e8a20` 614 → 576, and job/fiber unit `bbrc_da62f0` 321 → 428. Total guest-library samples increased from 17,014 to 17,260 and renderer samples were nearly unchanged (24,663 → 24,712). Raw profiles and symbol report: `out/aot-phone-profile/u3-museum-aot-weighted-full/`. Further work should isolate weighted clustering, guarded indirect specialization and the eight-XMM convention individually against the same game scene before selecting a final configuration.
