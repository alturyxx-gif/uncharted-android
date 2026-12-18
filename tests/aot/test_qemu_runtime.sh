#!/usr/bin/env bash
# Run the production AOT core's fiber/cache regressions and load real compiled ARM64 code under Linux/QEMU.
# Use the game-independent artifacts from build_android_runtime_smoke.sh. This is not Android device validation.
set -euo pipefail
ulimit -c 0
root=$(cd -- "$(dirname -- "$0")/../.." && pwd)
: "${ARM_SYSROOT:?AArch64 glibc sysroot including libstdc++}"
: "${ARM_GCC_DIR:?AArch64 GCC library directory containing crtbegin.o and libgcc}"
: "${QEMU:?qemu-aarch64 executable}"
fixture=$(realpath "${1:?synthetic Android fixture directory}"); out=$fixture/qemu-core
mkdir -p "$out"; cd "$out"
cc=${CLANG:-clang}; cxx=${CLANGXX:-clang++}; version=$(basename "$ARM_GCC_DIR")
common=(--target=aarch64-linux-gnu --sysroot="$ARM_SYSROOT" -O2 -pthread)
cxx_headers=(-isystem "$ARM_SYSROOT/include/c++/$version" -isystem "$ARM_SYSROOT/include/c++/$version/aarch64-linux-gnu"
             -isystem "$ARM_SYSROOT/include/c++/$version/backward")
cxx_libs=(-L"$ARM_SYSROOT/lib" -L"$ARM_GCC_DIR" -lstdc++ -lm -lpthread -ldl -lc -lgcc_s -lgcc)
crt=("$ARM_SYSROOT/lib/crt1.o" "$ARM_SYSROOT/lib/crti.o" "$ARM_GCC_DIR/crtbegin.o")
crt_end=("$ARM_GCC_DIR/crtend.o" "$ARM_SYSROOT/lib/crtn.o")
link=(--target=aarch64-linux-gnu --sysroot="$ARM_SYSROOT" -fuse-ld=lld -nostdlib -Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1)
"$cc" "${common[@]}" -std=c11 -Wall -Wextra -Werror -I"$root" -I"$root/src" -c "$root/src/runtime_fiber.c" -o fiber.o
"$cxx" "${common[@]}" "${cxx_headers[@]}" -std=c++20 -Wall -Wextra -Werror -I"$root" -I"$root/src" \
    -c "$root/tests/test_aot_fiber_stack.cpp" -o test.o
"$cxx" "${link[@]}" "${crt[@]}" test.o fiber.o "${cxx_libs[@]}" "${crt_end[@]}" -o core-test
"$QEMU" -cpu max -L "$ARM_SYSROOT" ./core-test > result.log 2>&1
cat result.log
"$cxx" "${common[@]}" "${cxx_headers[@]}" -std=c++20 -fPIC -I"$root/src" -c "$root/src/aot/aot_core.cpp" -o aot-core.o
"$cxx" "${common[@]}" "${cxx_headers[@]}" -std=c++20 -fPIC -I"$root/src" -c "$root/tests/aot/qemu_cpu_services.cpp" -o services.o
"$cxx" "${common[@]}" "${cxx_headers[@]}" -std=c++20 -fPIC -I"$root/src" -c "$root/src/aot/arm64_host_call.cpp" -o arm64-host-call.o
"$cxx" "${link[@]}" -shared -Wl,-soname,libmain.so,-z,global "$ARM_SYSROOT/lib/crti.o" "$ARM_GCC_DIR/crtbeginS.o" \
    aot-core.o services.o arm64-host-call.o "${cxx_libs[@]}" "$ARM_GCC_DIR/crtendS.o" "$ARM_SYSROOT/lib/crtn.o" -o libmain.so
# Re-link the exact Android-emitted code objects with Linux's libm so the full core can run them in QEMU user mode.
"$cc" "${link[@]}" -shared -Wl,-soname,libbbaot-linux.so,-Bsymbolic,--no-as-needed \
    "$fixture"/libbbaot.so.*.o "$fixture/libbbaot.table.o" "$fixture/libbbaot.helpers.o" \
    -L. -lmain -L"$ARM_SYSROOT/lib" -lm -lc -o libbbaot-linux.so
"$cc" "${common[@]}" -DAOT_FEX -I"$fixture" -I"$root/src" -c "$root/tests/aot/run_kernels.c" -o run.o
"$cxx" "${link[@]}" "${crt[@]}" run.o -L. -lmain "${cxx_libs[@]}" "${crt_end[@]}" -o runtime-smoke
cd "$fixture"
"$QEMU" -cpu max -L "$ARM_SYSROOT" -E "LD_LIBRARY_PATH=$out" -E "BB_AOT_LIB=$out/libbbaot-linux.so" "$out/runtime-smoke" > "$out/runtime.raw.txt"
sed '/^AOT:/d' "$out/runtime.raw.txt" > "$out/runtime.txt"
diff -u native.txt "$out/runtime.txt"
wc -l native.txt "$out/runtime.txt"
# A modified executable must fail validation before the first guest instruction runs.
mkdir -p "$out/corrupt/inventory"
python3 - "$fixture" "$out/corrupt" <<'PY_CORRUPT'
import json, sys
from pathlib import Path
src, dst = map(Path, sys.argv[1:])
data = bytearray((src / 'inventory/eboot.image.bin').read_bytes())
segment, = json.loads((src / 'inventory/eboot.json').read_text())['segments']
data[segment['vaddr']] ^= 1
(dst / 'inventory/eboot.image.bin').write_bytes(data)
PY_CORRUPT
cd "$out/corrupt"
if "$QEMU" -cpu max -L "$ARM_SYSROOT" -E "LD_LIBRARY_PATH=$out" -E "BB_AOT_LIB=$out/libbbaot-linux.so" "$out/runtime-smoke" > rejection.log 2>&1; then
    echo 'Modified executable was incorrectly accepted' >&2; exit 1
fi
grep -q 'rejecting incompatible library' rejection.log

# Reuse the production bridge and actual generated ARM64 host-call units, with a small Linux veneer registry.
cd "$out"
"$cc" "${link[@]}" -shared -Wl,-soname,libbbaot-host-linux.so,-Bsymbolic,--no-as-needed \
    "$fixture"/host/libbbaot.so.*.o "$fixture/host/libbbaot.table.o" "$fixture/host/libbbaot.helpers.o" \
    -L. -lmain -L"$ARM_SYSROOT/lib" -lm -lc -o libbbaot-host-linux.so
"$cc" "${common[@]}" -I"$fixture/host" -I"$root/src" -I"$root/tests/aot" -c "$root/tests/aot/android_host_test.c" -o host-run.o
"$cxx" "${link[@]}" "${crt[@]}" host-run.o -L. -lmain "${cxx_libs[@]}" "${crt_end[@]}" -o host-runtime-smoke
cd "$fixture/host"
"$QEMU" -cpu max -L "$ARM_SYSROOT" -E "LD_LIBRARY_PATH=$out" -E "BB_AOT_LIB=$out/libbbaot-host-linux.so" "$out/host-runtime-smoke" > "$out/host-runtime.txt"
grep 'PASS: SysV and Microsoft host arguments, nested guest callbacks and per-thread TLS' "$out/host-runtime.txt"
