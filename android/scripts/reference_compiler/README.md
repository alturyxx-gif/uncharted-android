# Separate reference compiler experiment

This directory contains modifications for the independently built [Bloodborne Android Rebuild Tool](https://github.com/ducvd89/Bloodborne-android-rebuild-tool), originally authored by ducvd89 and contributors. The compiler patches are distributed under GPL-3.0-or-later and the original author's additional terms are preserved here. This is an Uncharted development experiment with no affiliation with the upstream project. The port runtime does not link the compiler.

Apply the patch to reference revision `6ebb33b0c729a3942fddaa03965360c699d7d900` in a separate checkout and build its command-line tools:

```sh
git -C /path/to/Bloodborne-android-rebuild-tool apply \
  "$PWD/android/scripts/reference_compiler/patches/0001-experimental-tso-lowering.patch"
cmake -S /path/to/Bloodborne-android-rebuild-tool -B /tmp/reference-compiler -G Ninja \
  -DBB_RECOMP_PLAYER=OFF -DBB_RECOMP_JOBS=4
cmake --build /tmp/reference-compiler -j4
```

Keep upstream source, copyright notices, and third-party notices with the separate compiler. The version used in this experiment was its LLVM 23 host build and pinned FEX frontend. The patch updates the internal compiler cache version and enables an explicitly selected scalar-only TSO mode matching Uncharted's current FEX defaults.

Aligned scalar TSO lowering uses acquire loads and release stores with alignment checks. Unaligned scalar accesses require external runtime functions `bbr_tso_unaligned_load(uint64_t, uint32_t)` and `bbr_tso_unaligned_store(uint64_t, uint64_t, uint32_t)`. The synthetic fixture supplies single-thread test implementations. A production implementation must preserve x86 atomicity where applicable, including overlapped access behavior and fault handling. Full TSO vector operations receive volatile loads/stores and fences. Full-TSO REP memory-copy/set operations are explicitly unsupported pending a validated atomic implementation. Scalar-only TSO uses the existing non-atomic REP behavior matching the port's FEX configuration.

The compiler's normal guest-state ABI remains version 2. The additional runtime symbols must be resolved with a compatible runtime. The strict packaging driver currently rejects outputs requiring these unvalidated handlers. This experiment is not suitable for gameplay.

## 0002: Uncharted performance changes

Apply after 0001. Measured on the S25 Ultra with `tests/aot/phone_loop_bench.sh` (details in `docs/AOT_DESIGN.md`):

- **Vector values stay vectors.** Partial XMM values are built and read with vector operations (`zextToV`, `lowInt`, `lanesOf`, `wide`), never through `i128`. Before, InstCombine turned loop-carried XMM values into `i128` phis, which live in a GPR pair: every SIMD op moved both halves between register files. SIMD loop 3.7x faster, now on par with warm-cache FEX.
- **`-O3`:** O2 plus inlining of units within a shard and loop-invariant hoisting (`BBR_O3_PIPELINE` overrides the pass text, for experiments).
- **Alias tags (on by default):** GuestState accesses and guest memory get different TBAA types, and so do the `bbr_dirty` bytes. The state pointer escapes into every call, so without them LLVM assumed guest stores could change the state.
- **Call-site dirty test (on by default):** a direct call tests the callee's `bbr_dirty` byte itself and keeps a separate return check and register reload for the clean and the dirty outcome. Once the callee is inlined its own test folds away and nothing merges the inlined values with an opaque call. With `-O3` and the tags, direct guest calls are about as fast as FEX's (1.34 vs 1.27 ns per call+return in the benchmark, was 3.85).
- **`--reg-calls` (off by default, ABI flag 64): register calls.** Every unit is a body `{rax, rip, xmm0, rsp} bbrc_<hex>(GuestState*, rdi, rsi, rdx, rcx, r8, r9, rsp, xmm0..xmm3)` plus the usual `void bbr_<hex>(GuestState*)` as a wrapper for the runtime (it loads those registers from the state and calls the body). The state stays complete exactly as before: every exit still spills, so the runtime, unwinding, hooks and dirty units see what they saw. The arguments and results only give the data a path through host registers. Calls and tail jumps between units call bodies; indirect ones go through module-local `bbrc_dispatch` / `bbrc_dispatch_tail`, which ask the runtime for the body (`void* bbr_lookup_c(uint64_t target)`, null: no body, then `bbr_dispatch` / `bbr_dispatch_tail` and the result from the state). The table gets `bbr_units_c[]`, the bodies in `bbr_units` order. Exits that end in `ret void` (unwinds, traps, hooks, dirty entries) return the result read from the state; their void musttail calls become ordinary calls (one more host frame on those rare paths; guest tail-jump loops between units stay musttail). `rsp` is in the convention because a callee reads it at once for its pops: through the state that load raced the caller's store and the core replayed it on every call.
- **`--dispatch-cache` (off by default, ABI flag 32):** an inline lookup in `bbr_dispatch_cache` (defined in the library's table object and exported so the runtime can fill it; 4096 entries `{target, fn}`, 16-byte aligned, written once: fn, then target with release; the slot is `((target >> 4) ^ (target >> 16)) & 4095`) before the runtime is asked. Without `--reg-calls` it sits in front of `bbr_dispatch` and the entries hold `bbr_<hex>` wrappers (no gain measured); with `--reg-calls` it is in the dispatch helpers and the entries hold bodies.
- **Test tools:** `bb-recomp-asmtest -O3`; `bb-recomp-difftest` takes the level from `BBR_OPT`; its sandboxed workers are not dumpable (each expected seccomp kill used to start systemd-coredump; tens of thousands of them froze the machine).
- **`--host oryon`** (Snapdragon 8 Elite, S25 Ultra): the FEX frontend gets RCPC/RCPC2 and FlagM/FlagM2 (not RNG, RPRES, AFP or FRINTTS: they change the IR the lowering would have to support), and code generation uses LLVM's `oryon-1` model and extensions (`--cpu` / `--cpu-features` override it; before, every build was generic ARMv8.2). With `--scalar-tso` it also selects the **LSE2 TSO lowering**: LDAPR/LDAPUR and STLR/STLUR at any address inside a 16-byte block (single-copy atomic with FEAT_LSE2), and for an access that crosses a 16-byte boundary (it would raise SIGBUS, measured on the phone) an inline plain access with an acquire/release barrier. No natural-alignment check and no `bbr_tso_unaligned_*` calls remain.


## 0003: Android loader link dependency

Apply after 0002 when producing Uncharted phone libraries. The desktop-built compiler links AArch64 unit libraries against a stub with the SONAME `libmain.so`, which is the actual Uncharted Android loader exporting `bbr_*`. The separately distributed upstream bundled tool retains its original `libbbcpu.so` stub. This changes the final link, so existing completed compilation shards from otherwise identical inputs can be reused. Use `verify_android_aot.py` to check the link dependency and every compiled unit's bytes against a fresh Android-layout runtime dump before creating an import package.

## 0004: Measured dispatch and lowering optimizations

Apply after 0003. The expanded inline dispatch cache has 16,384 entries, with its size exported as `bbr_dispatch_cache_count`. The updated Uncharted runtime accepts the earlier 4,096-entry libraries as well. Both retain the immutable release/acquire cache-publishing protocol.

The initial profile-optimized U3 build stopped at valid call-return targets because its emitted function lookup table was unsorted. The current revision restores the previously working split-access lowering and O3 pipeline while retaining the larger dispatch cache. Profile clustering remains optional and should be tested separately from the cache change.

Optional `BBR_HOT_FUNCS=/absolute/path/to/hot-functions.txt` names a text file of hexadecimal guest unit offsets, one per line in descending sample count. The compiler groups hot functions and their direct branch/call targets within the normal shard byte budget, enabling module-local optimization across formerly separate shards. It retains the sorted runtime unit table and includes the chosen shard's function membership in its resume key. The package manifest records the profile file's SHA-256.

## 0005–0007: CPU efficiency and resume-table correctness

0005 avoids duplicating the dirty-check and call/reload paths across LLVM shards, where the callee cannot inline, and avoids reloading RAX, RSP and XMM0 when the register-call result already supplies them. 0006 adds an opt-in `BBR_TSO_LOOP_CHECKS=1` ScalarEvolution pass and includes the toggle in resume keys. It can move a split-access guard outside an affine loop, keeping the conservative path for unaligned strides. The default O3 pipeline remains the previously tested pipeline. 0007 sorts the function table independently of compile scheduling, including granular flags in the resulting order. The launcher runtime and offline verifier validate this ordering and each function's unit range.

## 0008–0013: Further CPU efficiency experiments

These options default to the previous compiler behavior and can be benchmarked separately. The compiler includes the selection in resume keys; the Android package manifest records enabled options and hashes of profile input files.

- `BBR_HOT_INLINE=1` with `BBR_HOT_FUNCS`: requests inlining for small local direct callees of sampled hot roots, bounded to 512 guest bytes per calling unit and 96 per callee. Dirty paths retain their non-inlined call.
- `BBR_PRUNE_ARGS=1`: derives per-unit register-argument use summaries from the pre-pass FEX IR. Direct calls and jumps supply zero for parameters the exact callee body never reads, with the complete guest state still materialized. Duplicate unit summaries are unioned. Variants retain full arguments.
- `BBR_VECTOR_LANES=1`: retains vector representation for partial vector moves, lane inserts and duplicates, and narrow ordinary vector loads. TSO lowering is unchanged.
- `BBR_XMM_ARGS=8`: passes XMM4–7 in the remaining AAPCS64 vector argument registers. The shared library's compiled bodies and indirect dispatch helpers use one consistent signature; the exported state-pointer wrappers and runtime remain unchanged. The argument pruning experiment recognizes all eight XMM arguments.
- `BBR_INDIRECT_PROFILE=/path/to/edges.txt`: each record is an image-relative hexadecimal return address and predicted target separated by whitespace. Only a compiled, ABI-safe target is eligible. The actual target is compared at runtime; other targets go through the original dispatch path. The experiment applies to indirect calls, and does not specialize tail jumps.
- `BBR_PRUNE_RELOADS=1`: conservatively skips call-return register reloads proved overwritten before the first read in the return block's prefix. Hooked/granular units retain full reloads.

Select these options independently. Their synthetic correctness and performance results are recorded in `docs/AOT_CPU_EFFICIENCY_PLAN.md`. Actual game profile edges must be collected before enabling indirect specialization for a game library.

## 0014–0015: Sampled call edges and weighted clustering

`BBR_RECORD_EDGES=1` produces a diagnostic library with a sampled call recording helper (one randomly selected sample per 1,024 calls). The development launcher directs records to `aot-edges-<game>.log` in its external files directory. The file has run markers and records of direct (`D`) or indirect (`I`) call, caller unit offset, return address offset and target offset. Do not use this instrumented library for performance comparisons. `android/scripts/aot/analyze_call_edges.py` reduces the log to weighted direct caller/target counts, hot caller roots, a report of all sampled targets, and a conservative monomorphic indirect profile. The default indirect selection requires 32 samples and at least 90% dominance.

`BBR_DIRECT_PROFILE=/path/to/direct-targets.txt` selects profile-weighted grouping of up to four compilation shards. It ranks observed cross-function edges by call counts, groups caller and callee within the normal per-shard byte budget, and then balances the remaining functions. With `BBR_HOT_INLINE=1`, only edges with at least 32 observations qualify for bounded extra inlining. The emitted function table remains sorted independently of compilation order. The package manifest records the profile hash and instrumentation flag. Use the recorded direct and indirect profiles for production experiments with `BBR_RECORD_EDGES` disabled.
