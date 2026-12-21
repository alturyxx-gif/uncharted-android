#!/usr/bin/env bash
# Headless PC preparation, resumable ARM64 compilation and atomic import-package publication.
# The prepared boot/content/patch files must come from the same user-owned game installation.
# usage: build_android_game.sh <u1|u2|u3> <boot-linked.bin> <content.bin> <resolution patch.bin>
#        <base game directory> <update directory> <raw executable ELF> <PRX directory> <output directory>
set -euo pipefail
game=${1:?game}; case "$game" in u1|u2|u3) ;; *) echo 'Expected u1, u2 or u3' >&2; exit 2;; esac
boot=$(realpath "${2:?boot-linked.bin}"); content=$(realpath "${3:?content.bin}"); patch=$(realpath "${4:?resolution patch}")
app0=$(realpath "${5:?base game}"); update=$(realpath "${6:?update directory}")
elf=$(realpath "${7:?decrypted ELF}"); prx=$(realpath "${8:?PRX directory}"); mkdir -p "${9:?output directory}"; output=$(realpath "$9")
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd)
recomp=${BB_RECOMP:-/tmp/uncharted-bbr-build/fex/Bin/bb-recomp}
probe=${BB_PROBE:-$root/out/bb-probe}; ndk=${NDK:-/opt/android-sdk/ndk/30.0.16248370}
resolution=${RESOLUTION:-1280x720}
case "$resolution" in 960x540|1280x720) ;; *) echo "Unsupported AOT resolution: $resolution" >&2; exit 2;; esac
height=${resolution#*x}
mkdir -p "$output/dump" "$output/user" "$output/work"
# No GPU initialization or guest execution. The temporary user directory contains no original saves.
BB_AOT_DUMP_ONLY=1 BB_AOT_ANDROID_PATCHES=1 BB_AOT_DUMP="$output/dump" BB_VDEC_CONTENT="$resolution" BB_CONFIG="$output/settings.ini" \
    "$probe" "$boot" --content-profile "$content" --app0 "$app0" --app0-update "$update" --user "$output/user" \
    --timeout 30 --patches "$patch" > "$output/dump.log" 2>&1
python3 "$here/make_aot_boot.py" "$boot" "$output/dump" "$output/work/boot.bin"
input=$output/work/boot.bin; lib=$output/work/libbbaot.so; log=$output/work/compile.log
nice -n 10 stdbuf -oL -eL "$recomp" --elf "$elf" --boot "$input" --prx-dir "$prx" --so "$lib" \
    --target aarch64 --host oryon --scalar-tso --jobs "${JOBS:-4}" --mem-fraction 0.35 --verify-llvm -O3 \
    --reg-calls --dispatch-cache --resume-entries --resume --extra-entries "$input.entries" --abi-unsafe "$input.unsafe" \
    --ndk "$ndk" --progress 2>&1 | tee "$log"
verify_args=()
package_args=()
if [[ -n ${BBR_HOT_FUNCS:-} ]]; then package_args+=(--hot-functions "$BBR_HOT_FUNCS"); fi
if [[ ${BBR_TSO_LOOP_CHECKS:-0} == 1 ]]; then package_args+=(--tso-loop-checks); fi
if [[ ${BBR_HOT_INLINE:-0} == 1 ]]; then package_args+=(--hot-inline); fi
if [[ ${BBR_PRUNE_ARGS:-0} == 1 ]]; then package_args+=(--prune-args); fi
if [[ ${BBR_PRUNE_RELOADS:-0} == 1 ]]; then package_args+=(--prune-reloads); fi
if [[ ${BBR_VECTOR_LANES:-0} == 1 ]]; then package_args+=(--vector-lanes); fi
if [[ ${BBR_XMM_ARGS:-4} == 8 ]]; then package_args+=(--xmm-args 8); fi
if [[ -n ${BBR_INDIRECT_PROFILE:-} ]]; then package_args+=(--indirect-profile "$BBR_INDIRECT_PROFILE"); fi
if [[ -n ${BBR_DIRECT_PROFILE:-} ]]; then package_args+=(--direct-profile "$BBR_DIRECT_PROFILE"); fi
if [[ ${BBR_RECORD_EDGES:-0} == 1 ]]; then package_args+=(--record-edges); fi
if [[ -n ${BB_ANDROID_LOADER:-} ]]; then verify_args+=(--loader "$BB_ANDROID_LOADER"); fi
python3 "$here/verify_android_aot.py" --library "$lib" --compiler-input "$input" --dump "$output/dump" \
    --report "$output/work/verification.json" "${verify_args[@]}"
python3 "$here/package_android_aot.py" --game "$game" --resolution "$resolution" --boot "$boot" --patch "$patch" \
    --compiler-input "$input" --elf "$elf" --prx-dir "$prx" --compiler "$recomp" --library "$lib" --compile-log "$log" \
    --verification "$output/work/verification.json" "${package_args[@]}" "$output/$game-${height}p-aot.zip"
