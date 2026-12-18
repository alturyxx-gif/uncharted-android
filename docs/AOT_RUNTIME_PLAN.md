# AOT runtime integration plan

Status: plan, written 2026-12-17. Compiler state: `docs/AOT_DESIGN.md` (reference compiler with patches 0001 and 0002).

Scope: the guest CPU backend that runs the games from the compiled libraries, its handling of code that is missing from them, and signals and diagnostics (steps 1–3). Then a phone build with a switch between AOT and FEX (step 4).

Decisions already made:

- **Personal use.** The libraries are built on the PC and packaged into the APK. No on-device compiling, no import, no per-game build UI in the launcher.
- **The compiled libraries are converted game code.** They stay on this machine: the APK build reads them from a local folder (`$WORK/aot-libs/`). They are never committed, and an APK that contains them is never pushed or uploaded (the repository's remote is on GitHub).
- **Test on the PC with x86-64 libraries, not under QEMU.** The port's runtime needs Vulkan; under QEMU an ARM64 build has no GPU driver and the game would stop at its first frame. The compiler can build the same games for x86-64 (`--target x86_64`), and the AOT backend is the same code on both. So on the PC the whole game runs on the AOT backend at full speed with the real driver. That covers everything except the ARM64-specific code generation (the Oryon target, the LSE2 TSO lowering), which the phone tests cover (`tests/aot/phone_loop_bench.sh`, `tests/aot/tso_litmus.*`). QEMU stays for small unit tests.

## Where it plugs in

`src/guest_cpu.h` is the whole boundary between the runtime and guest code, about 15 functions: `guest_cpu_init`, `guest_host_function`, `guest_call`, `guest_call_on_stack`, `guest_set_gs_base`, `guest_set_stack`, `guest_cpu_signal`, `guest_context_get` / `guest_context_set` (fibers), the code cache calls, and the describe functions for diagnostics. Today `guest_cpu_native.c` implements it on x86-64 (guest code runs natively) and `guest_cpu_fex.cpp` on ARM64.

Reference: the Bloodborne runtime's AOT backend (`Bloodborne-Android/cpu/guest_cpu_aot.cpp`, about 1,100 lines, plus `host_call_arm64.S`; GPL-2.0-or-later like the port, so it may be adapted with its notices kept). It is strict (no fallback CPU) and has Bloodborne-specific hooks, but its dispatcher, unwinding, dirty-unit and hook handling match the compiler's ABI (`docs/RECOMP_ABI.md` in the compiler).

## Step 1: the AOT backend

### 1.1 Backend selection

- New `src/guest_cpu_aot.cpp` implementing `guest_cpu.h`.
- Both backends in one build: rename the FEX and native implementations' entry points (`fex_guest_*`, `native_guest_*`) and add `src/guest_cpu_select.c`, which picks one in `guest_cpu_init` from `BB_CPU=fex|aot|native` (default unchanged) and forwards each call through a function table. The FEX backend must stay usable at the same time as the AOT backend (step 2's fallback).
- Cost: one indirect call per boundary crossing; negligible next to the work behind it.

### 1.2 Loading and checking the library

- The library per game: `libbbaot_<title>_<executable hash>.so` from the APK's native library folder (phone) or `BB_AOT_DIR` (PC). Loaded with `dlopen` once the image is prepared and before guest code runs (`probe.c`, where `guest_cpu_code_cache` is called today).
- Checks before use, else a clear message and FEX:
  - `bbr_abi_version == 2` and the ABI flags this backend supports (dirty check 2, dispatch cache 32, register calls 64; refuse unknown bits).
  - `bbr_image_hash` against the hash of the prepared, linked image the port actually maps, so a library built from other bytes or patches never runs.
  - The guest state layout (next point).
- Set `bbr_image_base` to the port's image base; resolve `bbr_units`, `bbr_units_c`, `bbr_unit_count`, `bbr_funcs`, `bbr_dirty`, `bbr_dispatch_cache` with `dlsym`.

### 1.3 Guest state

- The compiled units use FEX's `Core::CPUState` layout from the FEX revision the compiler pins (Bloodborne tool), which need not be the port's FEX revision (`f2b679f6`). **Check this first:** compare the offsets the units use (gregs, rip, xmm, flags, gs/fs, x87, pf/af, the resume flag) with the port's FEX. If they match, a thread can share one state between AOT and FEX (simplest fallback). If not, the backend gets its own struct with the compiler's layout plus explicit copy functions for the fallback, and the compiler exports a layout hash checked at load.
- One state per host thread (thread-local), 64-byte aligned, created on first guest call.

### 1.4 Compiler input = the image the port runs

- The library must be compiled from the exact image the port executes: the prepared, module-linked image (`boot-linked.bin`) with the preparation-time patches (Codex's `android/scripts/inventory/prepare_inputs.py` and `linked_image.py`).
- **Run-time-varying code bytes.** The loader also applies run-time relocations, import thunks and patch recipes, and the FEX cache knows code bytes that differ from run to run (`guest_cpu_code_cache`'s `varying` offsets: values such as thunk addresses used as instruction immediates). For each game, list those offsets and the units that contain them. Then either (a) make those values deterministic (fixed thunk addresses), so the compiler can bake them in and `bbr_image_hash` covers them, or (b) start those units dirty (`bbr_dirty[i] = 1`), so they always run through the fallback. Prefer (a); measure how many units (b) would need.

### 1.5 Calls into guest code

- `guest_call` / `guest_call_on_stack`: set the argument registers (SysV, up to 8 integers as today), rsp on the guest stack, push a sentinel return address, set rip and run: call the unit's wrapper through the dispatcher loop until rip is the sentinel. Return rax.
- Nested calls (a host function the guest called calls guest code again): save and restore the interrupted state, as `guest_cpu_fex.cpp`'s `guest_call` does, including the "below the caller's frame" stack adjustment and the 4 KiB above the outermost rsp.
- `guest_set_gs_base` / `guest_set_stack`: the state's fs/gs base and the thread's guest stack.

### 1.6 Host functions (the port's HLE)

- `guest_host_function(fn, name, abi)` returns a guest-callable address in a reserved range near the image (like FEX's veneer pages), one per host function, recorded in a table. These addresses are not units, so `bbr_lookup_c` returns null for them and calls reach `bbr_dispatch`.
- `bbr_dispatch` on such an address: marshal the arguments from the state (SysV: rdi, rsi, rdx, rcx, r8, r9, then the stack; floats from xmm0–7; the MS ABI variant where `abi` says so), call the host function, put the result in rax (and xmm0 for float results), pop the return address into rip. Reuse the port's FEX marshalling rules (`guest_cpu_fex.cpp`: argument conventions, `runtime_mutex_fast_call` fast path for single-argument mutex calls).
- **Performance:** host calls are frequent (the job system's mutex calls alone were about 270,000 per second in U2). Measure their cost early. If it matters, give host functions a fast path that skips the generic dispatcher: their own lookup-cache entries pointing at a per-function trampoline.

### 1.7 The runtime functions the library calls

`bbr_dispatch`, `bbr_dispatch_tail`, `bbr_lookup_c` (unit table plus the dispatch cache, which it fills write-once), `bbr_unwound`, `bbr_dirty_entry`, `bbr_trap` (guest breaks: hlt/int3/ud2 as the port treats them today), `bbr_syscall`, `bbr_cpuid` (the port's CPUID model, as FEX is configured), `bbr_rdtsc` (the port's TSC scaling, `BB_TSC_SCALE`), `bbr_xgetbv`, `bbr_processor_id`, rounding mode and MXCSR (`bbr_set_rounding`, `bbr_get_rounding`, `bbr_push_rounding`, `bbr_pop_rounding`) and the x87 helpers. Adapt from the Bloodborne backend; check each against what the port's FEX setup does today.

### 1.8 Threads and fibers

- Guest threads: each host thread gets its state on its PS4 stack (as now through `guest_set_stack`).
- **Fibers** (`guest_context_get` / `guest_context_set`, used by the port's ARM64 fibers): inside a host function the guest called, `get` returns the thread's state as it will resume (rip = the return address), and `set` replaces it. After the host function returns, rip may be anywhere (another fiber's resume point), so the calling unit's return check fails and `bbr_unwound` must continue there. That needs **resume entries**: build the libraries with `--resume-entries`, so every call-return block can be entered. Measure its cost on the loop kernels and on code size.
- `guest_cpu_describe_thread`, `guest_cpu_describe_stack`, `guest_cpu_describe_registers`, `guest_cpu_guest_rsp`: from the thread's state.

### 1.9 Building the libraries

- A script (`android/scripts/aot/build_libs.sh`) that, for each game, prepares the linked image as the port does and runs the compiler: ARM64 with `--host oryon --scalar-tso -O3 --reg-calls --dispatch-cache` (plus `--resume-entries`), x86-64 for PC testing. Output to `$WORK/aot-libs/`. About 3 minutes per game for ARM64 on this PC.
- The output name includes the image hash, so a stale library is never picked up.

### Tests for step 1

- Unit tests with synthetic images (no game files, so they can run in CI): calls in and out, nested calls, host functions with integer, float and stack arguments, both ABIs, fiber switches inside host functions, longjmp, dirty units, rejection of wrong ABI version, image hash or flags. Under QEMU for ARM64, natively for x86-64.
- PC: U1 with `BB_CPU=aot` and the x86-64 library: from launch through the collection menu into gameplay (the boat ambush), then U2 (the train) and U3 (the museum), with saves and loads. Compare screenshots and logs with the FEX-free native backend. Cache and profiler on.

## Step 2: code missing from the library

Missing code: an address with no unit (a gap the discovery did not find, code written at run time), a dirty unit (step 1.4 b), or a unit with an unsupported operation (none in U1 today).

### 2.1 Record and stop (first)

- Every miss is written to `aot-misses.log` in the format the compiler's `--extra-entries` reads, with the kind (call, jump, return to a non-unit, unwind) and the caller.
- First mode: stop with a clear message ("strict", as the Bloodborne runtime does). Rebuild the library with the misses as extra entries, repeat until a route plays without misses. This finds the gaps quickly on the PC.

### 2.2 FEX fallback (then)

- For a miss at a call or a tail jump: run the target through the FEX backend with the same guest state and stack, with a sentinel return address swapped in at `[rsp]` for the duration (as `guest_call` does), and continue in AOT code at the real return address when FEX returns to the sentinel. Host functions called from FEX code use FEX's veneers as today; guest code that FEX code calls runs translated by FEX (slower but correct).
- State transfer: shared state if the layouts match (1.3), else the copy functions. Flags, MXCSR, x87 state, fs/gs and the pending exception state must move both ways.
- Not supported in the fallback at first: a miss in the middle of a function (an indirect jump to a non-unit address inside a function) and an unwind across a FEX-run frame. These stay strict (stop and log); add them only if they occur.
- Statistics (the plan's phase 5): fallback calls, unique missing addresses, time in FEX, transitions, by reason; in the profiler capture.

### Tests for step 2

- Synthetic: a library built without one function: the caller runs it through FEX and continues; a dirty unit; a miss inside a host-function callback; a miss on a guest thread.
- PC: start with a library built without discovery (`--no-discovery`) to provoke misses on purpose: the game must play on with the fallback, and the misses log must make the next build complete.

## Step 3: signals and diagnostics

- **Order of signal handlers unchanged:** the CPU backend first, then the renderer's page-tracking handler, then the speculative memory-read recovery. Compiled code accesses guest memory directly, so a write to a page the renderer protects faults in compiled code; the renderer's handler unprotects it and the instruction runs again, as with FEX-translated code. Test this explicitly (GPU-tracked buffers written by the CPU in U2 and U3).
- `guest_cpu_signal` claims nothing in compiled code by default (the LSE2 TSO lowering has no faulting path); it only gives the diagnostics their data.
- **Crash reports:** map a host pc in the library to its unit (from `bbr_units` and the library's symbols) and so to the guest function. Instruction-level mapping: have the compiler emit DWARF line information with the guest offset as the "line", so a host pc maps to the guest instruction (standard tools read it). Implement `guest_cpu_describe_fault` with it.
- `guest_cpu_code_cache_crashed` and the FEX cache guard: unchanged for FEX; for AOT a crash marks nothing (the library is fixed).

### Tests for step 3

- Synthetic: a fault in a unit is reported with the right guest address; a write to a protected page from a unit continues after the handler unprotects it.
- PC: the renderer's page tracking with AOT in U2's and U3's heaviest scenes (their GPU memory behaviour is the most demanding), with screenshot comparison.

## Step 4: the phone, with a switch

- Android build: both backends in the `main` target. Locally compiled ARM64 libraries are imported as hashed packages into the app-private directory. The APK contains the runtime and launcher only.
- Switch: the launcher's Native CPU section selects FEX or experimental AOT, default FEX. Resolve the active game and resolution on every game process restart. Strict mode rejects a missing, corrupted or incompatible library. The user can select FEX to collect execution context and rebuild; stateful AOT/FEX fallback is deferred until validated.
- Profiler: record which backend runs, fallback statistics, and the AOT counters, so the dashboard can compare.
- Then the real comparison (the plan's phase 10): the same scenes with FEX and with AOT, a fixed FPS cap, alternating order, CPU load, frame times, temperature. That also settles the open compiler questions: the Oryon scheduling model, the cost of the larger code, the inlining level.

## Order and effort

| Step | Effort | Notes |
|---|---|---|
| 1.3 state layout check, 1.4 varying bytes per game | 0.5–1 day | first: they decide the fallback design and the build inputs |
| 1.1, 1.2, 1.5, 1.7 backend skeleton, loading, calls, runtime functions | 2–3 days | unit tests alongside |
| 1.6 host functions | 1–2 days | the most frequent transition; measure early |
| 1.8 threads and fibers (resume entries) | 1–2 days | U2/U3 use fibers heavily |
| 1.9 library build script | 0.5 day | |
| PC: U1, U2, U3 into gameplay on x86-64 libraries | 2–4 days | the main debugging time |
| 2.1 strict mode and misses log | 0.5 day | before PC testing |
| 2.2 FEX fallback | 2–3 days | after strict mode works |
| 3 signals and diagnostics | 1–2 days | |
| 4 phone build and switch | 1–2 days | then the benchmark |

## Risks

- **State layout mismatch** between the compiler's FEX revision and the port's: a separate struct and copies (1.3). Small, but must be known first.
- **Run-time-varying code bytes** (1.4): if many units contain them and they cannot be made deterministic, those units run on FEX and the gain shrinks. Measure first.
- **Host call overhead** (1.6): a slow host-call path could eat the gain in HLE-heavy code (the job system's locks). Measure in the first PC runs.
- **Fibers and resume entries** (1.8): `--resume-entries` makes every call-return block enterable, which costs code size and optimization. Measure on the kernels and in U2/U3.
- **x86-64 libraries test the runtime, not the ARM64 code generation.** Differences between the two targets (the TSO lowering, the Oryon model) are covered by the phone tests from `docs/AOT_DESIGN.md`. Bugs that only appear with ARM64 code and real game timing will only show on the phone.
