/* Run the real Android CPU abstraction, including the registered host veneer and nested callbacks. */
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "fex_adapter.h"

static uint64_t host16(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f,
                       uint64_t g, uint64_t h, uint64_t i, uint64_t j, uint64_t k, uint64_t l,
                       uint64_t m, uint64_t n, uint64_t o, uint64_t p) {
    const uint64_t words[] = {a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p};
    uint64_t sum = 0;
    for (unsigned z = 0; z < 16; ++z) {
        if (words[z] != z + 1) return UINT64_MAX;
        sum += words[z] * words[z];
    }
    return sum + guest_call(aot_nested, (const uint64_t[]){100,200}, 2);
}

static uintptr_t sysv, ms;
static void* test_thread(void* data) {
    uint64_t tls = (uint64_t)(uintptr_t)data;
    guest_set_gs_base((uintptr_t)&tls);
    for (int i = 0; i < 32; ++i) {
        if (guest_call(aot_read_tls, NULL, 0) != tls ||
            guest_call(aot_host_sysv, (const uint64_t[]){sysv}, 1) != 1796 ||
            guest_call(aot_host_ms, (const uint64_t[]){ms}, 1) != 1796) return (void*)1;
    }
    return NULL;
}

int main(void) {
    initialize_fex();
    sysv = guest_host_function((const void*)host16, "synthetic SysV", GUEST_ABI_SYSV);
    ms = guest_host_function((const void*)host16, "synthetic Microsoft x64", GUEST_ABI_MS);
    if (!sysv || !ms) return 1;
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; ++i) if (pthread_create(&threads[i], NULL, test_thread, (void*)(uintptr_t)(i+1))) return 2;
    for (unsigned i = 0; i < 4; ++i) {
        void* result;
        if (pthread_join(threads[i], &result) || result) return 3;
    }
    puts("PASS: SysV and Microsoft host arguments, nested guest callbacks and per-thread TLS");
    return 0;
}
