#!/usr/bin/env bash
# Cross-build the same synthetic fixture for Android. No installation or ADB.
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/../.." && pwd)
: "${NDK:?Android NDK}"
: "${FEX_BUILD:?built FEX dependency directory from build_all.sh}"
: "${CPU_OBJECT:?guest_cpu_fex.cpp.o from the Android main target}"
: "${PS4LIFT:?patched ps4lift}"
work=$(realpath -m -- "${1:?existing compare_desktop artifact directory}")
cd "$work"
data=$root/tests/aot
llvm=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
cc=$llvm/aarch64-linux-android33-clang
cxx=$llvm/aarch64-linux-android33-clang++
for mode in separate inline abi-inline; do
    extra=()
    [[ $mode == separate ]] || extra=(--inline-intrinsics "${LLVM_LINK:-$(command -v llvm-link)}")
    [[ $mode != abi-inline ]] || extra+=(--abi-dead-state)
    python "$root/android/scripts/lift/build_aot.py" inventory/eboot.json "android-remill-$mode" \
        --ps4lift "$PS4LIFT" --clang "$llvm/clang" --codegen-clang "${CLANG:-$(command -v clang)}" "${extra[@]}"
    "$cc" -O2 -DAOT_LIFTED -I. -I"$root/android/scripts/rt" "$data/run_kernels.c" \
        -L"android-remill-$mode" -lps4aot -o "android-remill-$mode/run"
done
"$cc" -O2 -DAOT_REFERENCE -I. "$data/run_kernels.c" reference.o reference.table.o -o android-reference
"$cc" -O2 -DAOT_REFERENCE -I. "$data/run_kernels.c" reference-conservative.o \
    reference-conservative.table.o -o android-reference-conservative

"$cc" -O2 -DAOT_FEX -I. -I"$root/src" -c "$data/run_kernels.c" -o fex-run.o
"$cc" -O2 -I"$root/src" -I"$root/gpu/shim" -c "$data/fex_services.c" -o fex-services.o
"$cxx" -std=c++20 -O2 -I"$root/src" -c "$root/src/aot/aot_core.cpp" -o aot-core.o
"$cxx" -std=c++20 -O2 -I"$root/src" -c "$root/src/aot/arm64_host_call.cpp" -o arm64-host-call.o
libs=(
    FEXCore/Source/libFEXCore.a Source/Common/libCommon.a
    Source/Tools/CommonTools/libCommonTools.a FEXCore/Source/libJemallocLibs.a
    Source/Common/cpp-optparse/libcpp-optparse.a External/tiny-json/libtiny-json.a
    FEXCore/Source/libFEXCore_Base.a External/fmt/libfmt.a
    External/xxhash/cmake_unofficial/libxxhash.a External/cephes/libcephes_128bit.a
    External/SoftFloat-3e/libsoftfloat_3e.a External/rpmalloc/librpmalloc.a
)
for i in "${!libs[@]}"; do libs[i]=$FEX_BUILD/${libs[i]}; done
"$cxx" fex-run.o fex-services.o aot-core.o arm64-host-call.o "$CPU_OBJECT" -Wl,--start-group "${libs[@]}" \
    -Wl,--end-group -ldl -llog -o android-fex
cp "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" .
