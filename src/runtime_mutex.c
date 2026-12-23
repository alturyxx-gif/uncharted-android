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
#include <stdint.h>
#include <unistd.h>
typedef struct { int type; } GuestAttr;
typedef struct MutexReport MutexReport;
typedef struct {
    pthread_mutex_t native;   /* BB_GUEST_LOCK=pthread (and off Linux) */
    uint32_t state;           /* own lock: 0 free, 1 held, 2 held with sleepers */
    int type;                 /* PS4 type: 1 error-checking, 2 recursive, 3 normal, 4 adaptive */
    uintptr_t owner;          /* own lock: the holder (thread token), 0 none */
    uint32_t count;           /* own lock: recursive depth */
    MutexReport *report; char name[32];
} GuestMutex;
static _Atomic size_t created, conds;
/* Keep hot counters off shared cache lines. Slots can be reused after wrap. */
enum Counter { Locks, Unlocks, Waits, Wakeups, Switches, NumCounters };
typedef struct { _Alignas(64) size_t count[NumCounters]; } Stats;
static Stats stats[256];
static Stats *thread_stats(void) {
    static int enabled = -1;
    int on = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (on < 0) {
        on = getenv("BB_FRAME_STATS") != NULL;
        __atomic_store_n(&enabled, on, __ATOMIC_RELAXED);
    }
    if (!on) return NULL;
    static unsigned next;
    static _Thread_local Stats *slot;
    if (!slot) {
        slot = &stats[__atomic_fetch_add(&next, 1, __ATOMIC_RELAXED) % 256];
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
/* bbport diagnosis: BB_MUTEX_REPORT=1: per guest mutex, every 10 s, the locks with the most
 * waiting: name, locks and contended locks, total and longest wait, hold times (average,
 * longest, holds over 50 us) and the game code that holds and waits on it (call sites as guest
 * offsets: the return address of the lock call). Statistics are updated while their mutex is
 * held, so they need no lock of their own; the report reads them racily (diagnosis). */
uintptr_t runtime_guest_image_base(void); /* probe.c */
enum { SITES = 6 };
typedef struct { uint32_t site; uint32_t count; uint64_t ns, max_ns; } SiteStat;
struct MutexReport {
    GuestMutex *mutex; /* identity only: never read through (it may be destroyed) */
    char name[32];
    uint64_t acquired_ns; uint32_t depth; uint32_t holder_site;
    uint64_t locks, contended, wait_ns, wait_max, holds, hold_ns, hold_max, long_holds;
    SiteStat holders[SITES], waiters[SITES];
    uint64_t wait_hist[8], hold_hist[8]; /* <1, <5, <20, <50, <200, <1000, <5000, more (us) */
};
static void hist_add(uint64_t *h, uint64_t ns) {
    static const uint64_t edges[7] = {1000, 5000, 20000, 50000, 200000, 1000000, 5000000};
    int i = 0;
    while (i < 7 && ns >= edges[i]) ++i;
    ++h[i];
}
static void hist_print(const char *what, const uint64_t *h) {
    uint64_t n = 0;
    for (int i = 0; i < 8; ++i) n += h[i];
    if (!n) return;
    static const char *labels[8] = {"<1", "1-5", "5-20", "20-50", "50-200", "200-1000", "1-5 ms", ">5 ms"};
    printf("      %s:", what);
    for (int i = 0; i < 8; ++i) if (h[i]) printf(" %s us %.1f%%", labels[i], 100.0 * h[i] / n);
    printf("\n");
}
static int mreport_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("BB_MUTEX_REPORT") != NULL;
    return on;
}
static _Thread_local uint32_t tl_site;
/* The game's call site: set at each exported entry when its return address is guest code (a
 * POSIX wrapper calling the same functions inside keeps the game's site). */
#define NOTE_SITE() do { if (mreport_on()) note_site((uintptr_t)__builtin_return_address(0)); } while (0)
static void note_site(uintptr_t ret) {
    const uintptr_t base = runtime_guest_image_base();
    if (base && ret - base < 0x20000000) tl_site = (uint32_t)(ret - base);
}
static uint64_t report_now(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
static pthread_mutex_t report_registry_lock = PTHREAD_MUTEX_INITIALIZER;
static MutexReport **report_registry; static size_t report_count, report_capacity;
static MutexReport *report_of(GuestMutex *m) {
    if (m->report) return m->report;
    MutexReport *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->mutex = m;
    memcpy(r->name, m->name, sizeof(r->name));
    pthread_mutex_lock(&report_registry_lock);
    if (report_count == report_capacity) {
        const size_t n = report_capacity ? report_capacity * 2 : 256;
        MutexReport **grown = realloc(report_registry, n * sizeof(*grown));
        if (grown) { report_registry = grown; report_capacity = n; }
    }
    if (report_count < report_capacity) report_registry[report_count++] = r;
    pthread_mutex_unlock(&report_registry_lock);
    m->report = r;
    return r;
}
static void site_add(SiteStat *sites, uint32_t site, uint64_t ns) {
    int slot = -1, least = 0;
    for (int i = 0; i < SITES; ++i) {
        if (sites[i].count && sites[i].site == site) { slot = i; break; }
        if (sites[i].ns < sites[least].ns) least = i;
    }
    if (slot < 0) { slot = least; sites[slot] = (SiteStat){site, 0, 0, 0}; }
    ++sites[slot].count; sites[slot].ns += ns;
    if (ns > sites[slot].max_ns) sites[slot].max_ns = ns;
}
static void report_print_sites(const char *what, SiteStat *sites, double secs) {
    SiteStat sorted[SITES]; memcpy(sorted, sites, sizeof(sorted));
    for (int i = 0; i < SITES; ++i) for (int j = i + 1; j < SITES; ++j)
        if (sorted[j].ns > sorted[i].ns) { SiteStat t = sorted[i]; sorted[i] = sorted[j]; sorted[j] = t; }
    for (int i = 0; i < 3 && sorted[i].count; ++i)
        printf("      %s at +0x%x: %.0f/s, %.1f us avg, %.0f us max, %.2f ms/s\n", what, sorted[i].site,
               sorted[i].count / secs, sorted[i].ns / 1e3 / sorted[i].count, sorted[i].max_ns / 1e3,
               sorted[i].ns / 1e6 / secs);
}
static void report_maybe_print(uint64_t now) {
    static uint64_t window;
    uint64_t start = __atomic_load_n(&window, __ATOMIC_RELAXED);
    if (!start) { __atomic_compare_exchange_n(&window, &start, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED); return; }
    if (now - start < 10000000000ull) return;
    if (!__atomic_compare_exchange_n(&window, &start, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    const double secs = (now - start) / 1e9;
    pthread_mutex_lock(&report_registry_lock);
    MutexReport *top[12] = {0};
    for (size_t i = 0; i < report_count; ++i) {
        MutexReport *r = report_registry[i];
        for (int k = 0; k < 12; ++k) {
            if (!top[k] || r->wait_ns + r->hold_ns / 64 > top[k]->wait_ns + top[k]->hold_ns / 64) {
                memmove(&top[k + 1], &top[k], (11 - k) * sizeof(top[0]));
                top[k] = r; break;
            }
        }
    }
    printf("Mutex report over %.1f s (%zu mutexes): the most waited on\n", secs, report_count);
    for (int k = 0; k < 12 && top[k] && (top[k]->locks || top[k]->holds); ++k) {
        MutexReport *r = top[k];
        printf("  mutex %p '%s': %.0f locks/s, %.1f%% contended, wait %.2f ms/s (max %.0f us); "
               "held %.2f ms/s, %.1f us avg, %.0f us max, %.0f/s over 50 us\n",
               (void *)r->mutex, r->name, r->locks / secs,
               r->locks ? 100.0 * r->contended / r->locks : 0.0, r->wait_ns / 1e6 / secs, r->wait_max / 1e3,
               r->hold_ns / 1e6 / secs, r->holds ? r->hold_ns / 1e3 / r->holds : 0.0, r->hold_max / 1e3,
               r->long_holds / secs);
        report_print_sites("held by", r->holders, secs);
        report_print_sites("waited on", r->waiters, secs);
        hist_print("waits", r->wait_hist);
        hist_print("holds", r->hold_hist);
    }
    for (size_t i = 0; i < report_count; ++i) {
        MutexReport *r = report_registry[i];
        r->locks = r->contended = r->wait_ns = r->wait_max = 0;
        r->holds = r->hold_ns = r->hold_max = r->long_holds = 0;
        memset(r->holders, 0, sizeof(r->holders)); memset(r->waiters, 0, sizeof(r->waiters));
        memset(r->wait_hist, 0, sizeof(r->wait_hist)); memset(r->hold_hist, 0, sizeof(r->hold_hist));
    }
    pthread_mutex_unlock(&report_registry_lock);
    fflush(stdout);
}
/* After the lock is ours (waited_ns: 0 when it was free). */
static void report_acquired(GuestMutex *m, uint64_t waited_ns) {
    MutexReport *r = report_of(m);
    if (!r) return;
    ++r->locks;
    if (waited_ns) {
        ++r->contended; r->wait_ns += waited_ns;
        if (waited_ns > r->wait_max) r->wait_max = waited_ns;
        site_add(r->waiters, tl_site, waited_ns);
        hist_add(r->wait_hist, waited_ns);
    }
    if (r->depth++ == 0) { r->acquired_ns = report_now(); r->holder_site = tl_site; }
}
/* Before the lock is released (an unlock, or a condition wait giving it up). */
static void report_releasing(GuestMutex *m) {
    MutexReport *r = m->report;
    if (!r || !r->depth || --r->depth) return;
    const uint64_t now = report_now(), held = now - r->acquired_ns;
    ++r->holds; r->hold_ns += held;
    if (held > r->hold_max) r->hold_max = held;
    if (held > 50000) ++r->long_holds;
    site_add(r->holders, r->holder_site, held);
    hist_add(r->hold_hist, held);
    report_maybe_print(now);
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
/* bbport: the guest's mutexes and condition variables can be the port's own futex locks on Linux
 * and Android (BB_GUEST_LOCK=own; default and off Linux: the host's pthread ones). A
 * held lock is first waited on in place: on ARM in WFE, the core idle until the lock's cache line
 * is written (the release wakes it at once), elsewhere with pause; only after BB_LOCK_SPIN_US
 * (default 50 on ARM, 10 elsewhere) does the thread sleep on the futex. U2's job system lock
 * (jobSysLock, ~272,000 locks/s, held 0.2 us, waits mostly under 5 us) cost ~79,500 futex sleeps
 * and wake-ups a second on the job workers with host mutexes, which sleep at once. An unlock or
 * a signal makes a system call only when a thread is actually asleep. Semantics as the host
 * types: error-checking (EDEADLK on relock, EPERM on a foreign unlock), recursive, normal.
 * Off by default (BB_GUEST_LOCK=own turns it on): on the S25 Ultra at a 60 FPS cap in U2 it cut
 * the lock waits ~65% with a 10-50 us wait in place, but the 1% lows fell (43.5 -> ~39 FPS,
 * a waiting job worker keeping a core a renderer thread needed) and the CPU load rose ~0.1
 * core; without the wait in place it measured as the host's. docs/profiling.md. */
#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <limits.h>
#endif
static int own_locks(void) {
#if defined(__linux__)
    static int on = -1;
    if (on < 0) {
        const char *env = getenv("BB_GUEST_LOCK");
        on = env && !strcmp(env, "own");
        printf("Runtime: guest mutexes and condition variables: %s\n", on ? "own futex locks" : "host pthread");
    }
    return on;
#else
    return 0;
#endif
}
static _Thread_local char thread_token_byte;
static uintptr_t thread_token(void) { return (uintptr_t)&thread_token_byte; }
#if defined(__linux__)
static long futex_call(uint32_t *word, int op, uint32_t value, const struct timespec *abs_realtime) {
    if (op == FUTEX_WAIT_BITSET)
        return syscall(SYS_futex, word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG | (abs_realtime ? FUTEX_CLOCK_REALTIME : 0),
                       value, abs_realtime, NULL, FUTEX_BITSET_MATCH_ANY);
    return syscall(SYS_futex, word, op | FUTEX_PRIVATE_FLAG, value, NULL, NULL, 0);
}
/* 0 woken (or the value changed), ETIMEDOUT at the deadline. */
static int futex_wait_until(uint32_t *word, uint32_t value, const struct timespec *abs_realtime) {
    const long r = futex_call(word, FUTEX_WAIT_BITSET, value, abs_realtime);
    return r < 0 && errno == ETIMEDOUT ? ETIMEDOUT : 0;
}
static void futex_wake(uint32_t *word, int count) { futex_call(word, FUTEX_WAKE, (uint32_t)count, NULL); }
#endif
static unsigned lock_spin_ns(void) {
    static int ns = -1;
    if (ns < 0) {
        const char *env = getenv("BB_LOCK_SPIN_US");
#if defined(__aarch64__)
        long us = env ? strtol(env, NULL, 10) : 50;
#else
        long us = env ? strtol(env, NULL, 10) : 10;
#endif
        ns = us > 0 && sysconf(_SC_NPROCESSORS_ONLN) > 1 ? (int)(us < 1000 ? us : 1000) * 1000 : 0;
    }
    return (unsigned)ns;
}
static uint64_t lock_clock_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
/* One step of waiting while *word is not 0 (a held lock): WFE on ARM (woken by any write to the
 * line, an interrupt or the timer event stream), pauses elsewhere. */
static inline void wait_while_held(uint32_t *word) {
#if defined(__aarch64__)
    uint32_t v;
    __asm__ __volatile__("ldaxr %w0, [%1]" : "=r"(v) : "r"(word) : "memory");
    if (v) __asm__ __volatile__("wfe" ::: "memory");
#else
    (void)word;
    for (int i = 0; i < 32; ++i) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
#endif
}
static int own_try_acquire(GuestMutex *m) {
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(&m->state, &expected, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void own_set_owner(GuestMutex *m) {
    __atomic_store_n(&m->owner, thread_token(), __ATOMIC_RELAXED);
    m->count = 1;
}
/* how: 0 free at once, 1 got while waiting in place, 2 after sleeping. Returns 0, EDEADLK, or
 * ETIMEDOUT (abs_realtime given). */
static int own_lock(GuestMutex *m, const struct timespec *abs_realtime, int *how) {
#if defined(__linux__)
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == thread_token()) {
        if (m->type == 2) { ++m->count; if (how) *how = 0; return 0; }
        if (m->type != 3) return EDEADLK;
    }
    if (own_try_acquire(m)) { own_set_owner(m); if (how) *how = 0; return 0; }
    const unsigned budget = lock_spin_ns();
    if (budget) {
        const uint64_t end = lock_clock_ns() + budget;
        for (unsigned n = 1;; ++n) {
            wait_while_held(&m->state);
            if (!__atomic_load_n(&m->state, __ATOMIC_RELAXED) && own_try_acquire(m)) {
                own_set_owner(m); if (how) *how = 1; return 0;
            }
#if defined(__aarch64__)
            if (lock_clock_ns() >= end) break;
#else
            if (!(n & 15) && lock_clock_ns() >= end) break;
#endif
        }
    }
    /* Sleep: mark the lock contended (2) so the release wakes a sleeper; taken while marked. */
    uint32_t c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    while (c) {
        if (futex_wait_until(&m->state, 2, abs_realtime) == ETIMEDOUT) {
            c = 0;
            if (__atomic_compare_exchange_n(&m->state, &c, 2, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
            return ETIMEDOUT;
        }
        c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    }
    own_set_owner(m); if (how) *how = 2; return 0;
#else
    (void)m; (void)abs_realtime; (void)how; return EINVAL;
#endif
}
static int own_trylock(GuestMutex *m) {
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == thread_token() && m->type == 2) { ++m->count; return 0; }
    if (own_try_acquire(m)) { own_set_owner(m); return 0; }
    return EBUSY;
}
/* full: release whatever the recursive depth (a condition wait). */
static int own_unlock(GuestMutex *m, int full) {
#if defined(__linux__)
    const int mine = __atomic_load_n(&m->owner, __ATOMIC_RELAXED) == thread_token();
    if (m->type != 3 && !mine) return EPERM;
    if (!__atomic_load_n(&m->state, __ATOMIC_RELAXED)) return EPERM;
    if (m->type == 2 && !full && --m->count) return 0;
    m->count = 0;
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&m->state, 0, __ATOMIC_RELEASE) == 2) futex_wake(&m->state, 1);
    return 0;
#else
    (void)m; (void)full; return EINVAL;
#endif
}
/* The layer the guest functions below use: the own lock, or the host's. */
static int gm_trylock(GuestMutex *m) { return own_locks() ? own_trylock(m) : pthread_mutex_trylock(&m->native); }
static int gm_lock(GuestMutex *m, int *how) {
    if (own_locks()) return own_lock(m, NULL, how);
    if (how) *how = 2;
    return pthread_mutex_lock(&m->native);
}
static int gm_timedlock(GuestMutex *m, const struct timespec *abs_realtime) {
    return own_locks() ? own_lock(m, abs_realtime, NULL) : pthread_mutex_timedlock(&m->native, abs_realtime);
}
static int gm_unlock(GuestMutex *m) { return own_locks() ? own_unlock(m, 0) : pthread_mutex_unlock(&m->native); }

static ABI int32_t mutex_init(GuestMutex **out, GuestAttr **attr, const char *name) {
    if (!out || (attr && !*attr)) return orbis_error(EINVAL);
    int type = attr ? (*attr)->type : 1;
    if (type < 1 || type > 4) return orbis_error(EINVAL);
    GuestMutex *mutex = calloc(1, sizeof(*mutex));
    if (!mutex) return orbis_error(ENOMEM);
    if (name) snprintf(mutex->name, sizeof(mutex->name), "%s", name);
    mutex->type = type;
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
    NOTE_SITE();
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    GuestMutex *m = *mutex;
    if (mreport_on()) {
        int r = gm_trylock(m);
        uint64_t waited = 0;
        if (r == EBUSY) {
            const uint64_t start = report_now();
            r = own_locks() ? EBUSY : spin_for_mutex(&m->native);
            if (r == EBUSY) r = gm_lock(m, NULL);
            waited = report_now() - start;
            if (!waited) waited = 1;
        }
        if (!r) report_acquired(m, waited);
        e = orbis_error(r);
        if (!e) count_event(Locks);
        return e;
    }
    if (bbp_detail) {
        /* Profiling (docs/profiling.md): a free mutex is a fast lock; a held one is timed until
         * it is ours (mutex_spun: got without sleeping). trylock then lock gives the same results
         * as lock for every mutex type. */
        BBP_ADD(mutex_locks, 1);
        int r = gm_trylock(m);
        if (r == 0) {
            BBP_ADD(mutex_fast, 1);
        } else if (r == EBUSY) {
            const uint64_t start = bbp_now();
            int how = 2;
            r = own_locks() ? EBUSY : spin_for_mutex(&m->native);
            if (r == 0) how = 1;
            else if (r == EBUSY) r = gm_lock(m, &how);
            if (r == 0 && how < 2) BBP_ADD(mutex_spun, 1);
            BBP_ADD(mutex_slow, 1);
            BBP_ADD(mutex_wait_ns, bbp_now() - start);
        }
        e = orbis_error(r);
        if (!e) count_event(Locks);
        return e;
    }
    int r;
    if (own_locks()) {
        r = own_lock(m, NULL, NULL);
    } else {
        r = mutex_spin_ns() ? pthread_mutex_trylock(&m->native) : EBUSY;
        if (r == EBUSY) {
            r = spin_for_mutex(&m->native);
            if (r == EBUSY) r = pthread_mutex_lock(&m->native);
        }
    }
    e = orbis_error(r);
    if (!e) count_event(Locks);
    return e;
}
static ABI int32_t mutex_trylock(GuestMutex **mutex) {
    NOTE_SITE();
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    e = orbis_error(gm_trylock(*mutex));
    if (!e) count_event(Locks);
    if (!e && mreport_on()) report_acquired(*mutex, 0);
    return e;
}
static ABI int32_t mutex_unlock(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return orbis_error(EPERM);
    if (mreport_on()) report_releasing(*mutex);
    int32_t e = orbis_error(gm_unlock(*mutex));
    if (!e) count_event(Unlocks);
    return e;
}
static ABI int32_t mutex_destroy(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return 0;
    int e = own_locks() ? (__atomic_load_n(&(*mutex)->state, __ATOMIC_RELAXED) ? EBUSY : 0)
                        : pthread_mutex_destroy(&(*mutex)->native);
    if (!e && own_locks()) pthread_mutex_destroy(&(*mutex)->native);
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
    NOTE_SITE();
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    e = timed_error(gm_timedlock(*mutex, &end));
    if (!e) count_event(Locks);
    if (!e && mreport_on()) report_acquired(*mutex, 0);
    return e;
}
/* Condition variables: opaque handles over host pthread_cond (CLOCK_REALTIME,
 * like FreeBSD's default), sharing the host mutex behind GuestMutex. */
typedef struct {
    pthread_cond_t native; /* BB_GUEST_LOCK=pthread */
    uint32_t seq;          /* own: bumped by each signal and broadcast (the futex word) */
    uint32_t waiters;      /* threads waiting (a signal makes a system call only then) */
} GuestCond;
/* A wait on the own condition variable: the sequence is read before the mutex is released, so a
 * signal between the release and the futex wait changes it and the wait returns at once. Spurious
 * wake-ups are allowed (as POSIX); the mutex is taken again marked contended. ETIMEDOUT or 0. */
static int own_cond_wait(GuestCond *c, GuestMutex *m, const struct timespec *abs_realtime) {
#if defined(__linux__)
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != thread_token() && m->type != 3) return EPERM;
    const uint32_t depth = m->count;
    __atomic_fetch_add(&c->waiters, 1, __ATOMIC_SEQ_CST);
    const uint32_t seq = __atomic_load_n(&c->seq, __ATOMIC_SEQ_CST);
    own_unlock(m, 1);
    const int r = futex_wait_until(&c->seq, seq, abs_realtime);
    __atomic_fetch_sub(&c->waiters, 1, __ATOMIC_RELAXED);
    uint32_t s = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    while (s) { futex_wait_until(&m->state, 2, NULL); s = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE); }
    own_set_owner(m);
    m->count = depth ? depth : 1;
    return r;
#else
    (void)c; (void)m; (void)abs_realtime; return EINVAL;
#endif
}
static int own_cond_wake(GuestCond *c, int all) {
#if defined(__linux__)
    __atomic_fetch_add(&c->seq, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&c->waiters, __ATOMIC_SEQ_CST)) futex_wake(&c->seq, all ? INT_MAX : 1);
    return 0;
#else
    (void)c; (void)all; return EINVAL;
#endif
}
/* bionic's pthread_cond_signal and broadcast make a futex system call even with nobody waiting
 * (U3 museum: about 1.5% of the CPU samples from broadcasts alone). Host waits are counted, so
 * that call is left out when there is no waiter. The count is raised while the mutex is held: a
 * signaller that changed the condition under the mutex sees it. BB_COND_SKIP=0 turns it off. */
static int cond_skip(void) {
    static int on = -1;
    if (on < 0) { const char *env = getenv("BB_COND_SKIP"); on = !env || strcmp(env, "0"); }
    return on;
}
static int gc_wait(GuestCond *c, GuestMutex *m) {
    if (own_locks()) return own_cond_wait(c, m, NULL);
    __atomic_fetch_add(&c->waiters, 1, __ATOMIC_SEQ_CST);
    const int r = pthread_cond_wait(&c->native, &m->native);
    __atomic_fetch_sub(&c->waiters, 1, __ATOMIC_RELEASE); /* the last access to c */
    return r;
}
static int gc_timedwait(GuestCond *c, GuestMutex *m, const struct timespec *abs_realtime) {
    if (own_locks()) return own_cond_wait(c, m, abs_realtime);
    __atomic_fetch_add(&c->waiters, 1, __ATOMIC_SEQ_CST);
    const int r = pthread_cond_timedwait(&c->native, &m->native, abs_realtime);
    __atomic_fetch_sub(&c->waiters, 1, __ATOMIC_RELEASE);
    return r;
}
static int gc_wake(GuestCond *c, int all) {
    if (own_locks()) return own_cond_wake(c, all);
    static uint64_t calls, skipped;
    const int skip = cond_skip() && !__atomic_load_n(&c->waiters, __ATOMIC_SEQ_CST);
    if (skip) __atomic_fetch_add(&skipped, 1, __ATOMIC_RELAXED);
    const uint64_t n = __atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED);
    if (!(n & 0x3ffff))
        printf("Runtime: condition wakes %llu, %llu with nobody waiting (no system call)\n",
               (unsigned long long)n, (unsigned long long)__atomic_load_n(&skipped, __ATOMIC_RELAXED));
    if (skip) return 0;
    return all ? pthread_cond_broadcast(&c->native) : pthread_cond_signal(&c->native);
}

static ABI int32_t cond_init(GuestCond **out, void **attr, const char *name) {
    (void)attr; (void)name;
    if (!out) return orbis_error(EINVAL);
    GuestCond *c = calloc(1, sizeof(*c));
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
    int e = own_locks() ? (__atomic_load_n(&(*cond)->waiters, __ATOMIC_RELAXED) ? EBUSY : 0) : 0;
    if (!e) e = pthread_cond_destroy(&(*cond)->native);
    if (!e) {
        /* A woken waiter may still be on its way out of gc_wait (POSIX allows the destroy then):
         * the structure is left allocated rather than freed under it. */
        if (!__atomic_load_n(&(*cond)->waiters, __ATOMIC_ACQUIRE)) free(*cond);
        *cond = NULL;
    }
    return orbis_error(e);
}
static ABI int32_t cond_wait(GuestCond **cond, GuestMutex **mutex) {
    NOTE_SITE();
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3) return orbis_error(EINVAL);
    count_event(Waits);
    if (mreport_on()) {
        report_releasing(*mutex);
        const int r = gc_wait(*cond, *mutex);
        report_acquired(*mutex, 0);
        return orbis_error(r);
    }
    if (bbp_detail) {
        const uint64_t start = bbp_now();
        const int r = gc_wait(*cond, *mutex);
        BBP_ADD(cond_waits, 1);
        BBP_ADD(cond_wait_ns, bbp_now() - start);
        return orbis_error(r);
    }
    return orbis_error(gc_wait(*cond, *mutex));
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
    if (mreport_on()) {
        report_releasing(*mutex);
        const int r = gc_timedwait(*cond, *mutex, end);
        report_acquired(*mutex, 0);
        return timed_error(r);
    }
    if (bbp_detail && !cond_stats_on()) {
        const uint64_t start = bbp_now();
        const int r = gc_timedwait(*cond, *mutex, end);
        BBP_ADD(cond_waits, 1);
        BBP_ADD(cond_wait_ns, bbp_now() - start);
        return timed_error(r);
    }
    if (!cond_stats_on()) return timed_error(gc_timedwait(*cond, *mutex, end));
    struct timespec a, b, real;
    clock_gettime(CLOCK_MONOTONIC, &a);
    clock_gettime(CLOCK_REALTIME, &real);
    const int r = gc_timedwait(*cond, *mutex, end);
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
    NOTE_SITE();
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    return cond_wait_until(cond, mutex, &end);
}
static ABI int32_t cond_signal(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    count_event(Wakeups); BBP_ADD(cond_wakeups, 1); return orbis_error(gc_wake(*cond, 0));
}
static ABI int32_t cond_broadcast(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    count_event(Wakeups); BBP_ADD(cond_wakeups, 1); return orbis_error(gc_wake(*cond, 1));
}
/* PS4 struct timespec is {int64 sec, int64 nsec}, identical to Linux x86-64. */
typedef struct { int64_t sec, nsec; } GuestTimespec;
static ABI int32_t cond_abs_timedwait(GuestCond **cond, GuestMutex **mutex, const GuestTimespec *abs) {
    NOTE_SITE();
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
static ABI int32_t posix_mutex_lock(GuestMutex **m) { NOTE_SITE(); return posix_result(mutex_lock(m)); }
static ABI int32_t posix_mutex_trylock(GuestMutex **m) { NOTE_SITE(); return posix_result(mutex_trylock(m)); }
static ABI int32_t posix_mutex_unlock(GuestMutex **m) { return posix_result(mutex_unlock(m)); }
static ABI int32_t posix_condattr_init(void **a) { return posix_result(condattr_init(a)); }
static ABI int32_t posix_condattr_destroy(void **a) { return posix_result(condattr_destroy(a)); }
static ABI int32_t posix_cond_init(GuestCond **c, void **a) { return posix_result(cond_init(c, a, NULL)); }
static ABI int32_t posix_cond_destroy(GuestCond **c) { return posix_result(cond_destroy(c)); }
static ABI int32_t posix_cond_wait(GuestCond **c, GuestMutex **m) { NOTE_SITE(); return posix_result(cond_wait(c, m)); }
static ABI int32_t posix_cond_timedwait(GuestCond **c, GuestMutex **m, const GuestTimespec *t) { NOTE_SITE(); return posix_result(cond_abs_timedwait(c, m, t)); }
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
