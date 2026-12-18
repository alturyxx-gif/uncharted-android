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
