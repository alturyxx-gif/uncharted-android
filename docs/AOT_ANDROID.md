# Android AOT development workflow

The experimental Android backend uses the same AOT dispatcher and guest state as the PC prototype. It reuses the port's ARM64 veneer registry and AAPCS64 host-call stub, routes host-to-guest calls through AOT, and retains FEX's CPUID model for development. `BB_CPU=aot` skips FEX translation and cache generation. The default FEX execution path is still available. The AOT backend is strict and stops on missing code or incompatible unit bytes. The collection menu and the U1 opening level have executed on the Galaxy S25 Ultra. Full gameplay compatibility remains under evaluation.

Packages target CUSA02320 update 1.02 at 960x540 or 1280x720 internal resolution, with the Snapdragon 8 Elite/Oryon feature set and scalar x86 TSO lowering. The launcher checks the game, resolution, original linked image, patch and compiled library SHA-256, and the runtime checks the CPU features, ABI and every unit's live bytes. Imported packages are stored read-only in the development app's private storage. The Android loader and launcher are distributed without converted game binaries.

## Desktop preparation and compilation

Build the port's desktop preparation executable with `CC=clang bash build.sh`. This build itself launches no game. The compiler is a separate checkout of the pinned Bloodborne Android Rebuild Tool revision described in [the reference compiler instructions](../android/scripts/reference_compiler/README.md). Apply patches 0001, 0002 and 0003 in that order. Patch 0003 changes the locally built ARM64 libraries' Android loader dependency to `libmain.so`. Build `bb-recomp` using the reference tool's CMake configuration and Android NDK r30.

Use the existing prepared `boot-linked.bin`, `content.bin` and a 1280x720 patch for each game. The compiler's original ELF and PRX headers must be from the same game/update. See `android/scripts/inventory/prepare_inputs.py` for extracting those headers and linking the modules. The following example assumes U1's prepared files are in `prepared-u1`, the extracted ELF and modules are in `headers-u1`, and the base and update folders are supplied by the user.

```bash
BB_RECOMP=/path/to/bb-recomp \
BB_ANDROID_LOADER=/path/to/android-build/libmain.so \
NDK=/opt/android-sdk/ndk/30.0.16248370 JOBS=4 \
bash android/scripts/aot/build_android_game.sh u1 \
  prepared-u1/boot-linked.bin prepared-u1/content.bin prepared-u1/u1-1280x720.bin \
  /path/to/Uncharted /path/to/Uncharted-UPDATE \
  headers-u1/eboot.elf headers-u1/sce_module out/compiled-u1
```

Repeat with `u2` and `u3` and their own matching inputs. For 540p, generate a 960x540 patch using the same resolution recipe as the launcher (`make_preset` in `android/scripts/g2/recipe_from_preset.py`), use that patch and set `RESOLUTION=960x540` for the wrapper. Use separate output directories for each game and resolution. The wrapper sets `BB_AOT_DUMP_ONLY` and `BB_AOT_ANDROID_PATCHES`, so it skips GPU initialization and exits before guest execution. It reproduces Android's mouse-hook exclusion, U1 floating-point thunk, job-lock validation and default worker scheduling patches. The loader's pointer pools are data segments, zeroed in the compiler input and filled by the live runtime. This makes cross-process code hashes independent of host pointer values. The U1 physics thunk returns via a relative branch, and Android reserves the executable and its thunk arena together to preserve the compiled relative layout and keep the FEX persistent cache available.

The compiler saves completed shards under `work/` and supports restart with `--resume`. Its progress lines are recorded in `compile.log` and printed as it runs. The wrapper verifies the unit ranges and the compiler-input and live-dump hashes, and, if `BB_ANDROID_LOADER` is provided, checks that the runtime exports the required AOT symbols. Only a passing build and matching verification report can publish the game-specific ZIP. The output ZIP is atomically replaced. It contains `manifest.json` and `libbbaot.so`; keep those locally and transfer them only to the user's test device.

## Development APK

The existing Android build process remains the entry point. Reuse the established dependency cache and explicitly choose an isolated package identifier. For the tested Arch Linux installation with SDK build-tools 35.0.0 and NDK r30:

```bash
WORK=/path/to/uncharted-android-work \
SDK=/opt/android-sdk NDK=/opt/android-sdk/ndk/30.0.16248370 \
BUILD_TOOLS=35.0.0 S25=1 APP_ID=dev.unchartedandroid.aotdev \
APP_LABEL='Uncharted AOT Dev' VERSION_SUFFIX=-aot-dev \
bash android/scripts/build_all.sh
```

`APP_ID` keeps the development install and its saves separate from the existing application. The locally signed APK must contain `libmain.so`, `libbbgpu.so`, `libbbprepare.so` and the existing Android dependencies. It does not ship `libbbaot.so`. Install only the development package on an authorized test device. Prepare the original extracted base/update files through the launcher, select 960x540 or 1280x720, and import the three matching game-specific ZIPs in Native CPU. Import progress and cancellation are available; a failed import leaves the previously published package selected. The clear-library action removes only the chosen game's imported AOT cache. AOT selection takes effect at game start and at collection-menu transitions. An incompatible import or live image stops AOT startup with a diagnostic; select FEX for comparison or recompile the matching configuration.

## Automated checks without opening the game

```bash
AOT_QEMU=/path/to/qemu-aarch64-static python -m pytest -q tests/test_aot_*.py
NDK=/path/to/ndk BB_RECOMP=/path/to/bb-recomp \
FEX_BUILD=/path/to/fex-android ANDROID_BUILD=/path/to/android-build \
bash tests/aot/build_android_runtime_smoke.sh out/aot-android-runtime-smoke
ARM_SYSROOT=/path/to/aarch64-glibc-sysroot ARM_GCC_DIR=/path/to/aarch64-gcc-libdir \
QEMU=/path/to/qemu-aarch64-static \
bash tests/aot/test_qemu_runtime.sh out/aot-android-runtime-smoke
```

The first command checks the ARM64 host-call bridge under QEMU as well as existing desktop tests, deterministic compiler input, package publication, fiber stack boundaries, indirect dispatch cache collision handling and incompatible image rejection. The second builds a synthetic Android FEX/AOT differential runner, without user-owned game files. The third runs the production AOT core under ARM64 Linux/QEMU against the same compiler-emitted objects and compares its results against native x86. It also rejects a deliberately modified fixture image, and runs generated SysV and Microsoft x64 guest calls through the ARM64 bridge (16 integer arguments, nested callbacks and per-thread TLS). This is Linux/QEMU execution with a test veneer registry, not Android device validation.

On the physical test device, the synthetic directory can be copied into an isolated `/data/local/tmp` folder and run with `LD_LIBRARY_PATH=.`. Compare `BB_CPU=fex ./android-cpu-smoke` and `BB_CPU=aot BB_AOT_LIB=./libbbaot.so ./android-cpu-smoke` output against `native.txt` after removing backend diagnostics. The `host/` subdirectory contains `android-host-test` and its own `libbbaot.so`. Run both modes there with `LD_LIBRARY_PATH=..`, including `BB_CPU=aot BB_AOT_LIB=./libbbaot.so` and `BB_CPU=fex`. Each must print the PASS result for its host-call, nested-callback and TLS checks. Then launch the actual games through the development APK. The original installation, save directories and original game data should be kept separate during testing.

## Initial physical-device validation

On the Galaxy S25 Ultra (SM-S938U), the isolated development APK ran the synthetic ARM64 differential fixture in both FEX and AOT modes. Both produced all 136 native-x86 reference outputs, and both passed SysV and Microsoft x64 host arguments, nested callbacks and per-thread TLS. The games were compiled for Snapdragon 8 Elite at 1280x720. Offline verification passed for U1 (28,649 units), U2 (42,451 units) and U3 (57,504 units), with no reported unsupported instruction traps. The actual U1 library loaded with all 28,649 live unit hashes matching and no fallback. The first one-minute loaded gameplay capture averaged 52.45 FPS with a 60 FPS cap; battery temperature rose from 33.2°C to 35.5°C. Initial FEX runs occurred at higher temperature and one ran with its cache disabled; they are diagnostic captures. No controlled comparative performance conclusion is established.

## Remaining validation

- Android device execution, including ELF loading, actual host callbacks and fibers, audio, graphics, save/load and collection-menu transitions.
- Compare against warm-cache FEX, with the same game checkpoint, settings, fixed camera, controller input policy, resolution, temperature and measurement window. Capture at least one minute of the loaded level per mode before extended gameplay.
- Full instruction, memory ordering, fault recovery and long-run behavior, including renderer page tracking under ARM64 AOT. Native-PC testing does not establish ARM64 compatibility.
- Safe AOT/FEX fallback or separate missing-target collection. `aot-misses-<game>.log` records missing targets, and the compiler accepts them as extra entries for later builds. No live register-state transfer to FEX is attempted yet.
- Standalone runtime without FEX, portable CPU builds, additional resolutions beyond 540p and 720p, and game versions, on-device compilation and production packaging. The PC-derived U1 donut artifact is still open.
