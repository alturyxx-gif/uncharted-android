# Renderer stream, copy, submission and PGO experiments

## Motivation and baseline

The accepted U3 museum comparison uses AOT, 960x540, capped 30 FPS, no upscaling or sharpening, one draw preparation worker, and the default mid-frame flush interval of 10. Use the same stationary view, game library, Turnip driver and comparable CPU, GPU and battery temperatures for all comparisons. The earlier interval-20 trials reduced CPU sample time but increased measured phone power, so interval 10 remains the reference.

The one-worker capture in `out/aot-phone-profile/u3-museum-aot-renderer-prep1-valid/` had 99.636 sampled CPU-seconds in approximately 60 seconds. The long XXH3 routine alone accounted for 4.726 seconds, including 4.594 seconds on the GPU command thread. The memcpy/memmove implementation accounted for 1.482 seconds on that command thread, 1.578 seconds on the Vulkan recorder and 0.876 seconds on the preparation worker. Queue submit was about 684 submissions/s and 17.63 ms/s of elapsed time inside vkQueueSubmit. There is no basis to assume that further increasing the flush interval improves efficiency.

## Changes

- `vk_rasterizer.cpp`: experimental `BB_STREAM_DEDUPE_EXACT=1` replaces hashing each eligible stream with a metadata/epoch check and byte-exact comparison against a live ring allocation. A missing, expired or colliding entry needs no hashing or comparison. On a hit, the allocation, upload and flush are avoided. On a miss, ordinary mapped copying remains. It does not reuse modified GPU data, an expired ring allocation, or the resolution-dependent post-process constants explicitly excluded from deduplication. Existing hash-based deduplication is still the default.
- The same exact mode extends reuse to flattened shader constants, in a separate slot table keyed by stage identity and binding index. These copies were previously unconditional. The packet's CPU-side user-data snapshot remains independent, so shaders and asynchronous recording retain their existing snapshot semantics. The exact path reads the mapped ring and may benefit from `BB_RING_CACHED=1`; the cache allocation and exact deduplication should be measured separately to identify their contributions.
- `vk_resource_pool.cpp`: exhaust the cached completed resources before querying the timeline semaphore. The previous search lambda captured the old tick by value; even after a successful refresh the second search still used the stale value. This unnecessarily grew resource pools and could cause extra command buffer allocation and driver work. Refresh only on a genuine cached miss and iterate again using the updated tick.
- `vk_scheduler.cpp`: expand the stage mask array to match the four wait semaphore slots so a submission with more than two waits has valid stage masks. The existing order, scheduling policy, and mid-frame flush interval remain.
- `gpu/CMakeLists.txt`, `gpu/shim/bbgpu.cpp`, and `GameActivity.java`: configure the instrumented LLVM renderer build, reject invalid PGO settings or missing merged profile, and route raw counters into unique writable process-specific files in the Android app's profiles directory. The instrumented renderer writes cumulative profiles every 30 seconds. Use only one final raw file per game process when merging, to avoid counting the same cumulative profile multiple times.

## Desktop and cross-build validation

The desktop Vulkan regression passed on an NVIDIA GTX 1660 SUPER, including compute descriptors, direct and deferred submits, host and raw bindings, and exact output for all 16 graphics pixels. The Android Oryon O3 ThinLTO renderer and loader built and the isolated `dev.unchartedandroid.aotdev` APK was signed and verified.

A desktop synthetic hashing/byte-comparison experiment used 8,192 randomized slots, 250,000 lookups for each size, equal buffers and 10%/100% changed buffers. The two algorithms returned identical reuse counts. At 256 bytes exact comparison was faster in all three cases (4.24-6.39 ms vs 7.51-7.90 ms). At 1 KiB and 4 KiB results were mixed; at 16 KiB unchanged blocks exact comparison was slower (390 vs 324 ms), but changed blocks were much faster (127 vs 331 ms). These results are for cached x86 desktop RAM, and exclude the allocation/upload avoided on flat-buffer hits. They cannot predict the Adreno ring memory read cost. Source and raw results are in `out/renderer-stream-exact/desktop-stream-comparison.{cpp,txt}`.

## Device test order

Use `out/renderer-stream-exact/apk/uncharted-android.apk`. Existing AOT ZIPs are compatible; do not reimport them. Start with `BB_PREP_WORKERS=1`, no mid-frame-flush override, then compare these conditions after cooling:

1. New APK with existing hashed deduplication (resource-pool and stage-mask fixes isolated).
2. Set `BB_STREAM_DEDUPE_EXACT=1` with the same ring type as baseline.
3. If exact mode incurs a read penalty, compare cached-ring allocation with hash enabled and subsequently exact mode plus `BB_RING_CACHED=1`.
4. In a separate correctness diagnostic run, enable `BB_STREAM_DEDUPE_CHECK=1` and `BB_DEDUPE_STATS=1`, and inspect output for mismatches and reuse rates. Leave these diagnostics off during timing.

Collect 60 seconds of settled museum gameplay per run, full CPU sample counts and process CPU, frame times and lows, GPU frame time, CPU/GPU clocks and temperatures, battery temperature and power, memory and renderer counters. Take PSS after the window. Compare against the older accepted one-worker profile and repeat any promising candidate. Check U1 and U2 once the winning setting is identified.

## PGO training and optimized build

Use the instrumented APK separately from timed builds. Play representative U1, U2, U3 gameplay for several minutes each; train different game scenes and load transitions. The app emits unique renderer-*.profraw files in its own files/profiles directory. Confirm log entries `PGO: profile written (0)` before retrieving them. Ensure profiles are nonempty, then merge with the same NDK LLVM version:

```bash
NDK=/opt/android-sdk/ndk/30.0.16248370
mkdir -p out/renderer-pgo/profiles
# Retrieve the chosen completed raw file(s) from the isolated app via adb.
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-profdata" merge \
    -o out/renderer-pgo/profiles/merged.profdata out/renderer-pgo/profiles/*.profraw
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-profdata" show \
    out/renderer-pgo/profiles/merged.profdata
```

Build with the same source and all the same base flags, setting `GPU_PGO=use` and `GPU_PGO_DIR=$PWD/out/renderer-pgo/profiles` and selecting a separate `OUT` directory. Use `GPU_OPT=-O3 GPU_CPU=oryon-1 GPU_LTO=ON GPU_JOBS=4`, the NDK r30 and existing dependency root (the script appends /prefix to DEPS). Package the use build in a separate signed development APK. Compare against the winning ordinary renderer build using the same scene, FPS cap, metrics and temperatures. PGO performance requires actual game profiles and is unmeasured until this process is complete.
