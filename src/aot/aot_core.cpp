// SPDX-License-Identifier: GPL-2.0-or-later
// AOT core: runs guest code from an ahead-of-time compiled unit library (bb-recomp, docs/AOT_DESIGN.md). The dispatcher,
// unwinding, resume and granular entries and the image check are adapted from the Bloodborne Android runtime
// (cpu/guest_cpu_aot.cpp, https://github.com/ducvd89/Bloodborne-Android, GPL-2.0-or-later; modified for the Uncharted
// port: the port's host functions and fibers, the register-call bodies and the inline dispatch cache of the compiler's
// patch 0002, a fallback CPU hook instead of strict-only operation). Plan: docs/AOT_RUNTIME_PLAN.md.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "aot_core.h"
#include "aot_state.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <type_traits>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <pthread.h>
#include <setjmp.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#include <thread>
#include <vector>
#if defined(__x86_64__)
#include <immintrin.h>
#endif

extern "C" uint64_t runtime_fiber_stack_bounds(uint64_t* bottom);

#define BBR_EXPORT extern "C" __attribute__((visibility("default"), used))

namespace {
using namespace bbaot;
using UnitFn = void (*)(GuestState*);
struct UnitEntry { uint64_t vaddr; UnitFn fn; };
struct GranRec { uint32_t start, end, first, count; };
constexpr uint32_t kAbiVersion = 2;
constexpr uint64_t kSentinel = 0x7000deadb000ull;  // return address of an outermost call: never code
constexpr uint64_t kHostRet = 0x7000deadc000ull;   // guest_context_get's rip inside a host call: "return from it"
constexpr size_t kDefaultStack = 4u << 20;          // guest stack of a host thread nobody gave one

struct Thread {
    GuestState s;
    unsigned depth = 0;          // nested aot_call
    uint64_t stack_top = 0;      // guest_set_stack
    // Emulated fiber switches replace the guest context, invalidating these bounds.
    uint64_t fiber_bottom = 0, fiber_top = 0;
    bool fiber_bounds_valid = false;
    void* own_stack = nullptr;   // a default stack this thread got
    // the host call in progress (guest_context_get/set): the state as it resumes, and whether it was replaced
    int in_host = 0;
    int replaced = 0;
    uint64_t replaced_rip = 0;
    unsigned unwound_depth = 0;
    // The innermost dispatcher loop (RunUntil): a host call that switched the guest state (a fiber switch) jumps back to it,
    // so no compiled frame of the old state can continue with the new one.
    jmp_buf* loop = nullptr;
    // BB_AOT_HOST_TRACE=1: the thread's last host calls (target, return address, arguments, result), printed on a stop
    struct HostRec { uint64_t target, ret, a[6], result; };
    HostRec ring[512] {};
    unsigned ring_n = 0;
    uint64_t host_calls = 0, dispatches = 0, resumes = 0;
    uint32_t edge_rng = 0;
};
// Every compiled unit receives the state embedded in its owning Thread.
// Recover it directly on runtime helper calls to avoid Android dynamic TLS.
static_assert(std::is_standard_layout_v<Thread> && offsetof(Thread, s) == 0);
inline Thread* ThreadFromState(GuestState* state) {
    return reinterpret_cast<Thread*>(state);
}
thread_local Thread* t_self;
// BB_AOT_HOST_DUMP=<dir>: every 10 s each thread's recent host calls (its BB_AOT_HOST_TRACE ring) to <dir>/<tid>.txt
std::mutex g_threads_lock;
std::vector<std::pair<Thread*, std::string>> g_threads;

struct Engine {
    bool on = false;
    void* so = nullptr;
    const UnitEntry* units = nullptr;
    void* const* bodies = nullptr;          // bbr_units_c (register calls)
    uint64_t count = 0;
    // Immutable after loading: an exact guest offset -> unit index table.
    struct LookupSlot { uint64_t offset; const UnitEntry* unit; };
    std::vector<LookupSlot> lookup;
    unsigned lookup_shift = 0;
    const uint64_t* ends = nullptr;
    const uint64_t* ehashes = nullptr;
    const uint8_t* extra = nullptr;
    uint8_t* dirty_flags = nullptr;         // bbr_dirty (the library's, the units test it)
    struct { uint64_t target; void* fn; }* cache = nullptr;  // bbr_dispatch_cache
    uint64_t cache_mask = 4095; // legacy compiler libraries
    const GranRec* funcs = nullptr;
    uint64_t nfuncs = 0;
    const uint8_t* granular = nullptr;
    bool resume_entries = false;
    uint64_t base = 0, size = 0, text_end = 0;
    struct HostUnit { uintptr_t pc; uint64_t guest; };
    std::vector<HostUnit> host_units;
    AotHooks hooks {};
    std::mutex misses_lock;
    FILE* misses = nullptr;
    std::mutex edge_lock;
    FILE* edges = nullptr;
    std::atomic<uint64_t> dirty_units {0}, fallbacks {0}, unwound_runs {0};
} E;

[[noreturn]] void Fatal(const char* what, uint64_t a = 0, uint64_t b = 0) {
    std::fprintf(stderr, "STOP: AOT: %s (%#" PRIx64 ", %#" PRIx64 ")\n", what, a, b);
    std::fflush(nullptr);
    _exit(31);
}

Thread* Current() {
    if (__builtin_expect(t_self != nullptr, 1)) return t_self;
    auto* t = new Thread();
    ResetGuestState(t->s);
    t_self = t;
    {
        char name[17] = {0};
        pthread_getname_np(pthread_self(), name, sizeof(name));
        std::lock_guard<std::mutex> guard(g_threads_lock);
        g_threads.push_back({t, std::string(name) + "-" + std::to_string((long)syscall(SYS_gettid))});
    }
    return t;
}

// Multiplicative hashing takes high bits, including for aligned guest entry points.
inline size_t LookupBucket(uint64_t offset) {
    return (offset * UINT64_C(0x9e3779b97f4a7c15)) >> E.lookup_shift;
}

void BuildLookup() {
    const size_t capacity = std::bit_ceil(std::max<size_t>(2, E.count * 2));
    E.lookup.assign(capacity, {});
    E.lookup_shift = 64 - std::countr_zero(capacity);
    for (uint64_t i = 0; i < E.count; ++i) {
        const UnitEntry* unit = E.units + i;
        size_t slot = LookupBucket(unit->vaddr);
        while (E.lookup[slot].unit) slot = (slot + 1) & (capacity - 1);
        E.lookup[slot] = {unit->vaddr, unit};
    }
}

// Exact entry lookup, including unaligned and thunk entry points. A missing
// address is still handled by the dispatcher, including resume and host calls.
inline const UnitEntry* Find(uint64_t offset) {
    const auto* table = E.lookup.data();
    const size_t mask = E.lookup.size() - 1;
    size_t slot = LookupBucket(offset);
    while (table[slot].unit) {
        if (table[slot].offset == offset) return table[slot].unit;
        slot = (slot + 1) & mask;
    }
    return nullptr;
}
inline UnitFn Lookup(uint64_t offset) {
    const UnitEntry* u = Find(offset);
    return u ? u->fn : nullptr;
}

// The function (bbr_funcs[]) holding `offset`.
const GranRec* FuncAt(uint64_t offset) {
    if (!E.funcs) return nullptr;
    const GranRec* end = E.funcs + E.nfuncs;
    const GranRec* f = std::upper_bound(E.funcs, end, offset, [](uint64_t v, const GranRec& r) { return v < r.start; });
    if (f == E.funcs) return nullptr;
    --f;
    return offset < f->end ? f : nullptr;
}

bool CheckFunctionTable() {
    if (!E.funcs || !E.nfuncs || E.nfuncs > E.count) return false;
    for (uint64_t i = 1; i < E.count; ++i)
        if (E.units[i - 1].vaddr >= E.units[i].vaddr) return false;
    const UnitEntry* end = E.units + E.count;
    for (uint64_t i = 0; i < E.nfuncs; ++i) {
        const GranRec& f = E.funcs[i];
        if (f.start >= f.end || (i && E.funcs[i - 1].start >= f.start)) return false;
        auto lower = [&](uint64_t addr) {
            return std::lower_bound(E.units, end, addr,
                [](const UnitEntry& unit, uint64_t v) { return unit.vaddr < v; });
        };
        if (uint64_t(lower(f.start) - E.units) != f.first ||
            uint64_t(lower(f.end) - E.units) != uint64_t(f.first) + f.count)
            return false;
    }
    return true;
}

// An address inside a function (a call's return address after a stack switch, an instruction boundary of a granular
// function): each unit of the function is entered with the resume flag; the one whose switch has the address runs.
bool EnterInside(GuestState* s, uint64_t target, Thread* t) {
    const uint64_t offset = target - E.base;
    const GranRec* f = FuncAt(offset);
    if (!f) return false;
    const bool granular = E.granular && E.granular[f - E.funcs];
    if (!E.resume_entries && !granular) return false;
    for (uint32_t u = f->first; u < f->first + f->count && u < E.count; ++u) {
        s->rip = target;
        s->_pad1 = 1;
        E.units[u].fn(s);
        if (s->_pad1 == 0) { ++t->resumes; return true; }  // the unit took it and ran from there
    }
    s->_pad1 = 0;
    s->rip = target;
    return false;
}

ssize_t ReadGuest(void* dest, uint64_t address, size_t size);

void NoteMiss(const char* kind, uint64_t target, const GuestState* s) {
    std::lock_guard<std::mutex> guard(E.misses_lock);
    if (!E.misses) {
        const char* path = std::getenv("BB_AOT_MISS_LOG");
        E.misses = std::fopen(path && *path ? path : "aot-misses.log", "a");
    }
    uint64_t ret = 0;
    if (s->gregs[RSP]) ReadGuest(&ret, s->gregs[RSP], sizeof(ret));
    const uint64_t off = target - E.base;
    char line[256];
    const int n = std::snprintf(line, sizeof(line), "miss +%#" PRIx64 " kind=%s abs=%#" PRIx64 " ret=+%#" PRIx64 "\n",
                                off, kind, target, ret - E.base);
    if (E.misses && n > 0) { std::fwrite(line, 1, (size_t)n, E.misses); std::fflush(E.misses); }
    std::fputs(line, stderr);
}

void HostCall(GuestState* s, uint64_t target, Thread* t, const void* host = nullptr);

// Code with no unit: the fallback CPU, else the game stops (strict: the misses log lists what the next build needs).
void Miss(GuestState* s, uint64_t target, bool call, const char* kind) {
    if (E.hooks.fallback && E.hooks.fallback(s, target, call ? 1 : 0)) { E.fallbacks.fetch_add(1, std::memory_order_relaxed); return; }
    NoteMiss(kind, target, s);
    Fatal("guest code with no native unit and no fallback CPU (aot-misses.log: rebuild with --extra-entries)", target, target - E.base);
}

// Runs the code at `target` (s->rip set): a unit, a host function, an address inside a function, else a miss.
void Run(GuestState* s, uint64_t target, bool call, Thread* t) {
    const uint64_t offset = target - E.base;
    if (offset < E.size) {
        if (UnitFn fn = Lookup(offset)) { ++t->dispatches; s->rip = target; fn(s); return; }
    }
    if (E.hooks.resolve_host) {
        if (const void* host = E.hooks.resolve_host(target)) { HostCall(s, target, t, host); return; }
    } else if (E.hooks.is_host && E.hooks.is_host(target)) { HostCall(s, target, t); return; }
    if (offset < E.size && EnterInside(s, target, t)) return;
    Miss(s, target, call, offset < E.size ? (call ? "call" : "jump") : "outside");
}

// A host function: the arguments from the guest registers, the result back, and the guest's `ret` (unless the host
// function replaced the state: a fiber switch, guest_context_set).
void HostCall(GuestState* s, uint64_t target, Thread* t, const void* host) {
    const int saved_in = t->in_host, saved_replaced = t->replaced;
    const uint64_t saved_rip = t->replaced_rip;
    t->in_host = 1; t->replaced = 0;
    ++t->host_calls;
    const uint64_t rsp = s->gregs[RSP];
    uint64_t stack[16];
    static constexpr uint64_t empty_stack[16] = {};
    const uint64_t* arguments = empty_stack;
    const unsigned stack_words = std::min(16u, host && E.hooks.stack_words ? E.hooks.stack_words(host) : 16u);
    if (stack_words) {
        // A fiber has its own guest stack, which can be above or below the thread's stack.
        // Bound the argument reads by the active stack rather than the suspended thread's stack.
        const uint64_t from = rsp + 8;
        if (!t->fiber_bounds_valid) {
            t->fiber_top = runtime_fiber_stack_bounds(&t->fiber_bottom);
            t->fiber_bounds_valid = true;
        }
        const uint64_t fiber_top = rsp >= t->fiber_bottom && rsp < t->fiber_top ? t->fiber_top : 0;
        const uint64_t top = fiber_top ? fiber_top : t->stack_top;
        uint64_t n = std::min<unsigned>(stack_words, 16);
        if (top && from < top) n = std::min<uint64_t>(n, (top - from) / 8);
        else if (top) n = 0;
        // Resolved bridges consume only stack_words and load them before invoking the host.
        if (host && E.hooks.stack_words && top && n == stack_words && !(from & 7)) {
            arguments = reinterpret_cast<const uint64_t*>(from);
        } else {
            std::memcpy(stack, reinterpret_cast<const void*>(from), n * 8);
            std::memset(stack + n, 0, (16 - n) * 8);
            arguments = stack;
        }
        static const char* stack_trace = std::getenv("BB_AOT_STACK_TRACE");
        static thread_local unsigned traced = 0;
        if (stack_trace && traced < 8 && E.hooks.host_name) {
            const char* name = E.hooks.host_name(target);
            if (name && !std::strcmp(name, stack_trace)) {
                ++traced;
                std::fprintf(stderr, "AOT stack: %s rsp=%#" PRIx64 " thread_top=%#" PRIx64
                             " fiber_top=%#" PRIx64 " words=%" PRIu64 " args=%#" PRIx64 ",%#" PRIx64 ",%#" PRIx64 ",%#" PRIx64 "\n",
                             name, rsp, t->stack_top, fiber_top, n,
                             n > 0 ? arguments[0] : 0, n > 1 ? arguments[1] : 0,
                             n > 2 ? arguments[2] : 0, n > 3 ? arguments[3] : 0);
            }
        }
    }
    static const bool trace = std::getenv("BB_AOT_HOST_TRACE") != nullptr;
    Thread::HostRec* rec = nullptr;
    if (trace) {
        rec = &t->ring[t->ring_n++ % 512];
        rec->target = target;
        std::memcpy(&rec->ret, reinterpret_cast<const void*>(rsp), 8);
        const unsigned regs[6] = {RDI, RSI, RDX, RCX, R8, R9};
        for (int i = 0; i < 6; ++i) rec->a[i] = s->gregs[regs[i]];
        rec->result = ~0ull;
    }
    const AotHostResult r = host ? E.hooks.call_resolved(host, s->gregs, s->xmm.sse.data, arguments)
                                 : E.hooks.call_host(target, s->gregs, s->xmm.sse.data, arguments);
    if (rec) rec->result = r.rax;
    if (!t->replaced) {
        s->gregs[RAX] = r.rax;
        s->gregs[RDX] = r.rdx;
        s->xmm.sse.data[0][0] = r.xmm0;
        s->xmm.sse.data[1][0] = r.xmm1;
        std::memcpy(&s->rip, reinterpret_cast<const void*>(rsp), sizeof(s->rip));
        s->gregs[RSP] = rsp + 8;
        t->in_host = saved_in; t->replaced = saved_replaced; t->replaced_rip = saved_rip;
        return;
    }
    if (t->replaced_rip == kHostRet) {
        // resumes in another host call's caller (a suspended fiber): that call's ret
        const uint64_t nrsp = s->gregs[RSP];
        std::memcpy(&s->rip, reinterpret_cast<const void*>(nrsp), sizeof(s->rip));
        s->gregs[RSP] = nrsp + 8;
    } else {
        s->rip = t->replaced_rip;  // a fiber's entry
    }
    t->in_host = saved_in; t->replaced = saved_replaced; t->replaced_rip = saved_rip;
    // Another guest state now runs on this thread: drop every compiled frame of the old one (they are plain frames, no
    // destructors) and continue from the dispatcher loop. Without a loop (cannot happen from guest code) return as usual.
    if (t->loop) longjmp(*t->loop, 1);
}

// The dispatcher loop of an outermost or nested aot_call: until the call returns to `stop`.
void RunUntil(GuestState* s, uint64_t stop, Thread* t) {
    jmp_buf here;
    jmp_buf* const outer = t->loop;
    t->loop = &here;
    if (setjmp(here)) t->unwound_depth = 0;  // a fiber switch came back here: the frames above it are gone
    while (s->rip != stop) Run(s, s->rip, false, t);
    t->loop = outer;
}

ssize_t ReadGuest(void* dest, uint64_t address, size_t size) {
    const iovec local {dest, size}, remote {reinterpret_cast<void*>(address), size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
}

uint64_t Fnv(const unsigned char* p, uint64_t n) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < n; ++i) {
        unsigned char b = p[i];
        if (b == 0x65) b = 0x64;  // fs: and gs: hash the same (the compiler's rule)
        h ^= b;
        h *= 1099511628211ull;
    }
    return h;
}
uint64_t UnitEnd(uint64_t i) {
    if (E.ends && E.ends[i] > E.units[i].vaddr) return E.ends[i];
    return i + 1 < E.count ? E.units[i + 1].vaddr : E.text_end;
}
void Dirty(uint64_t i) {
    // the whole function: its case bodies are entered by jumps from its own code
    uint64_t first = i;
    while (first > 0 && E.extra && E.extra[first]) --first;
    for (uint64_t j = first; j < E.count && (j == first || (E.extra && E.extra[j])); ++j)
        if (!E.dirty_flags[j]) { __atomic_store_n(&E.dirty_flags[j], uint8_t(1), __ATOMIC_RELEASE); E.dirty_units.fetch_add(1); }
}

// Validation runs before guest entry, while the linked image and thunk mappings are fixed.
// Readability comes from the process map instead of one process_vm_readv syscall per unit,
// which is unavailable under user-mode QEMU and may be filtered on some Android builds.
struct ReadableRange { uint64_t start, end; };
std::vector<ReadableRange> ReadableMappings() {
    std::vector<ReadableRange> ranges;
    FILE* maps = std::fopen("/proc/self/maps", "r");
    if (!maps) return ranges;
    char line[1024], permissions[5];
    unsigned long long start, end;
    while (std::fgets(line, sizeof(line), maps)) {
        if (std::sscanf(line, "%llx-%llx %4s", &start, &end, permissions) != 3 || permissions[0] != 'r') continue;
        if (!ranges.empty() && ranges.back().end == start) ranges.back().end = end;
        else ranges.push_back({start, end});
    }
    std::fclose(maps);
    return ranges;
}
bool Readable(const std::vector<ReadableRange>& ranges, uint64_t address, size_t size) {
    const auto next = std::upper_bound(ranges.begin(), ranges.end(), address,
                                       [](uint64_t at, const ReadableRange& r) { return at < r.start; });
    if (next == ranges.begin()) return false;
    const auto& r = *(next - 1);
    return address >= r.start && address < r.end && size <= r.end - address;
}

// Every unit's bytes against the live image: a unit built from other bytes (another resolution patch, a patch the
// library was not built with) must not run; it goes to the fallback CPU.
bool CheckImage() {
    if (!E.ehashes || !E.dirty_flags) { std::fprintf(stderr, "AOT: the library has no exact unit hashes or dirty flags\n"); return false; }
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<uint64_t> bad;
    const auto mappings = ReadableMappings();
    if (mappings.empty()) { std::fprintf(stderr, "AOT: unable to read live image mappings\n"); return false; }
    for (uint64_t i = 0; i < E.count; ++i) {
        const uint64_t lo = E.units[i].vaddr, hi = UnitEnd(i);
        if (hi > E.size || lo >= hi || hi - lo > (16ull << 20)) { bad.push_back(i); continue; }
        // The thunk arena is separate from the linked image and may not be mapped on an incompatible run.
        if (lo > UINT64_MAX - E.base || !Readable(mappings, E.base + lo, hi - lo) ||
            Fnv(reinterpret_cast<const unsigned char*>(E.base + lo), hi - lo) != E.ehashes[i]) bad.push_back(i);
    }
    const bool reject = (!E.hooks.fallback && !bad.empty()) || bad.size() * 4 > E.count;
    if (!reject) for (uint64_t i : bad) Dirty(i);
    if (const char* dbg = std::getenv("BB_AOT_DEBUG"))
        for (uint64_t i : bad) {
            std::printf("AOT:   unit +%#" PRIx64 "..+%#" PRIx64 " differs from the image\n", E.units[i].vaddr, UnitEnd(i));
            if (dbg[0] == '/') {  // BB_AOT_DEBUG=<dir>: its live bytes, for a comparison with the compiler's input
                char path[512];
                std::snprintf(path, sizeof(path), "%s/unit-%" PRIx64 ".bin", dbg, E.units[i].vaddr);
                if (FILE* f = std::fopen(path, "wb")) {
                    const uint64_t n = UnitEnd(i) - E.units[i].vaddr;
                    if (n <= (16ull << 20) && E.units[i].vaddr <= UINT64_MAX - E.base &&
                        Readable(mappings, E.base + E.units[i].vaddr, n))
                        std::fwrite(reinterpret_cast<const void*>(E.base + E.units[i].vaddr), 1, n, f);
                    std::fclose(f);
                }
            }
        }
    if (reject) {
        std::fprintf(stderr, "AOT: %zu of %" PRIu64 " units differ from the live image; rejecting incompatible library\n", bad.size(), E.count);
        return false;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("AOT: image checked in %.0f ms: %" PRIu64 " units, %zu differ, %" PRIu64 " units (with their functions) on the fallback\n",
                ms, E.count, bad.size(), E.dirty_units.load());
    return true;
}

template <typename T> T Sym(const char* name) { return reinterpret_cast<T>(dlsym(E.so, name)); }
}  // namespace

void DumpThreads();
// ====================================================================================================== C interface ====
extern "C" int aot_load(const char* path, uintptr_t image_base, uint64_t image_size, const AotHooks* hooks) {
    E.so = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!E.so) { std::fprintf(stderr, "AOT: cannot load %s: %s\n", path, dlerror()); return -1; }
    const auto* abi = Sym<const uint32_t*>("bbr_abi_version");
    const auto* count = Sym<const uint64_t*>("bbr_unit_count");
    const auto* flags = Sym<const uint64_t*>("bbr_abi_flags");
    const auto* text_end = Sym<const uint64_t*>("bbr_text_end");
    auto* base = Sym<uint64_t*>("bbr_image_base");
    E.units = Sym<const UnitEntry*>("bbr_units");
    if (!abi || !count || !flags || !text_end || !base || !E.units) { std::fprintf(stderr, "AOT: %s is not a unit library\n", path); return -1; }
    if (*abi != kAbiVersion) { std::fprintf(stderr, "AOT: %s: ABI version %u, this runtime runs %u\n", path, *abi, kAbiVersion); return -1; }
    const uint64_t known = 1 | 2 | 16 | 32 | 64;  // resume entries, dirty check, granular entries, dispatch cache, register calls
    if (*flags & ~known) { std::fprintf(stderr, "AOT: %s: unknown ABI flags %#" PRIx64 "\n", path, *flags & ~known); return -1; }
    if (!(*flags & 2)) { std::fprintf(stderr, "AOT: %s was built without the dirty check (--no-dirty-check): refused\n", path); return -1; }
    if (!*count) { std::fprintf(stderr, "AOT: %s has no compiled units\n", path); return -1; }
    E.count = *count;
    E.text_end = *text_end;
    E.ends = Sym<const uint64_t*>("bbr_unit_end");
    E.ehashes = Sym<const uint64_t*>("bbr_unit_ehash");
    E.extra = Sym<const uint8_t*>("bbr_unit_extra");
    E.dirty_flags = Sym<uint8_t*>("bbr_dirty");
    E.resume_entries = *flags & 1;
    if (*flags & 64) E.bodies = Sym<void* const*>("bbr_units_c");
    if (*flags & 32) {
        E.cache = reinterpret_cast<decltype(E.cache)>(dlsym(E.so, "bbr_dispatch_cache"));
        if (const auto* entries = Sym<const uint64_t*>("bbr_dispatch_cache_count")) {
            if (*entries < 4096 || *entries > 65536 || !std::has_single_bit(*entries)) {
                std::fprintf(stderr, "AOT: invalid dispatch cache size\n");
                return -1;
            }
            E.cache_mask = *entries - 1;
        }
    }
    E.funcs = Sym<const GranRec*>("bbr_funcs");
    const auto* nf = Sym<const uint64_t*>("bbr_func_count");
    E.nfuncs = nf ? *nf : 0;
    if (*flags & 16) E.granular = Sym<const uint8_t*>("bbr_func_granular");
    if ((E.resume_entries || (*flags & 16)) && !CheckFunctionTable()) {
        std::fprintf(stderr, "AOT: %s: invalid function lookup table\n", path);
        return -1;
    }
    if (((*flags & 64) && !E.bodies) || ((*flags & 32) && !E.cache)) { std::fprintf(stderr, "AOT: %s: declared tables missing\n", path); return -1; }
    E.base = image_base;
    // the library's code can reach past the image: the port's thunks next to it are compiled in (make_aot_boot.py)
    E.size = std::max<uint64_t>(image_size, E.text_end);
    *base = image_base;
    E.hooks = *hooks;
    if (!CheckImage()) return -1;
    if (const auto* enabled = Sym<const uint64_t*>("bbr_edge_profile_enabled"); enabled && *enabled) {
        if (const char* path = std::getenv("BB_AOT_EDGE_PROFILE")) {
            E.edges = std::fopen(path, "a");
            if (E.edges) {
                std::fprintf(E.edges, "# run %s sample=1/1024\n", path);
                std::fflush(E.edges);
            }
        }
    }
    BuildLookup();
    E.host_units.reserve(E.count * (E.bodies ? 2 : 1));
    for (uint64_t i = 0; i < E.count; ++i) {
        E.host_units.push_back({reinterpret_cast<uintptr_t>(E.units[i].fn), E.units[i].vaddr});
        if (E.bodies) E.host_units.push_back({reinterpret_cast<uintptr_t>(E.bodies[i]), E.units[i].vaddr});
    }
    std::sort(E.host_units.begin(), E.host_units.end(), [](const auto& a, const auto& b) { return a.pc < b.pc; });
    E.on = true;
    if (std::getenv("BB_AOT_HOST_DUMP"))
        std::thread([] { for (;;) { std::this_thread::sleep_for(std::chrono::seconds(10)); DumpThreads(); } }).detach();
    std::printf("AOT: %s: %" PRIu64 " units, flags %#" PRIx64 " (resume entries %s, register calls %s, dispatch cache %s); fallback CPU %s\n",
                path, E.count, *flags, E.resume_entries ? "yes" : "no", E.bodies ? "yes" : "no", E.cache ? "yes" : "no",
                hooks->fallback ? "yes" : "none (strict: a miss stops the game)");
    return 0;
}

extern "C" int aot_active(void) { return E.on; }
extern "C" AotStats aot_stats(void) {
    return {E.dirty_units.load(std::memory_order_relaxed), E.fallbacks.load(std::memory_order_relaxed),
            E.unwound_runs.load(std::memory_order_relaxed)};
}
extern "C" void* aot_thread_state(void) { return &Current()->s; }

extern "C" void aot_set_gs_base(uint64_t base) {
    Thread* t = Current();
    t->s.gs_cached = t->s.fs_cached = base;
}
extern "C" void aot_set_stack(void* stack_top) { Current()->stack_top = (uint64_t)(uintptr_t)stack_top; }

extern "C" uint64_t aot_call(uintptr_t entry, const uint64_t* args, unsigned count, void* stack_top) {
    static constexpr unsigned argreg[6] = {RDI, RSI, RDX, RCX, R8, R9};
    Thread* t = Current();
    GuestState& s = t->s;
    if (stack_top) t->stack_top = (uint64_t)(uintptr_t)stack_top;
    static const bool trace_calls = std::getenv("BB_AOT_CALL_TRACE") != nullptr;
    if (trace_calls && (!s.gs_cached || t->depth)) {
        char name[17] = {0};
        pthread_getname_np(pthread_self(), name, sizeof(name));
        std::fprintf(stderr, "AOT call: +%#" PRIx64 " on '%s' (gs %#" PRIx64 ", depth %u, guest stack %s)\n", (uint64_t)entry - E.base,
                     name, s.gs_cached, t->depth, t->stack_top ? "set" : "none");
    }
    uint64_t saved_gregs[16], saved_rip = 0, saved_xmm[16][2];
    uint64_t rsp;
    if (t->depth == 0) {
        if (!t->stack_top) {
            t->own_stack = std::aligned_alloc(64, kDefaultStack);
            t->stack_top = (uint64_t)(uintptr_t)t->own_stack + kDefaultStack;
        }
        // 4 KiB above the guest rsp: natively such calls run with the caller's frames above (as the FEX backend does)
        rsp = stack_top ? t->stack_top : t->stack_top - 4096;
    } else {
        std::memcpy(saved_gregs, s.gregs, sizeof(saved_gregs));
        saved_rip = s.rip;
        std::memcpy(saved_xmm, s.xmm.sse.data, sizeof(saved_xmm));
        rsp = s.gregs[RSP] - 256;  // below the caller's frame
    }
    rsp &= ~uint64_t(15);
    if (count > 6) {  // stack arguments above the return address
        const unsigned extra = count - 6;
        rsp -= ((extra + 1) & ~1u) * 8;
        std::memcpy(reinterpret_cast<void*>(rsp), args + 6, extra * 8);
    }
    for (unsigned i = 0; i < count && i < 6; ++i) s.gregs[argreg[i]] = args[i];
    rsp -= 8;
    // (kept below: the state of a nested call is restored after its loop)
    const uint64_t sentinel = kSentinel + t->depth * 16;
    std::memcpy(reinterpret_cast<void*>(rsp), &sentinel, 8);
    s.gregs[RSP] = rsp;
    s.rip = entry;
    ++t->depth;
    RunUntil(&s, sentinel, t);
    --t->depth;
    const uint64_t result = s.gregs[RAX];
    if (t->depth) {
        std::memcpy(s.gregs, saved_gregs, sizeof(saved_gregs));
        s.rip = saved_rip;
        std::memcpy(s.xmm.sse.data, saved_xmm, sizeof(saved_xmm));
    }
    return result;
}

extern "C" int aot_context_get(GuestContext* out) {
    Thread* t = t_self;
    if (!t || !t->in_host) return 0;
    std::memcpy(out->gpr, t->s.gregs, sizeof(out->gpr));  // rsp at the return address: rip "returns from the host call"
    out->rip = kHostRet;
    out->mxcsr = t->s.mxcsr;
    out->fcw = t->s.FCW;
    return 1;
}
extern "C" int aot_context_set(const GuestContext* in) {
    Thread* t = t_self;
    if (!t || !t->in_host) return 0;
    t->fiber_bounds_valid = false;
    std::memcpy(t->s.gregs, in->gpr, sizeof(in->gpr));
    t->s.mxcsr = in->mxcsr;
    t->s.FCW = in->fcw;
    t->replaced = 1;
    t->replaced_rip = in->rip;
    return 1;
}
extern "C" uint64_t aot_guest_rsp(void) { return t_self ? t_self->s.gregs[RSP] : 0; }
extern "C" int aot_describe_thread(char* out, size_t size) {
    Thread* t = t_self;
    if (!t) return 0;
    uint64_t ret = 0;
    if (t->s.gregs[RSP]) ReadGuest(&ret, t->s.gregs[RSP], sizeof(ret));
    return std::snprintf(out, size, "  AOT: rip %#" PRIx64 " (+%#" PRIx64 "), return address +%#" PRIx64 ", rsp %#" PRIx64 ", rbp %#" PRIx64
                         ", gs %#" PRIx64 "; %" PRIu64 " host calls, %" PRIu64 " dispatches, %" PRIu64 " resumes, depth %u, in host call %d\n",
                         t->s.rip, t->s.rip - E.base, ret - E.base, t->s.gregs[RSP], t->s.gregs[RBP], t->s.gs_cached, t->host_calls,
                         t->dispatches, t->resumes, t->depth, t->in_host);
}

extern "C" int aot_describe_registers(char* out, size_t size) {
    Thread* t = t_self;
    if (!t || size < 512) return 0;
    static const char* const names[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                         "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    size_t n = std::snprintf(out, size, "  AOT guest registers (last synchronized state):\n");
    for (unsigned r = 0; r < 16 && n + 100 < size; r += 4) {
        for (unsigned k = r; k < r + 4; ++k)
            n += std::snprintf(out + n, size - n, "  %-3s=%016" PRIx64, names[k], t->s.gregs[k]);
        n += std::snprintf(out + n, size - n, "\n");
    }
    return static_cast<int>(n);
}
extern "C" int aot_describe_stack(char* out, size_t size) {
    if (!t_self || size < 64) return 0;
    uint64_t words[512];
    const ssize_t got = ReadGuest(words, t_self->s.gregs[RSP], sizeof(words));
    if (got <= 0) return 0;
    size_t n = std::snprintf(out, size, "  AOT guest stack image addresses:");
    for (size_t i = 0, shown = 0; i < static_cast<size_t>(got) / 8 && shown < 32 && n + 32 < size; ++i) {
        if (words[i] - E.base >= E.size) continue;
        n += std::snprintf(out + n, size - n, " +%#" PRIx64, words[i] - E.base);
        ++shown;
    }
    n += std::snprintf(out + n, size - n, "\n");
    return static_cast<int>(n);
}
extern "C" int aot_describe_fault(char* out, size_t size, uintptr_t host_pc) {
    if (!E.on || !host_pc || size < 128) return 0;
    Dl_info info {}, unit {};
    if (!dladdr(reinterpret_cast<void*>(host_pc), &info) || !dladdr(reinterpret_cast<void*>(E.units[0].fn), &unit) ||
        info.dli_fbase != unit.dli_fbase) return 0;
    const char* symbol = info.dli_sname;
    const char* offset = symbol && !std::strncmp(symbol, "bbrc_", 5) ? symbol + 5 :
                         symbol && !std::strncmp(symbol, "bbr_", 4) ? symbol + 4 : nullptr;
    if (offset) {
        char* end = nullptr;
        const uint64_t guest = std::strtoull(offset, &end, 16);
        if (end != offset && !*end && Find(guest))
            return std::snprintf(out, size, "  AOT fault in guest unit +%#" PRIx64 " (host PC %#" PRIxPTR ", last sync follows)\n", guest, host_pc);
    }
    const auto next = std::upper_bound(E.host_units.begin(), E.host_units.end(), host_pc,
                                       [](uintptr_t pc, const Engine::HostUnit& entry) { return pc < entry.pc; });
    if (next != E.host_units.begin()) {
        const auto& entry = *(next - 1);
        return std::snprintf(out, size, "  AOT fault at host offset %#" PRIxPTR "; nearest preceding unit +%#" PRIx64
                             " (host displacement %#" PRIxPTR ", last sync follows)\n",
                             host_pc - reinterpret_cast<uintptr_t>(info.dli_fbase), entry.guest, host_pc - entry.pc);
    }
    return std::snprintf(out, size, "  AOT fault in compiled library at host offset %#" PRIxPTR " (last sync follows)\n",
                         host_pc - reinterpret_cast<uintptr_t>(info.dli_fbase));
}

// ============================================================================== the functions the library calls ====
BBR_EXPORT void bbr_dispatch(GuestState* s, uint64_t target) {
    // s->rip = target is set by the unit; a call's return address is at [rsp]
    Run(s, target, true, ThreadFromState(s));
}
BBR_EXPORT void bbr_dispatch_tail(GuestState* s) { Run(s, s->rip, false, ThreadFromState(s)); }

// Only instrumented compilation emits these calls. Randomized sampling avoids
// aliasing a fixed sampling interval with alternating indirect targets.
BBR_EXPORT void bbr_record_edge(GuestState* s, uint64_t caller, uint64_t return_address,
                                uint64_t target, uint64_t indirect) {
    if (!E.edges || target - E.base >= E.size || return_address - E.base >= E.size) return;
    Thread* t = ThreadFromState(s);
    uint32_t x = t->edge_rng;
    if (!x) x = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(t)) | 1;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    t->edge_rng = x;
    if (x & 1023) return;
    std::lock_guard<std::mutex> guard(E.edge_lock);
    std::fprintf(E.edges, "%c %" PRIx64 " %" PRIx64 " %" PRIx64 "\n",
                 indirect ? 'I' : 'D', caller, return_address - E.base, target - E.base);
    std::fflush(E.edges);
}

// Register calls (--reg-calls): the body of the unit at `target`, or null (host function, inside a function, missing:
// the caller takes bbr_dispatch). With the dispatch cache the entry is filled, written once (fn, then target).
BBR_EXPORT void* bbr_lookup_c(uint64_t target) {
    const uint64_t offset = target - E.base;
    if (offset >= E.size || !E.bodies) return nullptr;
    const UnitEntry* u = Find(offset);
    if (!u) return nullptr;
    void* body = E.bodies[u - E.units];
    if (E.cache) {
        auto& e = E.cache[((target >> 4) ^ (target >> 16)) & E.cache_mask];
        // Claim the empty slot before writing its body; two guest threads may collide here.
        // 1 is a reserved, non-executable guest address and cannot match an inline lookup.
        uint64_t empty = 0;
        if (__atomic_load_n(&e.target, __ATOMIC_RELAXED) == 0 &&
            __atomic_compare_exchange_n(&e.target, &empty, uint64_t(1), false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            e.fn = body;
            __atomic_store_n(&e.target, target, __ATOMIC_RELEASE);
        }
    }
    return body;
}

// A unit's callee came back with rip other than its return address (longjmp, an exception's landing pad, a fiber switch):
// continue there from this host frame when a unit (or a resume entry) has it, nesting at most 16 deep; otherwise return and
// let the callers unwind to a dispatcher loop.
BBR_EXPORT void bbr_unwound(GuestState* s) {
    Thread* t = ThreadFromState(s);
    const uint64_t offset = s->rip - E.base;
    if (offset >= E.size || t->unwound_depth >= 16) return;
    E.unwound_runs.fetch_add(1, std::memory_order_relaxed);
    ++t->unwound_depth;
    if (UnitFn fn = Lookup(offset)) fn(s);
    else EnterInside(s, s->rip, t);
    --t->unwound_depth;
}

// A dirty unit (its bytes differ from the image the library was built from): the fallback CPU from its entry.
BBR_EXPORT void bbr_dirty_entry(GuestState* s, uint64_t vaddr) {
    const uint64_t target = E.base + vaddr;
    s->rip = target;
    Miss(s, target, true, "patched");
}

void DumpThreads() {
    const char* dir = std::getenv("BB_AOT_HOST_DUMP");
    if (!dir) return;
    std::lock_guard<std::mutex> guard(g_threads_lock);
    for (auto& [t, name] : g_threads) {
        std::string path = std::string(dir) + "/" + name + ".txt";
        FILE* f = std::fopen(path.c_str(), "w");
        if (!f) continue;
        const unsigned n = t->ring_n;
        std::fprintf(f, "%s: %" PRIu64 " host calls, rip +%#" PRIx64 ", in host call %d\n", name.c_str(), t->host_calls, t->s.rip - E.base, t->in_host);
        for (unsigned i = n > 512 ? n - 512 : 0; i < n; ++i) {
            const auto& r = t->ring[i % 512];
            const char* nm = E.hooks.host_name ? E.hooks.host_name(r.target) : nullptr;
            std::fprintf(f, "%-34s from +%#" PRIx64 " (%#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ") -> %#" PRIx64 "\n",
                         nm ? nm : "?", r.ret - E.base, r.a[0], r.a[1], r.a[2], r.a[3], r.a[4], r.a[5], r.result);
        }
        std::fclose(f);
    }
}
void PrintHostTrace() {
    Thread* t = t_self;
    if (!t || !t->ring_n) return;
    std::fprintf(stderr, "AOT: this thread's last host calls (oldest first):\n");
    for (unsigned i = t->ring_n > 512 ? t->ring_n - 512 : 0; i < t->ring_n; ++i) {
        const auto& r = t->ring[i % 512];
        const char* name = E.hooks.host_name ? E.hooks.host_name(r.target) : nullptr;
        if (name && (!std::strncmp(name, "scePthreadMutex", 15) || !std::strcmp(name, "_write") || !std::strcmp(name, "strlen"))) continue;
        std::fprintf(stderr, "  %-34s from +%#" PRIx64 " (%#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ") -> %#" PRIx64 "\n",
                     name ? name : "?", r.ret - E.base, r.a[0], r.a[1], r.a[2], r.a[3], r.a[4], r.a[5], r.result);
    }
}
BBR_EXPORT void bbr_trap(GuestState* s, uint64_t kind) {
    PrintHostTrace();
    std::fprintf(stderr, "STOP: AOT: guest trap kind %#" PRIx64 " at rip %#" PRIx64 " (+%#" PRIx64 ")\n", kind, s->rip, s->rip - E.base);
    std::fflush(nullptr);
    _exit(31);
}
BBR_EXPORT void bbr_syscall(GuestState* s) { Fatal("guest syscall instruction", s->rip, s->rip - E.base); }

struct CpuidResult { uint64_t lo, hi; };
BBR_EXPORT CpuidResult bbr_cpuid(GuestState*, uint64_t leaf, uint64_t subleaf) {
    CpuidResult r {0, 0};
    if (E.hooks.cpuid) r.lo = E.hooks.cpuid(leaf, subleaf, &r.hi);
    return r;
}
BBR_EXPORT uint64_t bbr_rdtsc(void) { return E.hooks.rdtsc ? E.hooks.rdtsc() : 0; }
BBR_EXPORT uint64_t bbr_xgetbv(uint64_t function) { return function == 0 ? 7 : 0; }  // x87, SSE, AVX state enabled
BBR_EXPORT uint64_t bbr_processor_id(void) {
    unsigned cpu = 0, node = 0;
    if (syscall(SYS_getcpu, &cpu, &node, nullptr) != 0) cpu = node = 0;
    return uint64_t(node) << 12 | cpu;
}

#if defined(__x86_64__)
// The lowering's round mode value: x86 MXCSR.RC in bits 1:0, flush-to-zero in bit 2 (the host is x86: its own MXCSR).
BBR_EXPORT void bbr_set_rounding(uint64_t mode, uint64_t mxcsr, uint64_t set_daz) {
    uint32_t m = _mm_getcsr();
    m = (m & ~(3u << 13)) | uint32_t(mode & 3) << 13;
    m = (m & ~(1u << 15)) | uint32_t((mode >> 2) & 1) << 15;
    if (set_daz) m = (m & ~(1u << 6)) | (uint32_t(mxcsr) & (1u << 6));
    _mm_setcsr(m);
}
BBR_EXPORT uint64_t bbr_get_rounding(void) {
    const uint32_t m = _mm_getcsr();
    return ((m >> 13) & 3) | uint64_t((m >> 15) & 1) << 2;
}
BBR_EXPORT uint64_t bbr_push_rounding(uint64_t mode) {
    const uint32_t old = _mm_getcsr();
    _mm_setcsr((old & ~(3u << 13)) | uint32_t(mode & 3) << 13);
    return old;
}
BBR_EXPORT void bbr_pop_rounding(uint64_t saved) { _mm_setcsr(uint32_t(saved)); }
#elif defined(__aarch64__)
namespace {
uint64_t ReadFpcr() { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
void WriteFpcr(uint64_t v) { __asm__ volatile("msr fpcr, %0" : : "r"(v)); }
uint64_t SwapRc(uint64_t rc) { return rc == 1 ? 2 : rc == 2 ? 1 : rc; }  // x86 RC 1 down, 2 up; FPCR.RMode 1 up (+inf), 2 down
}  // namespace
BBR_EXPORT void bbr_set_rounding(uint64_t mode, uint64_t, uint64_t) {
    uint64_t f = ReadFpcr();
    f = (f & ~(3ull << 22)) | SwapRc(mode & 3) << 22;
    f = (f & ~(1ull << 24)) | ((mode >> 2) & 1) << 24;
    WriteFpcr(f);
}
BBR_EXPORT uint64_t bbr_get_rounding(void) {
    const uint64_t f = ReadFpcr();
    return SwapRc((f >> 22) & 3) | ((f >> 24) & 1) << 2;
}
BBR_EXPORT uint64_t bbr_push_rounding(uint64_t mode) {
    const uint64_t old = ReadFpcr();
    WriteFpcr((old & ~(3ull << 22)) | SwapRc(mode & 3) << 22);
    return old;
}
BBR_EXPORT void bbr_pop_rounding(uint64_t saved) { WriteFpcr(saved); }
#endif
