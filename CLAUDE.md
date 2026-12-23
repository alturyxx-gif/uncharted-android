# uncharted-android

Port of Uncharted: The Nathan Drake Collection to Android (ARM64) and PC (native Linux, x86-64,
no Wine). Renderer: `gpu/` (shadPS4-based, Vulkan). Runtime: `src/`. Android: `android/`.

## Build
- PC: `bash build.sh`; renderer only: `ninja -C out/gpu bbgpu`
- Android: `WORK=<dir> bash android/scripts/build_all.sh`
- Wake-up stress test: `clang -std=c11 -O2 -pthread -ffunction-sections -fdata-sections -Wl,--gc-sections -I. -Isrc tests/test_cond_wake.c`

## Run on PC
- `BB_GAME_DIR=<folder with eboot.bin> BB_EXE=u1|u2|u3 ./run.sh` (handles game switching).
- `tools/restart.sh` restarts into the level with frame stats; `tools/press.sh <tokens> [s]` sends
  pad input; `tools/soak.sh <s>` survival run; `tools/ab.sh` compares a live toggle bit.

## Profile the phone (adb)
- `python3 tools/profiler/cli.py` (not `-m`). Commands: config, launch, live, record, pull, list,
  analyze latest, bottlenecks, compare, report, serve. See `docs/profiling.md`.
- It targets `dev.unchartedandroid.profiler`; use `--package <id>` before the command for another.
- Manual capture: `BB_PROFILE=1|2|3` in the app's `env.txt`; captures land in
  `/sdcard/Android/data/<package>/files/profiles/`. Game log: `files/bb-probe.log`.
- Power, temperature, CPU and GPU load: `tools/profiler/phone_sample.sh` (usage in its header).
- Call graph: `adb shell simpleperf record --app <package> --call-graph fp -f 1000 -e cpu-clock --duration 30 -o /data/local/tmp/cg.data`,
  then report with the NDK's `simpleperf/bin/linux/x86_64/simpleperf`.
- Deep mode slows the game; turn it off before judging frame rate. Stop the app when done.

## Gotchas
- Upscaling and frame generation need `BB_VELOCITY_PS=f4b18264`, `BB_UPSCALE_BEFORE_CS=aec539f0`
  and `BB_HUDLESS_PS=484cdbf5`. `run.sh` and `run.py` set them; running `bb-probe` directly does not.
- FSR 3.1 is anti-aliasing only in Uncharted unless `BB_VELOCITY_UPSCALE=1` (checked in U3's museum only).
- Lossless Scaling is Android-only. PC uses FSR 3 frame generation.
- `gpu/third_party/fsr-vulkan` has local edits, saved in `patches/fsr-vulkan-local.patch`;
  apply it inside the submodule after a fresh checkout.
- Never commit game files or `Lossless.dll`.
