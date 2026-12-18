#!/usr/bin/env bash
# Builds a game's AOT unit library from a runtime dump (docs/AOT_RUNTIME_PLAN.md 1.9).
#
#   build_aot_lib.sh <build dir> <boot-linked.bin> <dump dir> <x86_64|aarch64> [extra bb-recomp options]
#
# <build dir> holds link.json, eboot.elf and sce_module/ of the game (the compiler reads the module headers there); the
# dump comes from bb-probe with BB_AOT_DUMP=<dump dir>. Output: <build dir>/<target>/libbbaot.so and compile.log.
# BB_RECOMP: the compiler (default /tmp/uncharted-bbr-build/fex/Bin/bb-recomp, built with patches 0001 and 0002).
# The libraries are converted game code: they stay on this machine (never committed, never in a pushed APK).
set -euo pipefail
build=$(realpath "${1:?build dir}"); boot=$(realpath "${2:?boot-linked.bin}"); dump=$(realpath "${3:?dump dir}")
target=${4:?x86_64 or aarch64}; shift 4
here=$(cd "$(dirname "$0")" && pwd)
recomp=${BB_RECOMP:-/tmp/uncharted-bbr-build/fex/Bin/bb-recomp}
ndk=${NDK:-/opt/android-sdk/ndk/30.0.16248370}
for f in link.json eboot.elf sce_module; do [[ -e $build/$f ]] || { echo "$build/$f missing" >&2; exit 1; }; done
python3 "$here/make_aot_boot.py" "$boot" "$dump" "$build/boot.bin"
out=$build/$target
rm -rf -- "$out"; mkdir -p "$out"
cd "$build"
start=$(date +%s)
nice -n 10 "$recomp" --elf eboot.elf --boot boot.bin --prx-dir sce_module --so "$out/libbbaot.so" --target "$target" \
    --host oryon --scalar-tso --jobs "${JOBS:-4}" --mem-fraction 0.35 --verify-llvm -O3 --reg-calls --dispatch-cache \
    --resume-entries --extra-entries boot.bin.entries --abi-unsafe boot.bin.unsafe --ndk "$ndk" "$@" > "$out/compile.log" 2>&1 \
    || { tail -20 "$out/compile.log" >&2; exit 1; }
grep -E 'lift failures|bbr_trap|extra entries: [0-9]+ addresses:|libbbaot.so:' "$out/compile.log"
echo "built $out/libbbaot.so in $(( $(date +%s) - start )) s"
