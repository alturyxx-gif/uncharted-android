#!/usr/bin/env bash
# Run synthetic CPU tests in a fresh shell-owned directory on a connected Android device.
# No APK installation or game/save access.
set -euo pipefail
work=$(realpath -- "${1:?cross-built fixture directory}")
logs=$(realpath -m -- "${2:?new local log directory}")
adb=${ADB:-adb}
mkdir -p "$logs"
remote=$("$adb" shell -T 'mktemp -d /data/local/tmp/uncharted-aot-bench.XXXXXXXX' | tr -d '\r')
[[ $remote == /data/local/tmp/uncharted-aot-bench.* ]] || exit 1
echo "$remote" > "$logs/device-directory.txt"
"$adb" shell -T 'getprop ro.product.model; getprop ro.soc.model; getprop ro.build.version.release' > "$logs/device.txt"
"$adb" shell -T "mkdir '$remote/inventory'"
"$adb" push "$work/inventory/eboot.image.bin" "$remote/inventory/"
"$adb" push "$work/libc++_shared.so" "$work/android-fex" "$work/android-reference" \
    "$work/android-reference-conservative" "$remote/"
for mode in separate inline abi-inline; do
    "$adb" push "$work/android-remill-$mode" "$remote/"
    "$adb" shell -T "chmod 755 '$remote/android-remill-$mode/run'"
done
"$adb" shell -T "chmod 755 '$remote/android-fex' '$remote/android-reference' '$remote/android-reference-conservative'"
pin=
if [[ -n ${CPU_MASK:-} ]]; then
    [[ $CPU_MASK =~ ^[0-9a-fA-F]+$ ]] || { echo 'invalid CPU_MASK' >&2; exit 1; }
    pin="taskset $CPU_MASK"
fi

run() {
    local name=$1 command=$2
    "$adb" shell -T "cd '$remote' && $command" > "$logs/$name.log" 2>&1
}
check_result() {
    local name=$1
    tr -d '\r' < "$logs/$name.log" | grep -E '^([[:xdigit:]]{16}|loop) ' > "$logs/$name.values"
    diff -u "$work/native.txt" "$logs/$name.values"
}

for mode in separate inline abi-inline; do
    run "remill-$mode-correctness" "LD_LIBRARY_PATH=./android-remill-$mode $pin ./android-remill-$mode/run"
    check_result "remill-$mode-correctness"
done
for mode in reference reference-conservative; do
    run "$mode-correctness" "$pin ./android-$mode"
    check_result "$mode-correctness"
done

# The original backend's scalar TSO mode is the baseline. The additional relaxed
# run isolates the reference compiler's current default memory ordering.
for tso in 1 0; do
    cache="$remote/cache-$tso"
    fex="LD_LIBRARY_PATH=. FEX_TSOENABLED=$tso BB_FEX_CODE_CACHE=1 BB_FEX_CACHE_DIR=$cache AOT_LOOPS_ONLY=1"
    run "fex-$tso-correctness" "$fex BB_FEX_CACHE_GEN=0 $pin ./android-fex"
    check_result "fex-$tso-correctness"
    run "fex-$tso-prime" "$fex BB_FEX_CACHE_GEN=1 BB_FEX_CACHE_GEN_DELAY=2,8 AOT_CACHE_WAIT_SECONDS=12 $pin ./android-fex --bench"
done
for repeat in 1 2 3; do
    for mode in separate inline abi-inline; do
        run "remill-$mode-$repeat" "AOT_LOOPS_ONLY=1 LD_LIBRARY_PATH=./android-remill-$mode $pin ./android-remill-$mode/run --bench"
    done
    for mode in reference reference-conservative; do
        run "$mode-$repeat" "AOT_LOOPS_ONLY=1 $pin ./android-$mode --bench"
    done
    for tso in 1 0; do
        run "fex-$tso-warm-$repeat" "AOT_LOOPS_ONLY=1 LD_LIBRARY_PATH=. FEX_TSOENABLED=$tso BB_FEX_CODE_CACHE=1 BB_FEX_CACHE_GEN=0 BB_FEX_CACHE_DIR=$remote/cache-$tso $pin ./android-fex --bench"
        if ! grep -Eq 'FEX code cache: [1-9][0-9]* blocks, .* mapped in ' "$logs/fex-$tso-warm-$repeat.log"; then
            echo "FEX did not confirm persistent cache loading: fex-$tso-warm-$repeat.log" >&2
            exit 1
        fi
    done
done

echo "Benchmark logs: $logs (device test files: $remote)"
