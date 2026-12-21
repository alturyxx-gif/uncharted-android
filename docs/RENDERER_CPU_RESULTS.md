# Renderer CPU efficiency results

Results of the work planned in `RENDERER_CPU_OPTIMIZATION_HANDOFF.md` (section numbers below are
that document's). Baseline: `s25-perf` at `da2f721` (the accepted Android wait change). Desktop
evidence only unless a line says otherwise: nothing here was run on the phone.

## 3.1 Stream dedupe hashing (2026-12-21, cloud session, x86-64 VM)

### What the path does

`CollectRingBindings` (vk_rasterizer.cpp, stage A only) hashes every stream-path source with
XXH3 *before* looking at its slot, then reuses the slot's ring copy if address, size, hash and
epoch match; a miss allocates ring space and copies the guest bytes again. The constant ring is
`MemoryType::Stream` (VMA `HOST_ACCESS_SEQUENTIAL_WRITE`, device-preferred): write-combined on
Adreno, so comparing against the ring copy would read uncached memory. Only `BB_RING_CACHED=1`
makes it cached (no recorded phone result for that knob).

Other XXH3 users that can reach `XXH3_hashLong` (> 240 B): texture cache image hashes
(texture_cache.cpp 234, 1178), button-prompt lookup (1071), frame capture (diagnostic), the
palette and vertex-stream hashes in vk_rasterizer.cpp (2561, 2594, 3566, 4348). The PC call graph
in `profiling.md` (2026-12-15) puts the dedupe hash at ~18% of GpuComm and the ring copies at
~2%; the phone's 2,212 GpuComm samples are consistent with it but a leaf histogram does not prove
the caller. `BB_DEDUPE_STATS=1` now reports the bytes the check reads per size class in either
mode.

### Mutation tracking, ruled out

Guest constants are written by the game every frame; the hot-page rule (patch 0067) exists
because write-protect faults on such pages cost TLB shootdowns on every core. No write/read
boundary gives a content generation for these buffers without new faults, and the same address
in the same submission is not proof of unchanged bytes. Not pursued.

### The experiment: compare against per-slot copies (`BB_STREAM_DEDUPE_COMPARE=1`)

`vk_stream_dedupe.h` moves the table out of vk_rasterizer.cpp and adds a second check:

- Metadata first: the slot's address, size and epoch are checked before any byte is read, so a
  slot holding another address or an older epoch's copy costs nothing to rule out.
- Each slot keeps its copy's bytes in its own cached buffer (power-of-two capacity, 256 B
  minimum, at most 64 MiB for all slots; past that a slot keeps nothing and its buffer is not
  deduplicated). A lookup `memcmp`s the guest bytes against them: exact, no hash collisions.
- A miss copies guest -> slot -> ring, so the ring always holds the bytes the slot compares
  against. (The hash path hashes, then copies the guest bytes again; a guest write between the
  two that is later reverted to the hashed bytes could rebind a copy holding the newer bytes.
  Needs an A -> B -> A rewrite within one epoch, during that window. Not changed.)

Default stays the hash path, byte-for-byte the previous behaviour.

Correctness: `tests/test_stream_dedupe.cpp` (CMake `stream-dedupe-test`) runs both modes against
a model of `ConstantRing`'s allocation, epochs and retirement, where each ring byte remembers the
allocation that wrote it. Directed cases: unchanged bytes, first/middle/last byte changed, sizes
1-16384 with 0/1/3/7-byte misalignment, other size at the same address, same bytes at another
address, epoch rollover, two addresses sharing a slot, the budget. Random: 4 seeds x 100k draws
with guest writes, ring wraps and late retirement, ~66% reuse; every binding is checked to hold
the guest bytes, lie in the current epoch and not be overwritten. Both modes make identical
reuse decisions on every seed. Passes with GCC and Clang `-Werror`, ASan+UBSan, and as a static
AArch64 binary under qemu (same output as x86). Three injected bugs (no epoch check, a short ring
copy, a 16-byte compare) each fail it. `vk_rasterizer.cpp` passes `clang++ -fsyntax-only`
(x86-64 and `--target=aarch64-linux-gnu`) with no new warnings; it was not linked here.

### Benchmark (tests/bench_stream_dedupe.cpp, CMake `stream-dedupe-bench`)

Intel Xeon VM, 4 vCPU at 2.1 GHz, L2 2 MiB/core, L3 260 MiB; glibc memcmp/memcpy; xxHash 0.8.4
`xxhash.c` at -O3 (SSE2 path). Modes interleaved in every repeat; median (min-max). The ring is
ordinary memory here, and both modes write the same ring bytes for the same misses.

Game-shaped frames (1500 buffers, sizes weighted like the PC museum's `BB_DEDUPE_STATS`: mostly
1-16 KiB; a share rewritten or moved each frame; 8 MiB epochs; 20 frames timed after 4 warm-up,
7 repeats). "64M"/"4M": sources spread over 64 MiB (past L2) or 4 MiB.

| shape / source spread | MB checked a frame | spared | Compare us (min-max) | Hash us (min-max) | Hash / Compare |
|---|---:|---:|---:|---:|---:|
| churn/64M | 8.9 | 39% | 2006 (1846-2403) | 1952 (1494-2186) | 0.97 |
| u3-like/64M | 26.6 | 74% | 3790 (3370-4470) | 3785 (2954-4317) | 1.00 |
| u2-like/64M | 25.7 | 81% | 3857 (3420-3988) | 3588 (3059-4014) | 0.93 |
| u1-like/64M | 26.4 | 82% | 3350 (3240-3836) | 3422 (3100-3836) | 1.02 |
| churn/4M | 8.6 | 38% | 1766 (1450-1897) | 1252 (1069-1381) | 0.71 |
| u3-like/4M | 26.8 | 70% | 3525 (3233-3990) | 3185 (2580-3274) | 0.90 |
| u2-like/4M | 26.1 | 77% | 3146 (2862-3498) | 2935 (2503-3240) | 0.93 |
| u1-like/4M | 25.1 | 86% | 2934 (2693-3058) | 2656 (2432-2831) | 0.91 |

Per lookup, ns, Compare / Hash, 5 repeats, sources 64-byte aligned (4-byte skew within noise).
Hot: 16 KiB of buffers, looked up repeatedly. Cold: up to 4096 buffers, one pass after `clflush`
of sources, slot copies and ring.

Hot:

| size | hit C / H ns | new slot C / H ns | changed mid C / H ns | changed first C / H ns |
|---:|---:|---:|---:|---:|
| 64 | 9 / 14 | 73 / 47 | 54 / 49 | 54 / 53 |
| 241 | 9 / 22 | 75 / 43 | 56 / 57 | 54 / 62 |
| 256 | 12 / 38 | 82 / 69 | 58 / 67 | 58 / 74 |
| 512 | 11 / 31 | 121 / 93 | 82 / 88 | 91 / 133 |
| 1024 | 25 / 97 | 351 / 233 | 201 / 241 | 176 / 283 |
| 2048 | 42 / 151 | 930 / 405 | 410 / 486 | 388 / 554 |
| 4096 | 79 / 278 | 1559 / 617 | 694 / 752 | 658 / 869 |
| 4097 | 90 / 268 | 3062 / 625 | 585 / 638 | 607 / 832 |
| 8192 | 149 / 502 | 2806 / 1023 | 940 / 1095 | 1074 / 1212 |
| 16384 | 335 / 1149 | 5526 / 2599 | 1699 / 1972 | 1505 / 2114 |

Cold:

| size | hit C / H ns | new slot C / H ns | changed mid C / H ns | changed first C / H ns |
|---:|---:|---:|---:|---:|
| 64 | 110 / 87 | 159 / 57 | 88 / 59 | 88 / 75 |
| 241 | 70 / 75 | 105 / 90 | 79 / 86 | 86 / 80 |
| 256 | 88 / 112 | 161 / 134 | 105 / 124 | 118 / 126 |
| 512 | 122 / 134 | 114 / 118 | 130 / 130 | 133 / 129 |
| 1024 | 173 / 216 | 454 / 233 | 376 / 324 | 276 / 262 |
| 2048 | 327 / 452 | 1212 / 557 | 637 / 580 | 598 / 532 |
| 4096 | 692 / 759 | 1765 / 868 | 1077 / 898 | 1082 / 851 |
| 4097 | 930 / 969 | 3008 / 961 | 1575 / 969 | 1452 / 987 |
| 8192 | 1237 / 1350 | 3153 / 1760 | 2646 / 1992 | 2384 / 1930 |
| 16384 | 2416 / 2585 | 7929 / 4601 | 4426 / 4264 | 4455 / 4294 |

Reading: a hit whose bytes sit in L1 is 1.6x (64 B) to 3.9x cheaper compared than hashed
(XXH3 ~15-20 GB/s, memcmp ~50-80 GB/s of source here). Everything else erases it: a cold hit is
within about 25% either way, a first store into a slot (allocation, cold buffer) is 1.2-5x
dearer, and frames shaped like the games' are a tie to 29% slower for Compare. Over realistic working sets the check is bound by the
bytes it reads, and Compare reads twice as many as Hash; every miss also writes the slot's copy.

AArch64 lowering (clang 18 `--target=aarch64-linux-gnu -O3`, generic armv8-a as the NDK builds
libxxhash, no `-mcpu`): `XXH3_hashLong_64b_default`'s stripe loop is ~37 instructions per 64 B
(6 loads, 3 `umlal`/`umlal2`, 2 scalar `umaddl` for the hybrid NEON/scalar lanes, a `prfm`), with
one vector `add` per accumulator carried between stripes: throughput-bound, a handful of cycles
per 64 B on an 8-wide core. A NEON `memcmp` loop is ~10 instructions per 32 B of each input. That
predicts a faster hit in L1 on Oryon as on x86 and says nothing about L2/SLC-resident data, the
regime the frames above lose in. Not measured on the phone.

Outcome: negative on the desktop. The hash path stays the default; Compare is kept as an opt-in
for a phone A/B only because the x86 result cannot settle Oryon with its 12 MiB shared L2.
Drop the commit if that A/B is not wanted.

### For the PC session

```bash
cmake --build ../uncharted-work/build --target bbgpu -j 6         # Android renderer
# desktop build dir with libxxhash (any CMake configure of gpu/):
cmake --build <desktop-build> --target stream-dedupe-test stream-dedupe-bench
<desktop-build>/stream-dedupe-test
<desktop-build>/stream-dedupe-bench 7
```

On the phone (when AL says it is ready): same APK, `env-u3.txt` with
`BB_STREAM_DEDUPE_COMPARE=1` against without, interleaved per section 5; `BB_DEDUPE_STATS=1` in a
separate diagnostic run for the spared share and MB checked per size class (it now also prints
the slot bytes kept). Compare GpuComm samples in `XXH3_hashLong_64b_default` plus `memcmp` and
`__memmove_aarch64*` together, not one symbol alone.

## 3.3 Graphics register packets (2026-12-21, cloud session, x86-64 VM)

`ApplyGraphicsRegisterPacket` (liverpool.cpp) runs once per type-3 packet on GpuComm (stage A)
and again in the draw-preparation scanner and workers (vk_draw_prep.cpp 406, 536). Its register
copy is a runtime-sized `memcpy` plus `RegDirty::Mark`; then every register-writing or draw
packet is folded into the running checksum, one 32-bit word per round of
`(c ^ w) * K; c ^= c >> 29`. That is a serial chain (on AArch64 `ldr w`, `eor`, `mul`,
`eor ..., lsr 29` per word; multiply latency bound). `tests/bench_reg_checksum.cpp`, synthetic
SetContextReg packets, best of 9, two runs:

| packet words (registers) | copy + mark | checksum alone | both (current) | both, two words a round |
|---:|---:|---:|---:|---:|
| 3 (1) | 2.9-3.7 ns | 4.4-5.4 | 4.4-5.5 | 3.7-4.7 |
| 4 (2) | 3.0-3.6 | 5.8-7.1 | 5.8-7.2 | 4.0-5.0 |
| 6 (4) | 3.3-4.1 | 8.7-10.8 | 8.7-11.1 | 4.9-6.1 |
| 10 (8) | 5.2 | 17.7-18.6 | 17.8-18.6 | 9.1-9.5 |
| 18 (16) | 6.1-6.4 | 31.6-32.7 | 32.3-33.0 | 16.0-17.4 |

The checksum sets the packet's time; the copy and marks run under it. A fixed-count copy for
small packets would not show (it is hidden by the chain), so it was not made.

Change (`amdgpu/reg_checksum.h`, its own commit): two words a round (`ldr x`, same three-op
chain), a lone last word a round of its own. The checksum's values change, so every thread must
use the same form: it is one inline function behind `Liverpool::HashRegisterPacket`, chosen once
from `BB_REG_CHECKSUM_WORDS` before any packet (`=1`: one word a round, the previous values bit
for bit). The checksum is compared only between stage A and the preparation workers at run time
(vk_draw_prep.cpp, vk_pipeline_cache.cpp 672, vk_rasterizer.cpp 1835), never stored. Each round
stays a bijection of the state for a given input and an injection of the input for a given
state, so two streams differing in one round still never collide; collisions need several
differences that cancel, as before. `tests/test_reg_checksum.cpp` checks the one-word form
against the old function bit for bit, and that one changed word anywhere in 20,000 random packets
of 1-40 words changes the two-word result (also after more packets); passes on x86 and AArch64
(qemu), with and without `BB_REG_CHECKSUM_WORDS=1`. liverpool.cpp and vk_draw_prep.cpp pass
`clang++ -fsyntax-only` for x86-64 and AArch64.

Expected size on the phone: `ApplyGraphicsRegisterPacket` was 770 samples (1.54 s, ~1.4%) in the
pre-wait weighted capture, summed over the threads that run it. Halving the chain would save on
the order of a third to a half of that: well under 1% of sampled CPU, mostly on GpuComm. Small;
worth keeping only if a phone A/B shows no `prep_checksum` mismatch increase
(`BBP` counter, vk_pipeline_cache.cpp 674) and the draw-preparation hit rate is unchanged.

```bash
<desktop-build>/reg-checksum-test && BB_REG_CHECKSUM_WORDS=1 <desktop-build>/reg-checksum-test
<desktop-build>/reg-checksum-bench
```

## 3.2 Memory copies: source audit only (2026-12-21)

No change made: the copies the source shows are either already fixed-size or small, and the
large `__memmove_aarch64_nt` groups are not attributable without a call graph.

- bb:VkRecorder (~1,026 of the 2,783 samples, pre-wait): `Scheduler::RecorderThread` only runs
  `RecordChunk::Execute`, the recorded closures, i.e. Vulkan calls. Its copies are most likely
  inside Turnip (command-stream and descriptor emission), not in port code. A call graph would
  show whether a particular command (push constants, descriptor updates, copy regions) dominates.
- DrawRec / producer side: `Scheduler::CopyCommandData` (vk_scheduler.h ~847) copies the
  variable-length data of barriers and copy regions into the record chunk: needed, since the
  caller's span does not live until the recorder runs.
- GpuComm, `PostDraw` (vk_rasterizer.cpp ~1330-1405): the dirty register blocks are
  `BlockWords * 4` = 128-byte constant-size copies (inlined as vector loads/stores); the packet
  header, ring bindings, user data and flattened user data are small runtime-size `memcpy` calls,
  a few per stage per draw. The ring copies of stream buffers (`StreamDedupe::Store` /
  `CopySparseMemory`) write write-combined memory, and the 3.1 dedupe is what keeps them down.
- Not changed: libc, allocators, `memmove` to `memcpy` anywhere.

What would settle it: one short diagnostic capture, separate from performance runs, with call
graphs on the renderer threads, e.g.
`simpleperf record --app dev.unchartedandroid.aotdev -e cpu-clock -f 1000 --call-graph fp
--duration 15 -o /data/local/tmp/copies.perf` (if frame pointers are missing in libbbgpu, `dwarf`
with a short duration), then `simpleperf report --children --sort comm,symbol` filtered to
`__memmove_aarch64_nt` and `XXH3_hashLong_64b_default` callers. That also attributes the XXH3
samples between the stream dedupe and the texture cache (3.1).

## Next steps for the PC session and the phone

One APK carries both mechanisms, each with its own switch, so the phone A/B needs no second
build. Archive the accepted candidate's unstripped `libbbgpu.so`/`libmain.so` first (handoff
section 4), then:

```bash
cd /home/al/Projects/GOW3/uncharted-android
git fetch origin && git checkout <this branch>
cmake --build ../uncharted-work/build --target bbgpu -j 6
# package as in handoff section 4 with label=renderer-regchecksum into out/renderer-regchecksum
```

Desktop checks (any host CMake build of `gpu/`): `stream-dedupe-test`, `reg-checksum-test`
(also with `BB_REG_CHECKSUM_WORDS=1`), `stream-dedupe-bench 7`, `reg-checksum-bench`.

Phone, when AL says it is ready (handoff section 5, interleaved, matched temperatures):

1. Register checksum: the new APK with `BB_REG_CHECKSUM_WORDS=1` (previous checksum) against
   without. Same APK, so only this differs. Watch GpuComm samples in
   `ApplyGraphicsRegisterPacket`, the `prep_checksum` counter and frame times.
2. Stream dedupe: `BB_STREAM_DEDUPE_COMPARE=1` against without. Expected to lose or tie from
   the desktop result; run it only if the first A/B leaves time.
3. One diagnostic call-graph capture (section 3.2 above) to attribute `XXH3_hashLong` and
   `__memmove_aarch64_nt` before any further copy work.
