/* Linux/QEMU-only adapter for the production AOT core. The Android bridge and loader are
 * built separately by build_android_runtime_smoke.sh. No FEX runtime is needed in this fixture. */
#include "aot/aot_core.h"
#include <cstdlib>

extern "C" {
uint64_t runtime_fiber_stack_top(uint64_t) { return 0; }
int guest_cpu_init(void) { return 0; }
int guest_cpu_emulated(void) { return 1; }
int guest_cpu_signal(int, void*, void*) { return 0; }
void guest_cpu_code_cache_crashed(int, void*) {}
void guest_cpu_code_cache(const char*, const void* image, uint64_t size, const uint64_t (*)[2], size_t,
                          const uint64_t*, size_t, int stable) {
    const AotHooks hooks {};
    const char* lib = std::getenv("BB_AOT_LIB");
    if (!stable || !lib || aot_load(lib, reinterpret_cast<uintptr_t>(image), size, &hooks)) std::_Exit(31);
}
uint64_t guest_call(uintptr_t entry, const uint64_t* args, unsigned count) {
    return aot_call(entry, args, count, nullptr);
}
}
