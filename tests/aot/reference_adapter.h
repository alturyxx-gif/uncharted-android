/* Minimal ABI adapter for the v2 reference objects in this fixture only. */
#include "kernel_addresses.h"
#include <stdatomic.h>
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

extern uint8_t bbr_dirty[];
static uint64_t dirty_entries;

/* AOT_DIRTY_UNIT=<hex image offset>: mark that unit dirty (as the runtime does when its code changes) and run it here
 * instead: the flag is cleared around the call, so the unit's own code stands in for "the new code". Tests the slow paths
 * of every caller (the call-site dirty test, the unit-entry test) without changing results. */
void bbr_dirty_entry(uint64_t *state, uint64_t offset)
{
    for (uint64_t i = 0; i < bbr_unit_count; ++i) {
        if (bbr_units[i].offset == offset && bbr_dirty[i]) {
            ++dirty_entries;
            bbr_dirty[i] = 0;
            state[RIP] = offset + bbr_image_base;
            bbr_units[i].entry(state);
            bbr_dirty[i] = 1;
            return;
        }
    }
    fprintf(stderr, "Unexpected dirty unit %#" PRIx64 " at %#" PRIx64 "\n", offset, state[RIP]);
    abort();
}

static void mark_dirty_from_env(void)
{
    const char *unit = getenv("AOT_DIRTY_UNIT");
    if (!unit) return;
    const uint64_t offset = strtoull(unit, NULL, 16);
    for (uint64_t i = 0; i < bbr_unit_count; ++i)
        if (bbr_units[i].offset == offset) { bbr_dirty[i] = 1; return; }
    fprintf(stderr, "AOT_DIRTY_UNIT %s: no such unit\n", unit);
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

extern void *const bbr_units_c[] __attribute__((weak));
/* The compiler's inline dispatch cache: legacy 4096 or an exported entry count. */
struct dispatch_entry { _Atomic uint64_t target; void (*fn)(uint64_t *); };
/* defined by the compiled code's table object (bb-recomp --dispatch-cache); weak: absent in other builds */
extern struct dispatch_entry bbr_dispatch_cache[] __attribute__((weak));
extern const uint64_t bbr_dispatch_cache_count __attribute__((weak));

static void fill_inline_cache(uint64_t target, void (*fn)(uint64_t *))
{
    if (!bbr_dispatch_cache) return;
    const uint64_t count = &bbr_dispatch_cache_count ? bbr_dispatch_cache_count : 4096;
    struct dispatch_entry *e = &bbr_dispatch_cache[((target >> 4) ^ (target >> 16)) & (count - 1)];
    uint64_t empty = 0;
    if (!atomic_compare_exchange_strong_explicit(&e->target, &empty, 1,
                                                memory_order_relaxed, memory_order_relaxed)) return;
    e->fn = fn;
    atomic_store_explicit(&e->target, target, memory_order_release);
}

static void (*find_unit(uint64_t target))(uint64_t *)
{
    const unsigned slot = (unsigned)(target >> 2) & 63;
    if (dispatch_cache[slot].target == target) return dispatch_cache[slot].entry;
    for (uint64_t i = 0; i < bbr_unit_count; ++i) {
        if (bbr_units[i].offset + bbr_image_base == target) {
            dispatch_cache[slot].target = target;
            dispatch_cache[slot].entry = bbr_units[i].entry;
            if (!bbr_units_c) fill_inline_cache(target, bbr_units[i].entry);
            return bbr_units[i].entry;
        }
    }
    fprintf(stderr, "Unresolved fixture unit %#" PRIx64 "\n", target);
    abort();
}

/* bb-recomp --reg-calls: the register-convention body of a unit (bbr_units_c[i]), or null for a target that has none. */
static struct { uint64_t target; void *body; } body_cache[64];

void *bbr_lookup_c(uint64_t target)
{
    const unsigned slot = (unsigned)(target >> 2) & 63;
    if (body_cache[slot].target == target) return body_cache[slot].body;
    if (!bbr_units_c) return NULL;
    for (uint64_t i = 0; i < bbr_unit_count; ++i) {
        if (bbr_units[i].offset + bbr_image_base == target) {
            body_cache[slot].target = target;
            body_cache[slot].body = bbr_units_c[i];
            fill_inline_cache(target, (void (*)(uint64_t *))bbr_units_c[i]); /* --reg-calls --dispatch-cache: bodies */
            return bbr_units_c[i];
        }
    }
    return NULL;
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
    mark_dirty_from_env();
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
