#!/usr/bin/env bash
# Build the optional native LSFG engine, including its license notices.
# The user's Lossless.dll is only read at runtime.
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/../../.." && pwd)
out=$(realpath -m "${LSFG_OUT:-$root/out/lsfg}")
ndk=${NDK:-/opt/android-sdk/ndk/30.0.16248370}
engine_commit=c29027555cfa8c9fc73c20f03816230becb9f469
mirror_commit=d35751e42ca44e11c46c7c33243faf7f88087081
mkdir -p "$out"
checkout() {
    local url=$1 path=$2 commit=$3
    if [ ! -d "$path/.git" ]; then git clone "$url" "$path"; fi
    if ! git -C "$path" cat-file -e "$commit^{commit}" 2>/dev/null; then
        git -C "$path" fetch origin "$commit"
    fi
    git -C "$path" checkout --detach "$commit"
}
checkout https://github.com/ducvd89/bloodframe.git "$out/bloodframe" "$engine_commit"
# Original DXBC gitlink 78ab59a8aaeb43cd1b0a5e91ba86722433a10b78 is unavailable.
# This pinned legacy mirror preserves that exact dependency according to its provenance.
checkout https://github.com/AlkaidLab/lsfg-vk-android-legacy.git "$out/dxbc-mirror" "$mirror_commit"
cmp "$out/bloodframe/android/bb_lsfg.h" "$root/gpu/third_party/bloodframe/bb_lsfg.h"
for patch in "$root"/android/scripts/port-arm64/bloodframe-patches/*.patch; do
    if ! git -C "$out/bloodframe" apply --reverse --check "$patch" 2>/dev/null; then
        git -C "$out/bloodframe" apply "$patch"
    fi
done
mkdir -p "$out/bloodframe/thirdparty/dxbc"
cp -a "$out/dxbc-mirror/thirdparty/dxbc/." "$out/bloodframe/thirdparty/dxbc/"
sed -i 's/-- thirdparty\/dxbc thirdparty\/pe-parse thirdparty\/volk/-- thirdparty\/pe-parse thirdparty\/volk/'     "$out/bloodframe/build-android.sh"
"$out/bloodframe/build-android.sh" --ndk "$ndk" --api "${API:-33}" \
    --out "$out/engine" --jobs "${GPU_JOBS:-4}"
printf 'DXBC mirror: AlkaidLab/lsfg-vk-android-legacy %s; original gitlink 78ab59a8aaeb43cd1b0a5e91ba86722433a10b78\n' \
    "$mirror_commit" >> "$out/engine/licenses/bloodframe-source.txt"
