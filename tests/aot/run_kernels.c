/* Run the same inputs either natively or through ps4rt. Compare stdout. */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef AOT_FEX
#include "fex_adapter.h"
#elif defined(AOT_REFERENCE)
#include "reference_adapter.h"
#elif defined(AOT_LIFTED)
#include "ps4rt.h"
#include "kernel_addresses.h"

static uint64_t invoke(uint64_t entry, uint64_t a, uint64_t b, uint64_t c)
{
    const uint64_t args[] = {a, b, c};
    struct ps4rt_result result = ps4rt_call(entry, args, 3, NULL, 0, 0);
    if (result.escape) {
        fprintf(stderr, "entry %#" PRIx64 ": %s at %#" PRIx64 "\n",
                entry, ps4rt_escape_name(result.escape), result.escape_pc);
        exit(1);
    }
    return result.rax;
}
#define CALL(name, a, b, c) invoke(aot_##name, a, b, c)
#else
#define DECLARE(name) extern uint64_t aot_##name(uint64_t, uint64_t, uint64_t)
DECLARE(integer);
DECLARE(flags);
DECLARE(simd);
DECLARE(memory);
DECLARE(atomic);
DECLARE(direct);
DECLARE(indirect);
#define CALL(name, a, b, c) aot_##name(a, b, c)
#endif

static uint64_t random_word(uint64_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

static uint64_t elapsed_ns(struct timespec start, struct timespec end)
{
    return (uint64_t)(end.tv_sec - start.tv_sec) * UINT64_C(1000000000)
           + end.tv_nsec - start.tv_nsec;
}

static int bench(void)
{
    uint64_t lhs[2] = {1, 2}, rhs[2] = {3, 4}, atomic_word = 5;
    uint64_t iterations = 100000;
    struct timespec start, end;
    uint64_t checksum;
    // Time guest calls after a warm-up. Include the adapter cost in each measurement.
#define BENCH(name, a, b, c) \
    do { \
        checksum = 0; \
        for (uint64_t i = 0; i < 1000; ++i) checksum ^= CALL(name, a, b, c); \
        if (clock_gettime(CLOCK_MONOTONIC, &start)) return 1; \
        for (uint64_t i = 0; i < iterations; ++i) checksum ^= CALL(name, a, b, c); \
        if (clock_gettime(CLOCK_MONOTONIC, &end)) return 1; \
        printf("%s %.2f ns/call checksum=%016" PRIx64 "\n", #name, \
               (double)elapsed_ns(start, end) / iterations, checksum); \
    } while (0)
    BENCH(integer, i, i + 1, 0);
    BENCH(flags, i, i + 1, 0);
    BENCH(simd, (uintptr_t)lhs, (uintptr_t)rhs, 0);
    BENCH(memory, (uintptr_t)lhs, (uintptr_t)rhs, 0);
    BENCH(atomic, (uintptr_t)&atomic_word, i, 0);
    BENCH(direct, i, i + 1, 0);
    BENCH(indirect, i, i + 1, i % 2);
#undef BENCH
    return 0;
}

int main(int argc, char **argv)
{
#ifdef AOT_FEX
    initialize_fex();
#elif defined(AOT_REFERENCE)
    initialize_reference();
#endif
    if (argc == 2 && !strcmp(argv[1], "--bench")) {
        int status = bench();
#ifdef AOT_FEX
        const char *delay = getenv("AOT_CACHE_WAIT_SECONDS");
        if (delay) sleep((unsigned)atoi(delay));
#endif
        return status;
    }
    if (argc != 1) return 2;
    static const uint64_t edge[][2] = {
        {0, 0}, {UINT64_MAX, 1}, {INT64_MAX, 1},
        {UINT64_C(1) << 63, UINT64_C(1) << 63},
    };
    uint64_t rng = 1;
    for (unsigned i = 0; i < 68; ++i) {
        const uint64_t a = i < 4 ? edge[i][0] : random_word(&rng);
        const uint64_t b = i < 4 ? edge[i][1] : random_word(&rng);
        uint64_t vec[] = {a, random_word(&rng)}, rhs[] = {b, random_word(&rng)};
        uint8_t bytes[16] = {0x23};
        uint64_t word = a;
        memcpy(bytes + 1, &a, sizeof(a));
        const uint64_t integer = CALL(integer, a, b, 0);
        const uint64_t flags = CALL(flags, a, b, 0);
        const uint64_t direct = CALL(direct, a, b, 0);
        const uint64_t indirect = CALL(indirect, a, b, i % 2);
        const uint64_t simd = CALL(simd, (uintptr_t)vec, (uintptr_t)rhs, 0);
        const uint64_t memory = CALL(memory, (uintptr_t)bytes, (uintptr_t)&b, 0);
        const uint64_t atomic = CALL(atomic, (uintptr_t)&word, b, 0);
        printf("%016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64
               " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64
               " %016" PRIx64 " %016" PRIx64 " ",
               integer, flags, direct, indirect, simd, vec[0], vec[1], memory, atomic, word);
        for (unsigned j = 0; j < sizeof(bytes); ++j) printf("%02x", (unsigned)bytes[j]);
        putchar('\n');
    }
}
