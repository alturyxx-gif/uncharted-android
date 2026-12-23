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
case "$resolution" in 640x360|960x540|1280x720|1920x1080) ;; *) echo "Unsupported AOT resolution: $resolution" >&2; exit 2;; esac
height=${resolution#*x}
dynamic=${BB_AOT_DYNAMIC_RESOLUTION:-1}
if [[ $height == 1080 ]]; then dynamic=0; fi
export BB_AOT_DYNAMIC_RESOLUTION=$dynamic
# The native 1080p layout has original movie code, so its variant is built once.
# All lower resolutions share the same input and library.
if [[ ${ALL_RESOLUTIONS:-0} == 1 && $dynamic != 1 ]]; then
    echo 'ALL_RESOLUTIONS=1 requires a below-1080p input patch' >&2
    exit 2
fi
# Prepare one exact patch per supported size from the user's original image.
if [[ $dynamic == 1 ]]; then
    mkdir -p "$output/presets"
    python3 - "$root" "$game" "$boot" "$output/presets" <<'PYTHON'
import json
import sys
from pathlib import Path
root, game, boot, output = sys.argv[1:]
g2 = Path(root) / 'android/scripts/g2'
sys.path.insert(0, str(g2))
from recipe_from_preset import load_image, make_preset
recipe = json.loads((g2 / 'recipes' / (game + '.json')).read_text())
image = load_image(boot)
for size in ('640x360', '960x540', '1280x720', '1920x1080'):
    data = make_preset(recipe, image, *map(int, size.split('x')))
    if data is None:
        raise SystemExit('Resolution recipe does not match prepared executable')
    (Path(output) / (size + '.bin')).write_bytes(data)
PYTHON
    cmp "$patch" "$output/presets/$resolution.bin"
fi

prepare_input() {
    local size=$1 preset=$2 dest=$3 attempt
    local vdec_env=("BB_VDEC_CONTENT=$size")
    if [[ $size == 1920x1080 ]]; then vdec_env=(-u BB_VDEC_CONTENT); fi
    mkdir -p "$dest/dump" "$dest/user" "$dest/work"
    # No GPU initialization or guest execution. The user directory contains no original saves.
    for attempt in 1 2 3 4 5; do
        if env "${vdec_env[@]}" BB_AOT_DUMP_ONLY=1 BB_AOT_ANDROID_PATCHES=1 BB_AOT_DUMP="$dest/dump" BB_CONFIG="$dest/settings.ini" \
            "$probe" "$boot" --content-profile "$content" --app0 "$app0" --app0-update "$update" --user "$dest/user" \
            --timeout 30 --patches "$preset" > "$dest/dump.log" 2>&1; then
            break
        fi
        if [[ $attempt == 5 ]] || ! grep -q 'some thunks placed by search' "$dest/dump.log"; then
            tail -30 "$dest/dump.log" >&2
            exit 1
        fi
        echo "Thunk arena unavailable on attempt $attempt; retrying preparation" >&2
    done
    python3 "$here/make_aot_boot.py" "$boot" "$dest/dump" "$dest/work/boot.bin"
}

prepare_input "$resolution" "$patch" "$output"
if [[ $dynamic == 1 ]]; then
    for size in 640x360 960x540 1280x720; do
        [[ $size != "$resolution" ]] || continue
        dest=$output/verify-res/$size
        prepare_input "$size" "$output/presets/$size.bin" "$dest"
        for suffix in '' .entries .unsafe; do
            cmp "$output/work/boot.bin$suffix" "$dest/work/boot.bin$suffix"
        done
    done
fi
input=$output/work/boot.bin; lib=$output/work/libbbaot.so; log=$output/work/compile.log
nice -n 10 stdbuf -oL -eL "$recomp" --elf "$elf" --boot "$input" --prx-dir "$prx" --so "$lib" \
    --target aarch64 --host oryon --scalar-tso --jobs "${JOBS:-4}" --mem-fraction 0.35 --verify-llvm -O3 \
    --reg-calls --dispatch-cache --resume-entries --resume --extra-entries "$input.entries" --abi-unsafe "$input.unsafe" \
    --ndk "$ndk" --progress 2>&1 | tee "$log"
verify_args=()
package_args=()
package_name=$game-${height}p-aot.zip
if [[ $dynamic == 1 ]]; then
    package_args+=(--dynamic-resolution)
    package_name=$game-universal-aot.zip
fi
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
if [[ $dynamic == 1 ]]; then
    for size in 640x360 960x540 1280x720; do
        [[ $size != "$resolution" ]] || continue
        dest=$output/verify-res/$size
        python3 "$here/verify_android_aot.py" --library "$lib" --compiler-input "$input" --dump "$dest/dump" \
            --report "$dest/work/verification.json" "${verify_args[@]}"
    done
fi
python3 "$here/package_android_aot.py" --game "$game" --resolution "$resolution" --boot "$boot" --patch "$patch" \
    --compiler-input "$input" --elf "$elf" --prx-dir "$prx" --compiler "$recomp" --library "$lib" --compile-log "$log" \
    --verification "$output/work/verification.json" "${package_args[@]}" "$output/$package_name"

if [[ ${ALL_RESOLUTIONS:-0} == 1 ]]; then
    native_output=$output/native-1080p
    mkdir -p "$native_output"
    ALL_RESOLUTIONS=0 RESOLUTION=1920x1080 BB_AOT_DYNAMIC_RESOLUTION=0 \
        bash "$here/build_android_game.sh" "$game" "$boot" "$content" "$output/presets/1920x1080.bin" "$app0" "$update" "$elf" "$prx" "$native_output"
    python3 "$here/bundle_android_aot.py" "$output/$package_name" "$native_output/$game-1080p-aot.zip" "$output/$game-all-resolutions-aot.zip"
fi
