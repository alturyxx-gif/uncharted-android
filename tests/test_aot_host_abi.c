/* The PC AOT bridge must honor registered SysV and Microsoft x64 callbacks. */
#include "../src/guest_cpu_native.c"
#include <assert.h>

static uint64_t __attribute__((sysv_abi)) sysv_target(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h)
{
    assert(a == 1 && b == 2 && c == 3 && d == 4 && e == 5 && f == 6 && g == 7 && h == 8);
    return 36;
}

static uint64_t __attribute__((ms_abi)) ms_target(
    uint64_t a, double b, uint64_t c, double d, uint64_t e, uint64_t f, uint64_t g, uint64_t h)
{
    assert(a == 1 && b == 2.0 && c == 3 && d == 4.0 && e == 5 && f == 6 && g == 7 && h == 8);
    return 36;
}

int main(void)
{
    uint64_t gpr[16] = {0}, xmm[16][2] = {{0}}, stack[16] = {0};
    uint64_t target = (uint64_t)(uintptr_t)sysv_target;
    host_register(target, GUEST_ABI_SYSV, "sysv");
    gpr[GUEST_RDI] = 1; gpr[GUEST_RSI] = 2; gpr[GUEST_RDX] = 3;
    gpr[GUEST_RCX] = 4; gpr[GUEST_R8] = 5; gpr[GUEST_R9] = 6;
    stack[0] = 7; stack[1] = 8;
    assert(aot_call_host(target, gpr, xmm, stack).rax == 36);

    target = (uint64_t)(uintptr_t)ms_target;
    host_register(target, GUEST_ABI_MS, "ms");
    gpr[GUEST_RDI] = 99; gpr[GUEST_RSI] = 99;
    gpr[GUEST_RCX] = 1; gpr[GUEST_RDX] = 2; gpr[GUEST_R8] = 3; gpr[GUEST_R9] = 4;
    double two = 2.0, four = 4.0;
    memcpy(&xmm[1][0], &two, sizeof(two));
    memcpy(&xmm[3][0], &four, sizeof(four));
    stack[0] = stack[1] = stack[2] = stack[3] = 99; // Microsoft shadow space
    stack[4] = 5; stack[5] = 6; stack[6] = 7; stack[7] = 8;
    assert(aot_call_host(target, gpr, xmm, stack).rax == 36);
    puts("PASS: AOT SysV and Microsoft x64 host calls");
    return 0;
}
