/* Linux/QEMU-only adapter for the production AOT core. The Android bridge and loader are
 * built separately by build_android_runtime_smoke.sh. No FEX runtime is needed in this fixture. */
#include "aot/arm64_host_call.h"
#include <cstdlib>

namespace {
struct Host { const void* fn; GuestAbi abi; };
Host hosts[16];
unsigned host_count;
constexpr uint64_t host_base = 0x70000000;
const Host* lookup(uint64_t target) {
    const uint64_t offset = target - host_base;
    return offset % 16 == 0 && offset / 16 < host_count ? &hosts[offset / 16] : nullptr;
}
const void* resolve_host(uint64_t target) { return lookup(target); }
unsigned stack_words(const void* entry) { return static_cast<const Host*>(entry)->abi == GUEST_ABI_MS ? 16 : 10; }
AotHostResult call_host(const void* entry, const uint64_t* gpr, const uint64_t (*xmm)[2], const uint64_t* stack) {
    const auto* host = static_cast<const Host*>(entry);
    if (!host) std::_Exit(31);
    return aot_arm64_call_host(host->fn, host->abi, gpr, xmm, stack);
}
}

extern "C" {
uint64_t runtime_fiber_stack_top(uint64_t) { return 0; }
uint64_t runtime_fiber_stack_bounds(uint64_t* bottom) { *bottom=0; return 0; }
int guest_cpu_init(void) { return 0; }
int guest_cpu_emulated(void) { return 1; }
int guest_cpu_signal(int, void*, void*) { return 0; }
void guest_cpu_code_cache_crashed(int, void*) {}
void guest_cpu_code_cache(const char*, const void* image, uint64_t size, const uint64_t (*)[2], size_t,
                          const uint64_t*, size_t, int stable) {
    const AotHooks hooks {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, resolve_host, call_host, stack_words};
    const char* lib = std::getenv("BB_AOT_LIB");
    if (!stable || !lib || aot_load(lib, reinterpret_cast<uintptr_t>(image), size, &hooks)) std::_Exit(31);
}
uintptr_t guest_host_function(const void* fn, const char*, GuestAbi abi) {
    if (!fn || host_count >= sizeof(hosts)/sizeof(hosts[0])) std::_Exit(31);
    const unsigned index = host_count++;
    hosts[index] = {fn, abi};
    return host_base + index * 16;
}
void guest_set_gs_base(uint64_t base) { aot_set_gs_base(base); }
uint64_t guest_call(uintptr_t entry, const uint64_t* args, unsigned count) {
    return aot_call(entry, args, count, nullptr);
}
}
