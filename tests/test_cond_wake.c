/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The guest condition variables' waiter count (no wake without a waiter). Link with --gc-sections. */
#include "../src/runtime_mutex.c"
#include <assert.h>

static pthread_mutex_t init = PTHREAD_MUTEX_INITIALIZER;
static GuestMutex m;
static GuestCond c;
static long queued, taken;
enum { ITEMS = 200000, THREADS = 4 };

static void *consume(void *timed) {
    for (;;) {
        pthread_mutex_lock(&m.native);
        while (!queued && taken < ITEMS) {
            struct timespec end;
            clock_gettime(CLOCK_REALTIME, &end);
            end.tv_sec += 5;
            if (timed) assert(gc_timedwait(&c, &m, &end) == 0); /* a lost wake times out */
            else assert(gc_wait(&c, &m) == 0);
        }
        if (taken >= ITEMS) { pthread_mutex_unlock(&m.native); return NULL; }
        --queued;
        if (++taken == ITEMS) gc_wake(&c, 1);
        pthread_mutex_unlock(&m.native);
    }
}

int main(void) {
    (void)init;
    pthread_mutex_init(&m.native, NULL);
    pthread_cond_init(&c.native, NULL);
    pthread_t t[THREADS];
    for (int i = 0; i < THREADS; ++i) assert(!pthread_create(&t[i], NULL, consume, i & 1 ? &c : NULL));
    for (int i = 0; i < ITEMS; ++i) {
        pthread_mutex_lock(&m.native);
        ++queued;
        if (i & 1) pthread_mutex_unlock(&m.native);
        gc_wake(&c, !(i % 7));
        if (!(i & 1)) pthread_mutex_unlock(&m.native);
    }
    for (int i = 0; i < THREADS; ++i) assert(!pthread_join(t[i], NULL));
    assert(taken == ITEMS && !c.waiters);
    printf("Condition wakes: passed\n");
}
