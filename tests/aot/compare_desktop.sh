#!/usr/bin/env bash
# Validate the common synthetic fixture on x86-64 and under AArch64 user-mode QEMU.
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/../.." && pwd)
: "${PS4LIFT:?patched ps4lift executable}"
: "${BB_RECOMP:?Bloodborne bb-recomp executable}"
: "${NDK:?Android NDK path for reference compiler helpers}"
: "${ARM_SYSROOT:?GNU AArch64 sysroot}"
: "${QEMU:?QEMU AArch64 user-mode executable}"
work=$(realpath -m -- "${1:?artifact directory}")
mkdir -p "$work"
cd "$work"
data=$root/tests/aot
rt=$root/android/scripts/rt
cc=${CLANG:-clang}
llvm_link=${LLVM_LINK:-llvm-link}
arm=("$cc" --target=aarch64-linux-gnu --sysroot="$ARM_SYSROOT" -O2 -march=armv8.2-a -mno-outline-atomics)
link=("${arm[@]}" -fuse-ld=lld -nostdlib -Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1
      "$ARM_SYSROOT/lib/crt1.o" "$ARM_SYSROOT/lib/crti.o")
end=(-lc -lm "$ARM_SYSROOT/lib/crtn.o")

"$cc" -nostdlib -shared -fuse-ld=lld \
    -Wl,--eh-frame-hdr,-Bsymbolic,-e,aot_integer,-z,max-page-size=16384 \
    "$data/kernels.S" -o eboot.bin
"$cc" -O2 "$data/run_kernels.c" "$data/kernels.S" -o native
./native > native.txt
python "$root/android/scripts/inventory/extract_code.py" "$work" "$work/inventory"
python - <<'PY'
import json
import subprocess
with open('kernel_addresses.h', 'w') as out:
    segment, = json.load(open('inventory/eboot.json'))['segments']
    print(f'#define AOT_SEGMENT_ADDRESS {segment["vaddr"]}', file=out)
    print(f'#define AOT_SEGMENT_SIZE {segment["size"]}', file=out)
    names = subprocess.check_output(['nm', '--defined-only', 'eboot.bin'], text=True)
    for line in names.splitlines():
        address, _, name = line.split()
        if name.startswith('aot_'):
            print(f'#define {name} {0x800000000 + int(address, 16):#x}ULL', file=out)
PY
read -r segment vaddr < <(python -c '
import json
segment, = json.load(open("inventory/eboot.json"))["segments"]
print(segment["file"], segment["vaddr"])
')
"$PS4LIFT" --seg "inventory/$segment" --seg_vaddr "$vaddr" \
    --ranges inventory/eboot.ranges --image inventory/eboot.image.bin --out remill.bc \
    --abi_dead_state=false --plain_stack=false
"$PS4LIFT" --state_module state.bc
"${arm[@]}" -fPIC -emit-llvm -c "$rt/ps4rt_intrinsics.c" -o intrinsics.bc
"$llvm_link" remill.bc --internalize --only-needed intrinsics.bc -o remill-inline.bc
"$PS4LIFT" --seg "inventory/$segment" --seg_vaddr "$vaddr" \
    --ranges inventory/eboot.ranges --image inventory/eboot.image.bin --out remill-abi.bc \
    --abi_dead_state=true --plain_stack=false
"$llvm_link" remill-abi.bc --internalize --only-needed intrinsics.bc -o remill-abi-inline.bc
for variant in remill remill-inline remill-abi-inline; do
    "${arm[@]}" -c "$variant.bc" -o "$variant.o"
    "${link[@]}" -I. -I"$rt" -DAOT_LIFTED "$data/run_kernels.c" "$variant.o" state.bc \
        intrinsics.bc "$rt/ps4rt.c" "${end[@]}" -o "$variant"
    "$QEMU" -L "$ARM_SYSROOT" "./$variant" > "$variant.txt"
done

# The reference's TSO mode currently traps on SIMD TSO ops in this fixture.
# Keep its default ordering for this single-threaded correctness comparison.
for variant in reference reference-conservative; do
    abi=()
    [[ $variant != reference-conservative ]] || abi=(--flags-at-calls --no-callee-saved)
    "$BB_RECOMP" --elf eboot.bin --obj "$variant.o" --shards 1 --target aarch64 \
        --host armv8.2 --verify-llvm -O2 --ndk "$NDK" "${abi[@]}"
    "${link[@]}" -I. -DAOT_REFERENCE "$data/run_kernels.c" "$variant.o" "$variant.table.o" \
        "${end[@]}" -o "$variant"
    "$QEMU" -L "$ARM_SYSROOT" "./$variant" > "$variant.txt"
done
status=0
variants=(remill remill-inline remill-abi-inline reference reference-conservative)
for variant in "${variants[@]}"; do
    if ! diff -u native.txt "$variant.txt" > "$variant.diff"; then
        echo "$variant output differs from the native oracle: $work/$variant.diff" >&2
        status=1
    fi
done
if [[ $status == 0 && ${BENCH:-0} == 1 ]]; then
    for variant in "${variants[@]}"; do
        for run in 1 2 3; do
            "$QEMU" -L "$ARM_SYSROOT" "./$variant" --bench > "$variant.bench.$run.txt"
        done
    done
    python - <<'PY'
from pathlib import Path

def checksums(path):
    return [(line.split()[0], line.split()[-1]) for line in path.read_text().splitlines()]

expected = checksums(Path('remill.bench.1.txt'))
for path in Path('.').glob('*.bench.*.txt'):
    if checksums(path) != expected:
        raise SystemExit(f'Benchmark checksum mismatch: {path}')
PY
fi
exit "$status"
