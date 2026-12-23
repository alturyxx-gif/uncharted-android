#!/usr/bin/env bash
# Execute real Android-compiled initializer unit objects under Linux/QEMU.
# The private dump and output directories stay local; no game entry is run.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
: "${ARM_SYSROOT:?AArch64 glibc sysroot}"
: "${QEMU:?qemu-aarch64 executable}"
game=${1:?game}; boot=$(realpath "${2:?prepared boot-linked.bin}")
dumps=$(realpath "${3:?per-resolution dump directory}")
objects=$(realpath "${4:?directory with compiler-emitted ARM64 objects}")
mkdir -p "${5:?output directory}"; out=$(realpath "$5")
sysroot=$(realpath "$ARM_SYSROOT")
clang --target=aarch64-linux-gnu --sysroot="$sysroot" -Wall -Wextra -Werror -fPIC -O2 \
    -c "$root/tests/aot/resolution_initializer_runner.c" -o "$out/runner.o"
ld.lld -shared -soname libmain.so -o "$out/libmain.so" "$out/runner.o" \
    "$sysroot/lib/libc.so.6" "$sysroot/lib/ld-linux-aarch64.so.1"
ld.lld -shared -soname libbbaot-linux.so -Bsymbolic --no-as-needed -o "$out/libbbaot-linux.so" \
    "$objects"/libbbaot.so.*.o "$objects/libbbaot.table.o" "$objects/libbbaot.helpers.o" \
    "$out/libmain.so" "$sysroot/lib/libm.so.6" "$sysroot/lib/libc.so.6"
ld.lld -dynamic-linker /lib/ld-linux-aarch64.so.1 -export-dynamic -o "$out/runner" \
    "$sysroot/lib/crt1.o" "$sysroot/lib/crti.o" "$out/runner.o" "$sysroot/lib/libc.so.6" \
    "$sysroot/lib/libc_nonshared.a" "$sysroot/lib/ld-linux-aarch64.so.1" "$sysroot/lib/crtn.o"
python3 "$root/android/scripts/aot/verify_resolution_initializers.py" "$game" "$boot" "$dumps" \
    --qemu "$QEMU" --sysroot "$sysroot" --runner "$out/runner" --library "$out/libbbaot-linux.so" "${@:6}"
