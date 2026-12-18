#!/usr/bin/env bash
# Pinned loop-kernel benchmark on the phone: correctness vs the native oracle, warm FEX cache, then N alternating rounds.
# usage: aot-phone-bench.sh <fixture dir> <out dir> <rounds> <variant>...   (variant = android-<name> binary in the fixture)
set -euo pipefail
W=$1 O=$2 N=$3; shift 3
mkdir -p "$O"
R=$(adb shell -T 'mktemp -d /data/local/tmp/uncharted-aot-bench.XXXXXXXX' | tr -d '\r')
adb shell -T "mkdir $R/inventory" >/dev/null
adb push "$W/inventory/eboot.image.bin" "$R/inventory/" >/dev/null
adb push "$W/libc++_shared.so" "$W/android-fex" "$R/" >/dev/null
for v in "$@"; do adb push "$W/android-$v" "$R/" >/dev/null; done
adb shell -T "chmod 755 $R/android-*"
ok=1
for v in "$@"; do
  adb shell -T "cd $R && ./android-$v" | tr -d '\r' | grep -E '^([[:xdigit:]]{16}|loop) ' > "$O/$v.values" || true
  if diff -q "$W/native.txt" "$O/$v.values" >/dev/null; then echo "correct on phone: $v"; else echo "WRONG on phone: $v"; ok=0; fi
done
FEX="LD_LIBRARY_PATH=. FEX_TSOENABLED=1 BB_FEX_CODE_CACHE=1 BB_FEX_CACHE_DIR=$R/cache"
adb shell -T "cd $R && $FEX ./android-fex" | tr -d '\r' | grep -E '^([[:xdigit:]]{16}|loop) ' > "$O/fex.values" || true
diff -q "$W/native.txt" "$O/fex.values" >/dev/null && echo "correct on phone: fex" || { echo "WRONG on phone: fex"; ok=0; }
adb shell -T "cd $R && $FEX AOT_LOOPS_ONLY=1 BB_FEX_CACHE_GEN=1 BB_FEX_CACHE_GEN_DELAY=2,8 AOT_CACHE_WAIT_SECONDS=12 ./android-fex --bench" > /dev/null
[ $ok = 1 ] || { adb shell -T "rm -rf $R"; exit 1; }
for r in $(seq 1 "$N"); do
  adb shell -T "cd $R && AOT_LOOPS_ONLY=1 $FEX BB_FEX_CACHE_GEN=0 taskset 80 ./android-fex --bench" > "$O/fex-$r.log" 2>&1
  for v in "$@"; do adb shell -T "cd $R && AOT_LOOPS_ONLY=1 taskset 80 ./android-$v --bench" > "$O/$v-$r.log" 2>&1; done
done
grep -q 'FEX code cache: [1-9][0-9]* blocks' "$O/fex-1.log" || echo "WARNING: FEX did not load its cache"
adb shell -T "rm -rf $R"
python3 - "$O" fex "$@" <<'PY'
import re, statistics as st, sys, glob
O=sys.argv[1]; vs=sys.argv[2:]; names=['integer','flags','simd','memory','atomic','direct','indirect']
D={v:{} for v in vs}
for v in vs:
    for f in glob.glob(f'{O}/{v}-*.log'):
        for m in re.finditer(r'^loop_(\w+) ([\d.]+) ns',open(f).read(),re.M): D[v].setdefault(m.group(1),[]).append(float(m.group(2)))
print('%-12s'%'ns/iter'+''.join('%9s'%n for n in names))
for v in vs: print('%-12s'%v+''.join('%9.2f'%st.median(D[v][n]) for n in names))
print('%-12s'%'vs FEX (x)'); 
for v in vs[1:]: print('%-12s'%v+''.join('%9.2f'%(st.median(D['fex'][n])/st.median(D[v][n])) for n in names))
print('spread', {v: round(max(max(D[v][n])/min(D[v][n]) for n in names),2) for v in vs})
PY
