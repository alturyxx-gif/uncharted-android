/* AOT core: runs the games from an ahead-of-time compiled unit library (bb-recomp with the Uncharted patches, see
 * docs/AOT_DESIGN.md and docs/AOT_RUNTIME_PLAN.md). The CPU backends (guest_cpu_native.c on x86-64 hosts with
 * BB_CPU=aot, guest_cpu_fex.cpp on ARM64) keep the guest_cpu.h interface and call this. */
#ifndef BB_AOT_CORE_H
#define BB_AOT_CORE_H
#include <stddef.h>
#include <stdint.h>
#include "../guest_cpu.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Results of a host function call: rax, rdx, and the low 64 bits of xmm0 and xmm1. */
typedef struct { uint64_t rax, rdx, xmm0, xmm1; } AotHostResult;

/* What the backend provides. */
typedef struct {
    /* 1 when `target` is a host function the guest calls (a veneer, a registered host function). */
    int (*is_host)(uint64_t target);
    /* Calls it with the arguments in the guest registers `gpr` (x86 order), `xmm` (16 x 2 words) and `stack`: the 16
     * guest stack words above the return address (those past the top of the thread's guest stack read as 0). */
    AotHostResult (*call_host)(uint64_t target, const uint64_t *gpr, const uint64_t (*xmm)[2], const uint64_t *stack);
    /* Code with no unit (missing from the library, or a modified unit): run it on another CPU from the state, starting at
     * `target`, until it returns to the address now at [rsp] (call: 1; tail jump: 0). 0 when there is no such CPU. */
    int (*fallback)(void *state, uint64_t target, int call);
    uint64_t (*cpuid)(uint64_t leaf, uint64_t subleaf, uint64_t *hi);
    uint64_t (*rdtsc)(void);
    const char *(*host_name)(uint64_t target); /* for traces; may be null */
    /* Optional paired fast path for backends with immutable host registrations.
     * resolve_host returns a checked, opaque host entry; call_resolved uses that entry.
     * stack_words returns the number of guest stack words needed (up to 16).
     * call_resolved must consume only those words before entering the host function. */
    const void *(*resolve_host)(uint64_t target);
    AotHostResult (*call_resolved)(const void *entry, const uint64_t *gpr, const uint64_t (*xmm)[2], const uint64_t *stack);
    unsigned (*stack_words)(const void *entry);
} AotHooks;

/* Loads the library and checks it against the image the port runs (mapped at `image_base`, `image_size` bytes). 0: on. */
int aot_load(const char *path, uintptr_t image_base, uint64_t image_size, const AotHooks *hooks);
int aot_active(void);
typedef struct { uint64_t dirty_units, fallbacks, unwound_runs; } AotStats;
AotStats aot_stats(void);

/* The guest_cpu.h calls, for the current thread. */
uint64_t aot_call(uintptr_t entry, const uint64_t *args, unsigned count, void *stack_top);
void aot_set_gs_base(uint64_t base);
void aot_set_stack(void *stack_top);
int aot_context_get(GuestContext *out);
int aot_context_set(const GuestContext *in);
uint64_t aot_guest_rsp(void);
int aot_describe_thread(char *out, size_t size);
int aot_describe_registers(char *out, size_t size);
int aot_describe_stack(char *out, size_t size);
int aot_describe_fault(char *out, size_t size, uintptr_t host_pc);

/* The current thread's state (FEX shares it on ARM64). */
void *aot_thread_state(void);

#ifdef __cplusplus
}
#endif
#endif
