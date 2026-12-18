#!/usr/bin/env bash
# Build a game-independent FEX/AOT differential fixture using the actual Android CPU backend.
# No device access. Run on Android from its directory using LD_LIBRARY_PATH=. and BB_CPU=aot or fex.
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/../.." && pwd)
: "${NDK:?Android NDK}"
: "${BB_RECOMP:?patched bb-recomp}"
: "${FEX_BUILD:?FEX Android build directory}"
: "${ANDROID_BUILD:?Android loader build directory}"
work=$(realpath -m "${1:?artifact directory}"); mkdir -p "$work"; cd "$work"
data=$root/tests/aot
llvm=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
cc=$llvm/aarch64-linux-android33-clang
cxx=$llvm/aarch64-linux-android33-clang++
clang=${CLANG:-clang}
"$clang" -nostdlib -shared -fuse-ld=lld -Wl,--eh-frame-hdr,-Bsymbolic,-e,aot_integer,-z,max-page-size=16384 "$data/kernels.S" -o eboot.bin
"$clang" -O2 "$data/run_kernels.c" "$data/kernels.S" -o native
./native > native.txt
generate_headers() {
python3 "$root/android/scripts/inventory/extract_code.py" "$PWD" "$PWD/inventory"
python3 - <<'PY'
import json, subprocess
with open('kernel_addresses.h', 'w') as out:
    segment, = json.load(open('inventory/eboot.json'))['segments']
    print(f'#define AOT_SEGMENT_ADDRESS {segment["vaddr"]}', file=out)
    print(f'#define AOT_SEGMENT_SIZE {segment["size"]}', file=out)
    for line in subprocess.check_output(['nm', '--defined-only', 'eboot.bin'], text=True).splitlines():
        address, kind, name = line.split()
        if name.startswith('aot_'):
            print(f'#define {name} {0x800000000 + int(address, 16):#x}ULL', file=out)
PY
}
generate_headers
"$BB_RECOMP" --elf eboot.bin --so "$work/libbbaot.so" --target aarch64 --host oryon --scalar-tso --verify-llvm \
    -O3 --reg-calls --dispatch-cache --resume-entries --jobs 2 --ndk "$NDK" --progress > compile.log 2>&1
"$cc" -O2 -DAOT_FEX -I. -I"$root/src" -c "$data/run_kernels.c" -o fex-run.o
"$cc" -O2 -fPIC -I"$root/src" -I"$root/gpu/shim" -c "$data/fex_services.c" -o fex-services.o
libbase=$ANDROID_BUILD/CMakeFiles/main.dir${root}
libs=(FEXCore/Source/libFEXCore.a Source/Common/libCommon.a Source/Tools/CommonTools/libCommonTools.a
      FEXCore/Source/libJemallocLibs.a Source/Common/cpp-optparse/libcpp-optparse.a External/tiny-json/libtiny-json.a
      FEXCore/Source/libFEXCore_Base.a External/fmt/libfmt.a External/xxhash/cmake_unofficial/libxxhash.a
      External/cephes/libcephes_128bit.a External/SoftFloat-3e/libsoftfloat_3e.a External/rpmalloc/librpmalloc.a)
for i in "${!libs[@]}"; do libs[i]=$FEX_BUILD/${libs[i]}; done
"$cxx" -shared -Wl,-soname,libmain.so,-z,global fex-services.o "$libbase/src/guest_cpu_fex.cpp.o" \
    "$libbase/src/aot/aot_core.cpp.o" "$libbase/src/aot/arm64_host_call.cpp.o" \
    -Wl,--start-group "${libs[@]}" -Wl,--end-group -ldl -llog -o libmain.so
"$cxx" fex-run.o -L. -lmain -ldl -o android-cpu-smoke
cp "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" .
# Device usage: BB_CPU=aot BB_AOT_LIB=./libbbaot.so LD_LIBRARY_PATH=. ./android-cpu-smoke > aot.txt
# BB_CPU=fex LD_LIBRARY_PATH=. ./android-cpu-smoke > fex.txt; diff -u native.txt aot.txt; diff -u native.txt fex.txt
# Optional desktop execution of the very same emitted object files against the native oracle.
if [[ -n ${QEMU:-} && -n ${ARM_SYSROOT:-} ]]; then
    "$clang" --target=aarch64-linux-gnu --sysroot="$ARM_SYSROOT" -O2 -fuse-ld=lld -nostdlib \
        -Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1 "$ARM_SYSROOT/lib/crt1.o" "$ARM_SYSROOT/lib/crti.o" \
        -I. -DAOT_REFERENCE "$data/run_kernels.c" libbbaot.so.*.o libbbaot.table.o libbbaot.helpers.o \
        -lc -lm "$ARM_SYSROOT/lib/crtn.o" -o qemu-reference
    "$QEMU" -cpu max -L "$ARM_SYSROOT" ./qemu-reference > qemu-reference.txt
    diff -u native.txt qemu-reference.txt
fi

# Exercise actual registered host veneers, nested callbacks and TLS on multiple threads.
mkdir -p "$work/host"; cd "$work/host"
"$clang" -nostdlib -shared -fuse-ld=lld -Wl,--eh-frame-hdr,-Bsymbolic,-e,aot_host_sysv,-z,max-page-size=16384 \
    "$data/host_kernels.S" -o eboot.bin
generate_headers
"$BB_RECOMP" --elf eboot.bin --so "$PWD/libbbaot.so" --target aarch64 --host oryon --scalar-tso --verify-llvm \
    -O3 --reg-calls --dispatch-cache --resume-entries --jobs 2 --ndk "$NDK" --progress > compile.log 2>&1
"$cc" -O2 -I. -I"$root/src" -I"$data" "$data/android_host_test.c" -L"$work" -lmain -ldl -o android-host-test
# On Android: cd host; BB_CPU=aot BB_AOT_LIB=./libbbaot.so LD_LIBRARY_PATH=.. ./android-host-test
# Also run BB_CPU=fex LD_LIBRARY_PATH=.. ./android-host-test.
