/* Linux pthread-backed opaque PS4 mutex handles. No guest threads yet. */
#define _GNU_SOURCE
#include "runtime.h"
#include "gpu/shim/bb_profile.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
typedef struct { int type; } GuestAttr;
typedef struct { pthread_mutex_t native; } GuestMutex;
static _Atomic size_t created, conds;
/* Keep hot counters off shared cache lines. Slots can be reused after wrap. */
enum Counter { Locks, Unlocks, Waits, Wakeups, Switches, NumCounters };
typedef struct { _Alignas(64) size_t count[NumCounters]; } Stats;
static Stats stats[256];
static Stats *thread_stats(void) {
    static unsigned next;
    static _Thread_local Stats *slot;
    static _Thread_local int initialized;
    if (!initialized) {
        if (getenv("BB_FRAME_STATS")) slot = &stats[__atomic_fetch_add(&next, 1, __ATOMIC_RELAXED) % 256];
        initialized = 1;
    }
    return slot;
}
static void count_event(enum Counter field) {
    Stats *slot = thread_stats();
    if (slot) __atomic_fetch_add(&slot->count[field], 1, __ATOMIC_RELAXED);
}
static size_t total(enum Counter field) {
    size_t sum = 0;
    for (unsigned i = 0; i < 256; ++i)
        sum += __atomic_load_n(&stats[i].count[field], __ATOMIC_RELAXED);
    return sum;
}
void runtime_count_switch(void) { count_event(Switches); BBP_ADD(fiber_switches,1); }
size_t runtime_switch_count(void) { return total(Switches); }

static int32_t orbis_error(int e) {
    if (!e) return 0;
    unsigned code;
    switch (e) {
    case EPERM: code=1; break;
    case ENOMEM: code=12; break;
    case EBUSY: code=16; break;
    case EINVAL: code=22; break;
    case EAGAIN: code=35; break;
    case EDEADLK: code=11; break;
    default: fprintf(stderr, "STOP: unmapped host pthread error %d\n", e); runtime_quit(21);
    }
    return (int32_t)(UINT32_C(0x80020000) | code);
}
static ABI int32_t attr_init(GuestAttr **out) {
    if (!out) return orbis_error(EINVAL);
    GuestAttr *attr = malloc(sizeof(*attr));
    if (!attr) return orbis_error(ENOMEM);
    attr->type = 1; *out = attr; return 0;
}
static ABI int32_t attr_type(GuestAttr **attr, int type) {
    if (!attr || !*attr || type < 1 || type > 4) return orbis_error(EINVAL);
    (*attr)->type = type; return 0;
}
/* Priority protocols need a PS4 scheduler; the value is validated and recorded only. */
static ABI int32_t attr_protocol(GuestAttr **attr, int protocol) {
    if (!attr || !*attr || protocol < 0 || protocol > 2) return orbis_error(EINVAL);
    return 0;
}
static ABI int32_t attr_destroy(GuestAttr **attr) {
    if (!attr || !*attr) return orbis_error(EINVAL);
    free(*attr); *attr = NULL; return 0;
}
static ABI int32_t mutex_init(GuestMutex **out, GuestAttr **attr, const char *name) {
    (void)name;
    if (!out || (attr && !*attr)) return orbis_error(EINVAL);
    int type = attr ? (*attr)->type : 1;
    if (type < 1 || type > 4) return orbis_error(EINVAL);
    GuestMutex *mutex = malloc(sizeof(*mutex));
    if (!mutex) return orbis_error(ENOMEM);
    pthread_mutexattr_t native_attr;
    int e = pthread_mutexattr_init(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
    int native_type = type == 2 ? PTHREAD_MUTEX_RECURSIVE : type == 3 ? PTHREAD_MUTEX_NORMAL : PTHREAD_MUTEX_ERRORCHECK;
    e = pthread_mutexattr_settype(&native_attr, native_type);
    if (!e) e = pthread_mutex_init(&mutex->native, &native_attr);
    pthread_mutexattr_destroy(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
    *out = mutex; ++created; return 0;
}
static pthread_mutex_t static_init = PTHREAD_MUTEX_INITIALIZER;
/* Statically initialized handles (0/1) are created once, even under contention. */
static int32_t ensure_mutex(GuestMutex **mutex) {
    if (!mutex) return orbis_error(EINVAL);
    uintptr_t value = __atomic_load_n((uintptr_t *)mutex, __ATOMIC_ACQUIRE);
    if (value == 2) return orbis_error(EINVAL);
    if (value >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*mutex < 2) {
        GuestMutex *created_mutex = NULL;
        e = mutex_init(&created_mutex, NULL, NULL);
        if (!e) __atomic_store_n(mutex, created_mutex, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
/* bbport: a held mutex is retried for a few microseconds before the thread sleeps, as the PS4's
 * libthr spins on a contended mutex before blocking: most of the game's locks are held for
 * microseconds, and a host mutex goes straight to a futex sleep and a wake-up (context switches,
 * tens of microseconds). BB_MUTEX_SPIN_US: the spin in microseconds (default 0: off). U2 on the
 * PC (CPU-bound, 2026-12-15): 10 us caught 233 of ~360 contended locks a frame (contended 14.2%
 * -> 9.3%) but the wait hardly moved (0.62 -> 0.60 ms a frame) nor the FPS. With backoff, 10 and
 * 50 us caught the same (204 vs 206 a frame) and the wait grew (0.62-0.68 -> 0.71-0.76 ms, the
 * spin counted): the locks are released within microseconds or held far beyond 50 us, nothing
 * between. Off until the phone shows a gain (spinning costs power there). Each retry is a
 * trylock, as the profiled path below already does: the same results for every mutex type. */
static unsigned mutex_spin_ns(void) {
    static int ns = -1;
    if (ns < 0) {
        const char *env = getenv("BB_MUTEX_SPIN_US");
        long us = env ? strtol(env, NULL, 10) : 0;
        ns = us > 0 && sysconf(_SC_NPROCESSORS_ONLN) > 1 ? (int)(us < 1000 ? us : 1000) * 1000 : 0;
    }
    return (unsigned)ns;
}
static inline void spin_pause(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}
static uint64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
/* After a trylock found it held (EBUSY): 0 when a retry got it, else EBUSY. */
static int spin_for_mutex(pthread_mutex_t *native) {
    const unsigned budget = mutex_spin_ns();
    if (!budget) return EBUSY;
    /* Backoff: the gap between retries doubles (32 pauses, ~0.5 us, up to 512, ~8 us), so the
     * waiting threads leave the lock's cache line to its holder; the budget bounds the total. */
    const uint64_t end = mono_ns() + budget;
    for (unsigned gap = 32;; gap = gap < 512 ? gap * 2 : 512) {
        for (unsigned i = 0; i < gap; ++i) spin_pause();
        const int r = pthread_mutex_trylock(native);
        if (r != EBUSY) return r;
        if (mono_ns() >= end) return EBUSY;
    }
}
static ABI int32_t mutex_lock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    pthread_mutex_t *native = &(*mutex)->native;
    if (bbp_detail) {
        /* Profiling (docs/profiling.md): a free mutex is a fast lock; a held one is timed until
         * it is ours (mutex_spun: the spin got it). trylock then lock gives the same results as
         * lock for every mutex type. */
        BBP_ADD(mutex_locks, 1);
        int r = pthread_mutex_trylock(native);
        if (r == 0) {
            BBP_ADD(mutex_fast, 1);
        } else if (r == EBUSY) {
            const uint64_t start = bbp_now();
            r = spin_for_mutex(native);
            if (r == 0) BBP_ADD(mutex_spun, 1);
            else if (r == EBUSY) r = pthread_mutex_lock(native);
            BBP_ADD(mutex_slow, 1);
            BBP_ADD(mutex_wait_ns, bbp_now() - start);
        }
        e = orbis_error(r);
        if (!e) count_event(Locks);
        return e;
    }
    int r = mutex_spin_ns() ? pthread_mutex_trylock(native) : EBUSY;
    if (r == EBUSY) {
        r = spin_for_mutex(native);
        if (r == EBUSY) r = pthread_mutex_lock(native);
    }
    e = orbis_error(r);
    if (!e) count_event(Locks);
    return e;
}
static ABI int32_t mutex_trylock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    e = orbis_error(pthread_mutex_trylock(&(*mutex)->native));
    if (!e) count_event(Locks);
    return e;
}
static ABI int32_t mutex_unlock(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return orbis_error(EPERM);
    int32_t e = orbis_error(pthread_mutex_unlock(&(*mutex)->native));
    if (!e) count_event(Unlocks);
    return e;
}
static ABI int32_t mutex_destroy(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return 0;
    int e = pthread_mutex_destroy(&(*mutex)->native);
    if (!e) { free(*mutex); *mutex = (GuestMutex *)(uintptr_t)2; }
    return orbis_error(e);
}
static int deadline_after(struct timespec *end, uint64_t usec) {
    if (clock_gettime(CLOCK_REALTIME, end)) return errno;
    uint64_t ns = (uint64_t)end->tv_nsec + (usec % 1000000) * 1000;
    end->tv_sec += (time_t)(usec / 1000000 + ns / 1000000000);
    end->tv_nsec = (long)(ns % 1000000000);
    return 0;
}
static int32_t timed_error(int e) { return e == ETIMEDOUT ? (int32_t)UINT32_C(0x8002003c) : orbis_error(e); }
static ABI int32_t mutex_timedlock(GuestMutex **mutex, uint32_t usec) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    e = timed_error(pthread_mutex_timedlock(&(*mutex)->native, &end));
    if (!e) count_event(Locks);
    return e;
}
/* Condition variables: opaque handles over host pthread_cond (CLOCK_REALTIME,
 * like FreeBSD's default), sharing the host mutex behind GuestMutex. */
typedef struct { pthread_cond_t native; } GuestCond;

static ABI int32_t cond_init(GuestCond **out, void **attr, const char *name) {
    (void)attr; (void)name;
    if (!out) return orbis_error(EINVAL);
    GuestCond *c = malloc(sizeof(*c));
    if (!c) return orbis_error(ENOMEM);
    int e = pthread_cond_init(&c->native, NULL);
    if (e) { free(c); return orbis_error(e); }
    *out = c; ++conds; return 0;
}
static int32_t ensure_cond(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if (__atomic_load_n((uintptr_t *)cond, __ATOMIC_ACQUIRE) >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*cond < 2) {
        GuestCond *c = NULL;
        e = cond_init(&c, NULL, NULL);
        if (!e) __atomic_store_n(cond, c, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
static ABI int32_t cond_destroy(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if ((uintptr_t)*cond < 2) return 0;
    int e = pthread_cond_destroy(&(*cond)->native);
    if (!e) { free(*cond); *cond = NULL; }
    return orbis_error(e);
}
static ABI int32_t cond_wait(GuestCond **cond, GuestMutex **mutex) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3) return orbis_error(EINVAL);
    count_event(Waits);
    if (bbp_detail) {
        const uint64_t start = bbp_now();
        const int r = pthread_cond_wait(&(*cond)->native, &(*mutex)->native);
        BBP_ADD(cond_waits, 1);
        BBP_ADD(cond_wait_ns, bbp_now() - start);
        return orbis_error(r);
    }
    return orbis_error(pthread_cond_wait(&(*cond)->native, &(*mutex)->native));
}
/* g2-arm64 diagnosis: BB_USLEEP_STATS=1 also reports the guest's timed condition variable waits
 * that last over 30 ms: the thread, the variable, the timeout asked, whether it timed out, the guest
 * stack (U1's game-side stalls, findings 2026-11-01 evening: a job worker asleep on a condition
 * variable for 50-110 ms while the frame waited). */
static int cond_stats_on(void) {
    static _Thread_local int on = -1;
    if (on < 0) { const char *e = getenv("BB_USLEEP_STATS"); on = e && e[0] == '1'; }
    return on;
}
static int32_t cond_wait_until(GuestCond **cond, GuestMutex **mutex, const struct timespec *end) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3 || !end) return orbis_error(EINVAL);
    count_event(Waits);
    if (bbp_detail && !cond_stats_on()) {
        const uint64_t start = bbp_now();
        const int r = pthread_cond_timedwait(&(*cond)->native, &(*mutex)->native, end);
        BBP_ADD(cond_waits, 1);
        BBP_ADD(cond_wait_ns, bbp_now() - start);
        return timed_error(r);
    }
    if (!cond_stats_on()) return timed_error(pthread_cond_timedwait(&(*cond)->native, &(*mutex)->native, end));
    struct timespec a, b, real;
    clock_gettime(CLOCK_MONOTONIC, &a);
    clock_gettime(CLOCK_REALTIME, &real);
    const int r = pthread_cond_timedwait(&(*cond)->native, &(*mutex)->native, end);
    clock_gettime(CLOCK_MONOTONIC, &b);
    const double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
    if (ms > 30.0) {
        const double asked = (end->tv_sec - real.tv_sec) * 1e3 + (end->tv_nsec - real.tv_nsec) / 1e6;
        char name[16] = "", stack[400] = "";
        pthread_getname_np(pthread_self(), name, sizeof(name));
        if (!guest_cpu_describe_stack(stack, sizeof(stack))) stack[0] = 0;
        printf("Long cond wait: thread %d %s, cond %p, %.0f ms of %.0f ms asked, %s;%s\n", (int)gettid(), name,
               (void *)cond, ms, asked, r == ETIMEDOUT ? "timed out" : "woken", stack);
        fflush(stdout);
    }
    return timed_error(r);
}
static ABI int32_t cond_timedwait(GuestCond **cond, GuestMutex **mutex, uint32_t usec) {
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    return cond_wait_until(cond, mutex, &end);
}
static ABI int32_t cond_signal(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    count_event(Wakeups); BBP_ADD(cond_wakeups, 1); return orbis_error(pthread_cond_signal(&(*cond)->native));
}
static ABI int32_t cond_broadcast(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    count_event(Wakeups); BBP_ADD(cond_wakeups, 1); return orbis_error(pthread_cond_broadcast(&(*cond)->native));
}
/* PS4 struct timespec is {int64 sec, int64 nsec}, identical to Linux x86-64. */
typedef struct { int64_t sec, nsec; } GuestTimespec;
static ABI int32_t cond_abs_timedwait(GuestCond **cond, GuestMutex **mutex, const GuestTimespec *abs) {
    if (!abs || abs->nsec < 0 || abs->nsec >= 1000000000) return orbis_error(EINVAL);
    struct timespec end = {.tv_sec = (time_t)abs->sec, .tv_nsec = (long)abs->nsec};
    return cond_wait_until(cond, mutex, &end);
}
/* Condition attributes carry nothing the host condvar uses (clock and pshared are fixed). */
static char condattr_handle;
static ABI int32_t condattr_init(void **out) {
    if (!out) return orbis_error(EINVAL);
    *out = &condattr_handle; return 0;
}
static ABI int32_t condattr_destroy(void **attr) {
    if (!attr || *attr != &condattr_handle) return orbis_error(EINVAL);
    *attr = NULL; return 0;
}
/* POSIX pthread APIs return positive guest errno values, unlike scePthread. */
static int32_t posix_result(int32_t result) { return result ? (int32_t)((uint32_t)result & 0xffff) : 0; }
static ABI int32_t posix_attr_init(GuestAttr **out) { return posix_result(attr_init(out)); }
static ABI int32_t posix_attr_type(GuestAttr **attr,int type) { return posix_result(attr_type(attr,type)); }
static ABI int32_t posix_attr_destroy(GuestAttr **attr) { return posix_result(attr_destroy(attr)); }
static ABI int32_t posix_mutex_init(GuestMutex **out,GuestAttr **attr) { return posix_result(mutex_init(out,attr,NULL)); }
static ABI int32_t posix_mutex_destroy(GuestMutex **m) { return posix_result(mutex_destroy(m)); }
static ABI int32_t posix_mutex_lock(GuestMutex **m) { return posix_result(mutex_lock(m)); }
static ABI int32_t posix_mutex_trylock(GuestMutex **m) { return posix_result(mutex_trylock(m)); }
static ABI int32_t posix_mutex_unlock(GuestMutex **m) { return posix_result(mutex_unlock(m)); }
static ABI int32_t posix_condattr_init(void **a) { return posix_result(condattr_init(a)); }
static ABI int32_t posix_condattr_destroy(void **a) { return posix_result(condattr_destroy(a)); }
static ABI int32_t posix_cond_init(GuestCond **c, void **a) { return posix_result(cond_init(c, a, NULL)); }
static ABI int32_t posix_cond_destroy(GuestCond **c) { return posix_result(cond_destroy(c)); }
static ABI int32_t posix_cond_wait(GuestCond **c, GuestMutex **m) { return posix_result(cond_wait(c, m)); }
static ABI int32_t posix_cond_timedwait(GuestCond **c, GuestMutex **m, const GuestTimespec *t) { return posix_result(cond_abs_timedwait(c, m, t)); }
static ABI int32_t posix_cond_signal(GuestCond **c) { return posix_result(cond_signal(c)); }
static ABI int32_t posix_cond_broadcast(GuestCond **c) { return posix_result(cond_broadcast(c)); }
uintptr_t runtime_mutex_resolve(const char *name) {
    if (!strcmp(name,"m5-2bsNfv7s#p#J")) return (uintptr_t)condattr_init;
    if (!strcmp(name,"waPcxYiR3WA#p#J")) return (uintptr_t)condattr_destroy;
    if (!strcmp(name,"mKoTx03HRWA#I#J")) return (uintptr_t)posix_condattr_init;
    if (!strcmp(name,"dJcuQVn6-Iw#I#J")) return (uintptr_t)posix_condattr_destroy;
    if (!strcmp(name,"0TyVk4MSLt0#I#J")) return (uintptr_t)posix_cond_init;
    if (!strcmp(name,"RXXqi4CtF8w#I#J")) return (uintptr_t)posix_cond_destroy;
    if (!strcmp(name,"Op8TBGY5KHg#I#J")) return (uintptr_t)posix_cond_wait;
    if (!strcmp(name,"27bAgiJmOh0#I#J")) return (uintptr_t)posix_cond_timedwait;
    if (!strcmp(name,"2MOy+rUfuhQ#I#J")) return (uintptr_t)posix_cond_signal;
    if (!strcmp(name,"mkx2fVhNMsg#I#J")) return (uintptr_t)posix_cond_broadcast;
    if (!strcmp(name,"2Tb92quprl0#p#J")) return (uintptr_t)cond_init;
    if (!strcmp(name,"g+PZd2hiacg#p#J")) return (uintptr_t)cond_destroy;
    if (!strcmp(name,"WKAXJ4XBPQ4#p#J")) return (uintptr_t)cond_wait;
    if (!strcmp(name,"BmMjYxmew1w#p#J")) return (uintptr_t)cond_timedwait;
    if (!strcmp(name,"kDh-NfxgMtE#p#J")) return (uintptr_t)cond_signal;
    if (!strcmp(name,"JGgj7Uvrl+A#p#J")) return (uintptr_t)cond_broadcast;
    if (!strcmp(name,"IafI2PxcPnQ#p#J")) return (uintptr_t)mutex_timedlock;
    if (!strcmp(name,"dQHWEsJtoE4#I#J")) return (uintptr_t)posix_attr_init;
    if (!strcmp(name,"mDmgMOGVUqg#I#J")) return (uintptr_t)posix_attr_type;
    if (!strcmp(name,"HF7lK46xzjY#I#J")) return (uintptr_t)posix_attr_destroy;
    if (!strcmp(name,"ttHNfU+qDBU#I#J")) return (uintptr_t)posix_mutex_init;
    if (!strcmp(name,"ltCfaGr2JGE#I#J")) return (uintptr_t)posix_mutex_destroy;
    if (!strcmp(name,"7H0iTOciTLo#I#J")) return (uintptr_t)posix_mutex_lock;
    if (!strcmp(name,"K-jXhbt2gn4#I#J")) return (uintptr_t)posix_mutex_trylock;
    if (!strcmp(name,"2Z+PpY6CaJg#I#J")) return (uintptr_t)posix_mutex_unlock;
    if (!strcmp(name, "F8bUHwAG284#p#J")) return (uintptr_t)attr_init;
    if (!strcmp(name, "iMp8QpE+XO4#p#J")) return (uintptr_t)attr_type;
    if (!strcmp(name, "smWEktiyyG0#p#J")) return (uintptr_t)attr_destroy;
    if (!strcmp(name, "1FGvU0i9saQ#p#J")) return (uintptr_t)attr_protocol;
    if (!strcmp(name, "cmo1RIYva9o#p#J")) return (uintptr_t)mutex_init;
    if (!strcmp(name, "9UK1vLZQft4#p#J")) return (uintptr_t)mutex_lock;
    if (!strcmp(name, "upoVrzMHFeE#p#J")) return (uintptr_t)mutex_trylock;
    if (!strcmp(name, "tn3VlD0hG60#p#J")) return (uintptr_t)mutex_unlock;
    if (!strcmp(name, "2Of0f+3mhhE#p#J")) return (uintptr_t)mutex_destroy;
    return 0;
}
void runtime_mutex_report(void) {
    if (!thread_stats()) {
        printf("Runtime: mutexes created=%zu, condition variables=%zu (counts off)\n", created, conds);
        return;
    }
    printf("Runtime: mutexes created=%zu, locks=%zu, unlocks=%zu\n", created, total(Locks), total(Unlocks));
    printf("Runtime: condition variables created=%zu, waits=%zu, wakeups=%zu\n", conds, total(Waits), total(Wakeups));
}

/* Classify the actual handler, never an import name supplied by the game. */
static int32_t fast_lock(void *p) { return mutex_lock(p); }
static int32_t fast_trylock(void *p) { return mutex_trylock(p); }
static int32_t fast_unlock(void *p) { return mutex_unlock(p); }
MutexCall runtime_mutex_fast_call(const void *fn) {
    if (fn == (const void *)mutex_lock) return fast_lock;
    if (fn == (const void *)mutex_trylock) return fast_trylock;
    if (fn == (const void *)mutex_unlock) return fast_unlock;
    return NULL;
}
