// SPDX-License-Identifier: GPL-2.0-or-later
// GuestState: the register file ahead-of-time compiled code (bb-recomp units) runs on. Adapted from the Bloodborne Android
// runtime (cpu/guest_state.h, https://github.com/ducvd89/Bloodborne-Android, GPL-2.0-or-later; modified for the Uncharted
// port). The layout is the compiler's contract: FEXCore's Core::CPUState, which the units are compiled against. The port's
// FEX revision has the identical struct (docs/AOT_RUNTIME_PLAN.md 1.3), so on ARM64 a thread's FEX state is this state.
#ifndef BB_AOT_STATE_H
#define BB_AOT_STATE_H
#include <cstddef>
#include <cstdint>

struct alignas(64) GuestState {
    union XMMRegs {
        struct AVX { uint64_t data[16][4]; } avx;
        struct SSE { uint64_t data[16][2]; uint64_t pad[16][2]; } sse;
    };
    uint64_t InlineJITBlockHeader {};
    uint64_t DeferredSignalRefCount {};
    uint32_t pf_raw {1};
    uint32_t af_raw {};
    uint64_t rip {};
    uint64_t gregs[16] {};
    uint64_t L1Pointer {};
    uint64_t L1Mask {};
    uint64_t callret_sp {};
    uint64_t _pad1 {};   // the compiler's resume flag (resume and granular entries)
    uint64_t avx_high[16][2] {};
    XMMRegs xmm {};
    uint16_t es_idx {}, cs_idx {}, ss_idx {}, ds_idx {};
    uint16_t gs_idx {}, fs_idx {};
    uint32_t mxcsr {};
    uint32_t es_cached {}, cs_cached {}, ss_cached {}, ds_cached {};
    uint64_t gs_cached {};
    uint64_t fs_cached {};
    uint8_t flags[48] {};
    uint64_t mm[8][2] {};
    struct gdt_segment {
        uint16_t Limit0;
        uint16_t Base0;
        uint16_t Base1 : 8;
        uint16_t Type : 4;
        uint16_t S : 1;
        uint16_t DPL : 2;
        uint16_t P : 1;
        uint16_t Limit1 : 4;
        uint16_t AVL : 1;
        uint16_t L : 1;
        uint16_t D : 1;
        uint16_t G : 1;
        uint16_t Base2 : 8;
    };
    gdt_segment* segment_arrays[2] {};
    uint16_t FCW {0x37F};
    uint8_t AbridgedFTW {};
    uint8_t _pad2[5] {};
    gdt_segment private_gdt[32] {};
};
static_assert(offsetof(GuestState, InlineJITBlockHeader) == 0 && offsetof(GuestState, rip) == 24 && offsetof(GuestState, gregs) == 32 &&
              offsetof(GuestState, L1Pointer) == 160 && offsetof(GuestState, _pad1) == 184 && offsetof(GuestState, avx_high) == 192 &&
              offsetof(GuestState, xmm) == 448 && offsetof(GuestState, mxcsr) == 972 && offsetof(GuestState, gs_cached) == 992 &&
              offsetof(GuestState, flags) == 1008 && offsetof(GuestState, mm) == 1056 && offsetof(GuestState, FCW) == 1200 &&
              sizeof(GuestState) == 1472 && alignof(GuestState) == 64,
              "GuestState: the bb-recomp ABI (FEXCore Core::CPUState)");

namespace bbaot {
enum : unsigned { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
// The reset state of a thread's registers (x86-64 power-on values the lowering assumes).
inline void ResetGuestState(GuestState& s) {
    s.flags[1] = 1;       // RFLAG_RESERVED_LOC
    s.flags[9] = 1;       // RFLAG_IF_LOC
    s.flags[10] = 1;      // RFLAG_DF_RAW_LOC: DF clear
    s.flags[27] = 1 << 5; // RFLAG_NZCV_3_LOC: bit 29, carry (inverted inside the JIT)
    s.mxcsr = 0x1F80;
    s.pf_raw = 1;
    s.segment_arrays[0] = s.private_gdt;
    s.segment_arrays[1] = s.private_gdt;
    s.cs_idx = 6 << 3;
    auto* code = &s.private_gdt[6];
    code->Limit0 = 0xFFFF;
    code->Limit1 = 0xF;
    code->L = 1;
    s.cs_cached = 0;
}
} // namespace bbaot
#endif
