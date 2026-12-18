/* Aligned memory ordering and atomic contention tests for the experimental lowering. */
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef AOT_REFERENCE
#include "reference_adapter.h"
#elif defined(AOT_LIFTED)
#include "ps4rt.h"
#include "kernel_addresses.h"
static uint64_t invoke(uint64_t entry, uint64_t a, uint64_t b, uint64_t c)
{
    const uint64_t args[] = {a, b, c};
    struct ps4rt_result result = ps4rt_call(entry, args, 3, NULL, 0, 0);
    if (result.escape) abort();
    return result.rax;
}
#define CALL(name, a, b, c) invoke(aot_##name, a, b, c)
#else
#define DECLARE(name) extern uint64_t aot_##name(uint64_t, uint64_t, uint64_t)
DECLARE(publish);
DECLARE(consume);
DECLARE(atomic);
DECLARE(mp_check);
DECLARE(mp_produce);
DECLARE(mp_consume);
#define CALL(name, a, b, c) aot_##name(a, b, c)
#endif

static unsigned ITERATIONS = 20000; /* AOT_LITMUS_ITERATIONS */
/* AOT_LITMUS_OFFSET: byte offset of the two 8-byte slots from a 64-byte boundary. 12 puts the data slot across a
 * 16-byte boundary (the split path of the LSE2 TSO lowering), 0 keeps both aligned. */
static _Alignas(64) uint8_t slot_area[128];
static uint64_t *slots;
static _Alignas(64) _Atomic uint64_t acknowledged;
static _Alignas(64) uint64_t count;

static void *producer(void *unused)
{
    (void)unused;
    for (uint64_t i = 1; i <= ITERATIONS; ++i) {
        while (atomic_load_explicit(&acknowledged, memory_order_acquire) != i - 1) {}
        CALL(publish, (uintptr_t)slots, i, i ^ UINT64_C(0x9e3779b97f4a7c15));
    }
    return NULL;
}

static void *consumer(void *unused)
{
    (void)unused;
    for (uint64_t i = 1; i <= ITERATIONS; ++i) {
        if (CALL(consume, (uintptr_t)slots, i, 0) != (i ^ UINT64_C(0x9e3779b97f4a7c15)))
            abort();
        atomic_store_explicit(&acknowledged, i, memory_order_release);
    }
    return NULL;
}

static void *increment(void *unused)
{
    (void)unused;
    for (unsigned i = 0; i < ITERATIONS; ++i) CALL(atomic, (uintptr_t)&count, 1, 0);
    return NULL;
}

static _Atomic uint64_t violations;
static void *mp_producer(void *unused)
{
    (void)unused;
    CALL(mp_produce, (uintptr_t)slots, (uint64_t)ITERATIONS * 20, 0);
    return NULL;
}
static void *mp_consumer(void *unused)
{
    (void)unused;
    for (int r = 0; r < 20; ++r) violations += CALL(mp_consume, (uintptr_t)slots, ITERATIONS, 0);
    return NULL;
}

static void run_threads(void *(*first)(void *), void *(*second)(void *))
{
    pthread_t a, b;
    if (pthread_create(&a, NULL, first, NULL) || pthread_create(&b, NULL, second, NULL))
        abort();
    if (pthread_join(a, NULL) || pthread_join(b, NULL)) abort();
}

int main(void)
{
#ifdef AOT_REFERENCE
    initialize_reference();
#endif
    const char *it = getenv("AOT_LITMUS_ITERATIONS"), *off = getenv("AOT_LITMUS_OFFSET");
    if (it) ITERATIONS = (unsigned)strtoul(it, NULL, 10);
    slots = (uint64_t *)(slot_area + (off ? strtoul(off, NULL, 10) % 64 : 0));
    run_threads(producer, consumer);
    run_threads(increment, increment);
    if (count != 2 * ITERATIONS) abort();
    memset(slots, 0, 16);
    run_threads(mp_producer, mp_consumer);
    if (violations) {
        printf("FAIL %llu reads saw data < flag (memory order not kept)\n", (unsigned long long)violations);
        return 3;
    }
    printf("PASS %u ordered publications and %u atomic increments\n", ITERATIONS, 2 * ITERATIONS);
}
