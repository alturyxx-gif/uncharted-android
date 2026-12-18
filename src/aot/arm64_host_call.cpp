// The AAPCS64 call stub is shared with the existing FEX backend.
// Guest SysV integer arguments use six registers, Microsoft x64 uses four plus shadow space.
#include "arm64_host_call.h"
#include <string.h>

asm(R"(
  .text
  .globl bb_call_host
  .type bb_call_host, %function
bb_call_host:
  stp x29, x30, [sp, #-32]!
  mov x29, sp
  str x19, [sp, #16]
  sub sp, sp, #64
  ldp x9, x10, [x4]
  stp x9, x10, [sp]
  ldp x9, x10, [x4, #16]
  stp x9, x10, [sp, #16]
  ldp x9, x10, [x4, #32]
  stp x9, x10, [sp, #32]
  ldp x9, x10, [x4, #48]
  stp x9, x10, [sp, #48]
  mov x16, x0
  mov x19, x3
  ldp d0, d1, [x2]
  ldp d2, d3, [x2, #16]
  ldp d4, d5, [x2, #32]
  ldp d6, d7, [x2, #48]
  mov x17, x1
  ldp x0, x1, [x17]
  ldp x2, x3, [x17, #16]
  ldp x4, x5, [x17, #32]
  ldp x6, x7, [x17, #48]
  blr x16
  stp x0, x1, [x19]
  stp d0, d1, [x19, #16]
  add sp, sp, #64
  ldr x19, [sp, #16]
  ldp x29, x30, [sp], #32
  ret
  .size bb_call_host, .-bb_call_host
)");

AotHostResult aot_arm64_call_host(const void* fn, GuestAbi abi, const uint64_t* gpr,
                                  const uint64_t (*xmm)[2], const uint64_t* stack) {
    uint64_t x[8], d[8], host_stack[8], out[4];
    if (abi == GUEST_ABI_MS) {
        x[0] = gpr[GUEST_RCX]; x[1] = gpr[GUEST_RDX];
        x[2] = gpr[GUEST_R8]; x[3] = gpr[GUEST_R9];
        memcpy(x + 4, stack + 4, 4 * sizeof(uint64_t));
        memcpy(host_stack, stack + 8, sizeof(host_stack));
    } else {
        x[0] = gpr[GUEST_RDI]; x[1] = gpr[GUEST_RSI]; x[2] = gpr[GUEST_RDX];
        x[3] = gpr[GUEST_RCX]; x[4] = gpr[GUEST_R8]; x[5] = gpr[GUEST_R9];
        memcpy(x + 6, stack, 2 * sizeof(uint64_t));
        memcpy(host_stack, stack + 2, sizeof(host_stack));
    }
    for (unsigned i = 0; i < 8; ++i) d[i] = xmm[i][0];
    bb_call_host(fn, x, d, out, host_stack);
    return {out[0], out[1], out[2], out[3]};
}
