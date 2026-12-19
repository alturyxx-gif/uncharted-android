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

// AOT already has the guest register file and a bounded, zero-padded stack.
// Load AAPCS64 arguments directly instead of building three temporary arrays.
extern "C" void bb_aot_call_host(const void* fn, GuestAbi abi, const uint64_t* gpr,
                                  const uint64_t (*xmm)[2], const uint64_t* stack, uint64_t* out);
static_assert(GUEST_ABI_SYSV == 0 && GUEST_ABI_MS == 1 &&
              GUEST_RCX == 1 && GUEST_RDX == 2 && GUEST_RSI == 6 &&
              GUEST_RDI == 7 && GUEST_R8 == 8 && GUEST_R9 == 9);
asm(R"(
  .text
  .globl bb_aot_call_host
  .type bb_aot_call_host, %function
bb_aot_call_host:
  stp x29, x30, [sp, #-32]!
  mov x29, sp
  str x19, [sp, #16]
  sub sp, sp, #64
  mov x16, x0
  mov x19, x5
  mov x17, x2
  ldr d0, [x3, #0]
  ldr d1, [x3, #16]
  ldr d2, [x3, #32]
  ldr d3, [x3, #48]
  ldr d4, [x3, #64]
  ldr d5, [x3, #80]
  ldr d6, [x3, #96]
  ldr d7, [x3, #112]
  cbnz w1, 1f
  // SysV: six integer guest registers, then two stack words.
  ldp x6, x7, [x4]
  add x4, x4, #16
  ldr x0, [x17, #56]
  ldr x1, [x17, #48]
  ldr x2, [x17, #16]
  ldr x3, [x17, #8]
  ldp x9, x10, [x17, #64]
  b 2f
1:
  // Microsoft: four integer guest registers, four shadow words, then arguments.
  ldp x6, x7, [x4, #48]
  ldr x0, [x17, #8]
  ldr x1, [x17, #16]
  ldp x2, x3, [x17, #64]
  ldp x9, x10, [x4, #32]
  add x4, x4, #64
2:
  ldp x11, x12, [x4]
  stp x11, x12, [sp]
  ldp x11, x12, [x4, #16]
  stp x11, x12, [sp, #16]
  ldp x11, x12, [x4, #32]
  stp x11, x12, [sp, #32]
  ldp x11, x12, [x4, #48]
  stp x11, x12, [sp, #48]
  mov x4, x9
  mov x5, x10
  blr x16
  stp x0, x1, [x19]
  stp d0, d1, [x19, #16]
  add sp, sp, #64
  ldr x19, [sp, #16]
  ldp x29, x30, [sp], #32
  ret
  .size bb_aot_call_host, .-bb_aot_call_host
)");

AotHostResult aot_arm64_call_host(const void* fn, GuestAbi abi, const uint64_t* gpr,
                                  const uint64_t (*xmm)[2], const uint64_t* stack) {
    uint64_t out[4];
    bb_aot_call_host(fn, abi, gpr, xmm, stack, out);
    return {out[0], out[1], out[2], out[3]};
}
