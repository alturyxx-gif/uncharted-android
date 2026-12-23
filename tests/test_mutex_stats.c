/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Isolate the counter paths from the guest CPU and renderer. Link with --gc-sections. */
#include "../src/runtime_mutex.c"
#include <assert.h>

static void *count(void *arg) {
    (void)arg;
    for (unsigned i = 0; i < 10000; ++i) {
        count_event(Locks);
        count_event(Unlocks);
    }
    return NULL;
}

int main(void) {
    const int enabled = getenv("BB_FRAME_STATS") != NULL;
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; ++i) {
        assert(pthread_create(&threads[i], NULL, count, NULL) == 0);
    }
    for (unsigned i = 0; i < 4; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
    }
    assert(total(Locks) == (enabled ? 40000 : 0));
    assert(total(Unlocks) == (enabled ? 40000 : 0));
    assert((thread_stats() != NULL) == enabled);
    printf("Mutex stats %s: passed\n", enabled ? "enabled" : "disabled");
}
