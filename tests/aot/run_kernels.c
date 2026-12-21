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
DECLARE(loop_integer);
DECLARE(loop_flags);
DECLARE(loop_simd);
DECLARE(loop_memory);
DECLARE(loop_stride);
DECLARE(loop_vectorcall);
DECLARE(loop_atomic);
DECLARE(loop_direct);
DECLARE(loop_indirect);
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
    // Looping kernels: one guest call runs the workload many times, so the result is
    // the translated code's own cost per iteration (median of 5 timed calls).
    static uint8_t buffer[64] = {0x23, 0x45};
    static _Alignas(16) uint8_t stride_buffer[2000000 * 8 + 16];
    const char *offset_env = getenv("AOT_STRIDE_OFFSET");
    const unsigned stride_offset = offset_env ? (unsigned)strtoul(offset_env, NULL, 10) & 15 : 0;
    uint64_t lanes[2] = {1, 2}, addend[2] = {3, 4};
    const char *only = getenv("AOT_LOOP_ONLY"); /* time just this loop kernel (for hardware-counter runs) */
    if (!only || !strcmp(only, "stride")) {
        for (size_t i = 0; i < sizeof(stride_buffer); ++i) stride_buffer[i] = (uint8_t)(i * 13 + 5);
    }
#define LOOP(name, b, c) \
    if (!only || !strcmp(only, #name)) do { \
        const uint64_t n = 2000000; \
        double best[5]; \
        checksum = CALL(loop_##name, 1000, b, c); \
        for (unsigned r = 0; r < 5; ++r) { \
            if (clock_gettime(CLOCK_MONOTONIC, &start)) return 1; \
            checksum ^= CALL(loop_##name, n, b, c); \
            if (clock_gettime(CLOCK_MONOTONIC, &end)) return 1; \
            best[r] = (double)elapsed_ns(start, end) / n; \
        } \
        for (unsigned x = 0; x < 5; ++x) \
            for (unsigned y = x + 1; y < 5; ++y) \
                if (best[y] < best[x]) { double t = best[x]; best[x] = best[y]; best[y] = t; } \
        printf("loop_%s %.3f ns/iter checksum=%016" PRIx64 "\n", #name, best[2], checksum); \
    } while (0)
    LOOP(integer, 12345, 0);
    LOOP(flags, 12345, 0x9e3779b97f4a7c15);
    LOOP(simd, (uintptr_t)lanes, (uintptr_t)addend);
    LOOP(memory, (uintptr_t)buffer, 5);
    LOOP(stride, (uintptr_t)(stride_buffer + stride_offset), 0);
    LOOP(vectorcall, (uintptr_t)lanes, (uintptr_t)addend);
    LOOP(atomic, (uintptr_t)&atomic_word, 3);
    LOOP(direct, 12345, 0);
    LOOP(indirect, 12345, 0);
#undef LOOP
    // AOT_LOOPS_ONLY: skip the per-call timings, which mostly measure the cost of entering
    // guest code (and crash the FEX harness after ~100k calls; not investigated).
    if (getenv("AOT_LOOPS_ONLY")) return 0;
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
        const uint64_t n = 1 + i % 9;
        uint8_t buf64[64];
        for (unsigned j = 0; j < sizeof(buf64); ++j) buf64[j] = (uint8_t)(a >> (j % 8 * 8)) ^ (uint8_t)j;
        uint64_t lv[2] = {a, b}, rv[2] = {b, a};
        uint64_t aw = a;
        const uint64_t l_integer = CALL(loop_integer, n, a, 0);
        const uint64_t l_flags = CALL(loop_flags, n, a, b);
        const uint64_t l_simd = CALL(loop_simd, n, (uintptr_t)lv, (uintptr_t)rv);
        const uint64_t l_memory = CALL(loop_memory, n, (uintptr_t)buf64, b);
        _Alignas(16) uint8_t stride_bytes[96];
        for (unsigned j = 0; j < sizeof(stride_bytes); ++j) stride_bytes[j] = (uint8_t)(a >> (j % 8 * 8)) ^ (uint8_t)j;
        const uint64_t l_stride = CALL(loop_stride, n, (uintptr_t)(stride_bytes + i % 16), 0);
        const uint64_t l_vectorcall = CALL(loop_vectorcall, n, (uintptr_t)lv, (uintptr_t)rv);
        const uint64_t l_atomic = CALL(loop_atomic, n, (uintptr_t)&aw, b);
        const uint64_t l_direct = CALL(loop_direct, n, a, 0);
        const uint64_t l_indirect = CALL(loop_indirect, n, a, 0);
        uint64_t digest = 0;
        for (unsigned j = 0; j < sizeof(buf64); ++j) digest = digest * 131 + buf64[j];
        printf("loop %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64
               " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 "\n",
               l_integer, l_flags, l_simd, lv[0], lv[1], l_memory, digest, l_atomic, aw,
               l_direct, l_indirect, l_stride, l_vectorcall);
    }
#ifdef AOT_REFERENCE
    if (getenv("AOT_DIRTY_UNIT")) fprintf(stderr, "dirty entries: %" PRIu64 "\n", dirty_entries);
#endif
}
