/* Minimal ABI adapter for the v2 reference objects in this fixture only. */
#include "kernel_addresses.h"
#ifdef AOT_REFERENCE_TSO
#include <stdatomic.h>

/* Single-thread fixture adapters only. Production unaligned atomicity still
 * requires a validated implementation with the guest CPU's memory model. */
uint64_t bbr_tso_unaligned_load(uint64_t address, unsigned size)
{
    uint64_t value = 0;
    if (size != 2 && size != 4 && size != 8) abort();
    memcpy(&value, (void *)(uintptr_t)address, size);
    atomic_thread_fence(memory_order_acquire);
    return value;
}

void bbr_tso_unaligned_store(uint64_t address, uint64_t value, unsigned size)
{
    if (size != 2 && size != 4 && size != 8) abort();
    atomic_thread_fence(memory_order_release);
    memcpy((void *)(uintptr_t)address, &value, size);
}
#endif

typedef struct {
    uint64_t offset;
    void (*entry)(uint64_t *);
} Unit;
extern const Unit bbr_units[];
extern const uint64_t bbr_unit_count;
extern const uint32_t bbr_abi_version;
extern uint64_t bbr_image_base;

enum {
    RIP = 3, RAX = 4, RDX = 6, RSP = 8, RSI = 10, RDI = 11,
    STATE_WORDS = 184,
};
#define IMAGE_BASE UINT64_C(0x800000000)

void bbr_dirty_entry(uint64_t *state, uint64_t offset)
{
    fprintf(stderr, "Unexpected dirty unit %#" PRIx64 " at %#" PRIx64 "\n", offset, state[RIP]);
    abort();
}

void bbr_unwound(uint64_t *state)
{
    fprintf(stderr, "Unexpected unwind at %#" PRIx64 "\n", state[RIP]);
    abort();
}

/* Indirect targets: a small direct-mapped cache in front of the unit table, as a
 * runtime would have, so the indirect benchmark does not time a linear search. */
static struct { uint64_t target; void (*entry)(uint64_t *); } dispatch_cache[64];

static void (*find_unit(uint64_t target))(uint64_t *)
{
    const unsigned slot = (unsigned)(target >> 2) & 63;
    if (dispatch_cache[slot].target == target) return dispatch_cache[slot].entry;
    for (uint64_t i = 0; i < bbr_unit_count; ++i) {
        if (bbr_units[i].offset + bbr_image_base == target) {
            dispatch_cache[slot].target = target;
            dispatch_cache[slot].entry = bbr_units[i].entry;
            return bbr_units[i].entry;
        }
    }
    fprintf(stderr, "Unresolved fixture unit %#" PRIx64 "\n", target);
    abort();
}

void bbr_dispatch_tail(uint64_t *state)
{
    find_unit(state[RIP])(state);
}

void bbr_dispatch(uint64_t *state, uint64_t target)
{
    find_unit(target)(state);
}

static void initialize_reference(void)
{
    if (bbr_abi_version != 2) abort();
    bbr_image_base = IMAGE_BASE;
}

static uint64_t invoke(uint64_t entry, uint64_t a, uint64_t b, uint64_t c)
{
    _Alignas(64) uint64_t state[STATE_WORDS] = {0};
    _Alignas(16) uint64_t stack[128] = {0};
    state[RIP] = entry;
    state[RDX] = c;
    state[RSP] = (uintptr_t)&stack[127];
    state[RSI] = b;
    state[RDI] = a;
    bbr_dispatch_tail(state);
    if (state[RIP] || state[RSP] != (uintptr_t)(stack + 128)) abort();
    return state[RAX];
}
#define CALL(name, a, b, c) invoke(aot_##name, a, b, c)
