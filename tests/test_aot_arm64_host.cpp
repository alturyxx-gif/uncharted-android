// Test the production AAPCS64 bridge with a freestanding AArch64 executable under QEMU.
#include "../src/aot/arm64_host_call.h"

struct IntegerPair { uint64_t first, second; };
struct FloatPair { double first, second; };

extern "C" void* memcpy(void* dest, const void* src, size_t n) {
    auto* d = static_cast<unsigned char*>(dest);
    const auto* s = static_cast<const unsigned char*>(src);
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dest;
}
extern "C" void* memset(void* dest, int value, size_t n) {
    auto* d = static_cast<unsigned char*>(dest);
    for (size_t i = 0; i < n; ++i) d[i] = static_cast<unsigned char>(value);
    return dest;
}

static IntegerPair integer16(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f,
                             uint64_t g, uint64_t h, uint64_t i, uint64_t j, uint64_t k, uint64_t l,
                             uint64_t m, uint64_t n, uint64_t o, uint64_t p) {
    return {a+2*b+3*c+4*d+5*e+6*f+7*g+8*h, i+2*j+3*k+4*l+5*m+6*n+7*o+8*p};
}
static FloatPair mixed(uint64_t a, double b, uint64_t c, double d, uint64_t e, double f, uint64_t g, double h) {
    return {a + 2*b + 3*c + 4*d, e + 2*f + 3*g + 4*h};
}
static uint64_t bits(double d) { uint64_t b; memcpy(&b, &d, sizeof(b)); return b; }

static int run() {
    uint64_t gpr[16] {}, xmm[16][2] {}, stack[16] {};
    const unsigned sysv[] = {GUEST_RDI, GUEST_RSI, GUEST_RDX, GUEST_RCX, GUEST_R8, GUEST_R9};
    for (unsigned i = 0; i < 6; ++i) gpr[sysv[i]] = i + 1;
    for (unsigned i = 0; i < 10; ++i) stack[i] = i + 7;
    const auto sysv_result = aot_arm64_call_host(reinterpret_cast<const void*>(integer16), GUEST_ABI_SYSV, gpr, xmm, stack);
    if (sysv_result.rax != 204 || sysv_result.rdx != 492) return 1;

    // Microsoft x64: four GPR arguments, four shadow words, the fifth through sixteenth arguments on the stack.
    const unsigned ms[] = {GUEST_RCX, GUEST_RDX, GUEST_R8, GUEST_R9};
    for (unsigned i = 0; i < 4; ++i) { gpr[ms[i]] = i + 1; stack[i] = 0xdeadbeef; }
    for (unsigned i = 4; i < 16; ++i) stack[i] = i + 1;
    const auto ms_result = aot_arm64_call_host(reinterpret_cast<const void*>(integer16), GUEST_ABI_MS, gpr, xmm, stack);
    if (ms_result.rax != 204 || ms_result.rdx != 492) return 2;

    for (unsigned i = 0; i < 4; ++i) { gpr[sysv[i]] = i * 2 + 1; xmm[i][0] = bits(i * 2 + 2.0); }
    const auto fp_result = aot_arm64_call_host(reinterpret_cast<const void*>(mixed), GUEST_ABI_SYSV, gpr, xmm, stack);
    if (fp_result.xmm0 != bits(30.0) || fp_result.xmm1 != bits(70.0)) return 3;
    return 0;
}

extern "C" [[noreturn]] void _start() {
    register long result asm("x0") = run();
    register long syscall_number asm("x8") = 93; // Linux AArch64 exit
    asm volatile("svc #0" : : "r"(result), "r"(syscall_number) : "memory");
    __builtin_unreachable();
}
