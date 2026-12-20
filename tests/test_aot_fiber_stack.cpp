// Exercise the emulated fiber implementation and AOT's actual host-call bridge.
#include "../src/aot/aot_core.cpp"
extern "C" {
#include "../src/runtime.h"
}
#include <cassert>
#include <sys/mman.h>
#include <type_traits>

static GuestContext context;
static size_t switches;
extern "C" {
extern const int bbp_detail = 0;
uint64_t *bbp_register(void) { std::abort(); }
int guest_cpu_emulated(void) { return 1; }
int guest_context_get(GuestContext *out) { *out = context; return 1; }
int guest_context_set(const GuestContext *in) { context = *in; return 1; }
uintptr_t guest_host_function(const void *fn, const char *, GuestAbi) {
    return reinterpret_cast<uintptr_t>(fn);
}
void runtime_count_switch(void) { ++switches; }
size_t runtime_switch_count(void) { return switches; }
void runtime_report(void) { std::abort(); }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    for (size_t i = 0; i < count; ++i)
        if (!std::strcmp(table[i].name, name)) return reinterpret_cast<uintptr_t>(table[i].function);
    return 0;
}
}

static uint64_t captured[16];
static AotHostResult capture_call(uint64_t, const uint64_t *, const uint64_t (*)[2], const uint64_t *stack) {
    std::memcpy(captured, stack, sizeof(captured));
    return {42, 0, 0, 0};
}
static const uint64_t* captured_pointer;
static AotHostResult capture_resolved(const void*, const uint64_t*, const uint64_t (*)[2], const uint64_t* stack) {
    captured_pointer = stack;
    return capture_call(0, nullptr, nullptr, stack);
}
static unsigned sixteen_words(const void*) { return 16; }
static void ABI unused_entry(uint64_t, uint64_t) { std::abort(); }

int main() {
    // The thread's own stack is deliberately below the fiber's stack, as in U1.
    alignas(16) static unsigned char memory[3][65536];
    alignas(16) static unsigned char fiber[256];
    alignas(16) static unsigned char other[256];
    const auto thread_top = reinterpret_cast<uint64_t>(memory[0] + sizeof(memory[0]));
    const auto fiber_top = reinterpret_cast<uint64_t>(memory[1] + sizeof(memory[1]));
    const auto other_top = reinterpret_cast<uint64_t>(memory[2] + sizeof(memory[2]));
    context.gpr[GUEST_RSP] = thread_top - 128;
    context.rip = 0x1000;

    using Entry = void (ABI *)(uint64_t, uint64_t);
    using Initialize = int32_t (ABI *)(void*, const char*, Entry, uint64_t, void*, uint64_t, const uint32_t*, uint32_t);
    using Run = int32_t (ABI *)(void*, uint64_t, uint64_t*);
    using Switch = int32_t (ABI *)(void*, uint64_t, uint64_t*);
    using Return = int32_t (ABI *)(uint64_t, uint64_t*);
    using Finalize = int32_t (ABI *)(void*);
    auto init = reinterpret_cast<Initialize>(runtime_fiber_resolve("_sceFiberInitializeImpl"));
    auto run = reinterpret_cast<Run>(runtime_fiber_resolve("sceFiberRun"));
    auto switch_to = reinterpret_cast<Switch>(runtime_fiber_resolve("sceFiberSwitch"));
    auto leave = reinterpret_cast<Return>(runtime_fiber_resolve("sceFiberReturnToThread"));
    auto finalize = reinterpret_cast<Finalize>(runtime_fiber_resolve("sceFiberFinalize"));

    assert(runtime_fiber_stack_top(context.gpr[GUEST_RSP]) == 0);
    assert(init(fiber, "test", unused_entry, 0, memory[1], sizeof(memory[1]), nullptr, 0) == 0);
    assert(init(other, "other", unused_entry, 0, memory[2], sizeof(memory[2]), nullptr, 0) == 0);
    uint64_t result = 0;
    assert(run(fiber, 0, &result) == 0);
    assert(runtime_fiber_stack_top(context.gpr[GUEST_RSP]) == fiber_top);
    assert(runtime_fiber_stack_top(fiber_top) == 0);
    assert(runtime_fiber_stack_top(thread_top - 128) == 0);

    Thread t;
    assert(ThreadFromState(&t.s) == &t);
    t.stack_top = thread_top;
    E.hooks.call_host = capture_call;
    // A real host call with 16 stack arguments.
    t.s.gregs[RSP] = fiber_top - 256;
    auto* words = reinterpret_cast<uint64_t*>(t.s.gregs[RSP]);
    words[0] = 0x1234;
    for (unsigned i = 0; i < 16; ++i) words[i + 1] = i + 100;
    HostCall(&t.s, 0x2000, &t);
    for (unsigned i = 0; i < 16; ++i) assert(captured[i] == i + 100);
    assert(t.s.rip == 0x1234 && t.s.gregs[RAX] == 42);
    E.hooks.call_resolved = capture_resolved;
    E.hooks.stack_words = sixteen_words;
    t.s.gregs[RSP] = fiber_top - 256;
    HostCall(&t.s, 0x2000, &t, &t);
    assert(captured_pointer == words + 1);
    assert(t.fiber_bounds_valid && t.fiber_top == fiber_top);

    // The final two stack words contain the return address and only one argument.
    t.s.gregs[RSP] = fiber_top - 16;
    words = reinterpret_cast<uint64_t*>(t.s.gregs[RSP]);
    words[0] = 0x5678;
    words[1] = 99;
    HostCall(&t.s, 0x2000, &t, &t);
    assert(captured_pointer != words + 1);
    assert(captured[0] == 99);
    for (unsigned i = 1; i < 16; ++i) assert(captured[i] == 0);

    assert(switch_to(other, 0, nullptr) == 0);
    assert(runtime_fiber_stack_top(context.gpr[GUEST_RSP]) == other_top);
    t_self = &t;
    t.in_host = 1;
    assert(aot_context_set(&context) && !t.fiber_bounds_valid);
    t_self = nullptr;
    t.in_host = t.replaced = 0;
    t.s.gregs[RSP] = other_top - 256;
    words = reinterpret_cast<uint64_t*>(t.s.gregs[RSP]);
    words[0] = 0x9abc;
    for (unsigned i = 0; i < 16; ++i) words[i + 1] = 300 + i;
    HostCall(&t.s, 0x2000, &t, &t);
    assert(captured_pointer == words + 1 && t.fiber_top == other_top);
    for (unsigned i = 0; i < 16; ++i) assert(captured[i] == 300 + i);
    assert(runtime_fiber_stack_top(fiber_top - 16) == 0);
    assert(leave(42, nullptr) == 0);
    assert(result == 42);
    assert(runtime_fiber_stack_top(fiber_top - 16) == 0);
    assert(finalize(fiber) == 0);
    assert(finalize(other) == 0);
    // Two threads may discover different targets hashing to the same still-empty dispatch slot.
    // A published target must always identify the body written by the same thread.
    static std::remove_pointer_t<decltype(E.cache)> cache[4096];
    E.cache = cache;
    E.base = 0x1000000;
    E.size = 0x20000;
    const UnitEntry units[] = {{0x1000, nullptr}, {0x11010, nullptr}};
    void* bodies[] = {reinterpret_cast<void*>(0x10000), reinterpret_cast<void*>(0x20000)};
    E.units = units; E.bodies = bodies; E.count = 2;
    const GranRec sorted_functions[] = {{0x1000, 0x1010, 0, 1}, {0x11010, 0x11020, 1, 1}};
    const GranRec clustered_functions[] = {sorted_functions[1], sorted_functions[0]};
    E.nfuncs = 2;
    E.funcs = sorted_functions;
    assert(CheckFunctionTable());
    E.funcs = clustered_functions;
    assert(!CheckFunctionTable());
    E.funcs = sorted_functions;
    BuildLookup();
    assert(Find(units[0].vaddr) == &units[0]);
    assert(Find(units[1].vaddr) == &units[1]);
    assert(Find(units[0].vaddr + 1) == nullptr);
    assert(Find(0) == nullptr);
    assert(bbr_lookup_c(E.base + units[0].vaddr + 1) == nullptr);
    const uint64_t first = E.base + units[0].vaddr, second = E.base + units[1].vaddr;
    auto slot = [](uint64_t a) { return ((a >> 4) ^ (a >> 16)) & 4095; };
    assert(slot(first) == slot(second));
    for (unsigned trial = 0; trial < 128; ++trial) {
        auto& entry = cache[slot(first)];
        entry = {};
        std::atomic<unsigned> ready {0};
        auto dispatch = [&](uint64_t target, void* expected) {
            ready.fetch_add(1);
            while (ready.load() != 2) std::this_thread::yield();
            assert(bbr_lookup_c(target) == expected);
        };
        std::thread a(dispatch, first, bodies[0]), b(dispatch, second, bodies[1]);
        a.join(); b.join();
        assert((entry.target == first && entry.fn == bodies[0]) ||
               (entry.target == second && entry.fn == bodies[1]));
    }

    // The expanded cache distinguishes these legacy collisions. Both slots
    // must publish the exact body and remain usable by older unit libraries.
    static std::remove_pointer_t<decltype(E.cache)> large_cache[16384];
    E.cache = large_cache;
    E.cache_mask = 16383;
    assert(bbr_lookup_c(first) == bodies[0]);
    assert(bbr_lookup_c(second) == bodies[1]);
    const auto large_slot = [](uint64_t address) { return ((address >> 4) ^ (address >> 16)) & 16383; };
    assert(large_slot(first) != large_slot(second));
    assert(large_cache[large_slot(first)].target == first);
    assert(large_cache[large_slot(second)].target == second);
    assert(large_cache[large_slot(first)].fn == bodies[0]);
    assert(large_cache[large_slot(second)].fn == bodies[1]);

    // Check a unit spanning an inaccessible page: the image is incompatible, not a host fault.
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* unreadable = static_cast<unsigned char*>(mmap(nullptr, page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(unreadable != MAP_FAILED);
    const UnitEntry inaccessible[] = {{0, nullptr}};
    const uint64_t ends[] = {1}, hashes[] = {0};
    uint8_t dirty[] = {0};
    E.base = reinterpret_cast<uint64_t>(unreadable); E.size = page; E.count = 1;
    E.units = inaccessible; E.ends = ends; E.ehashes = hashes; E.dirty_flags = dirty;
    E.hooks.fallback = nullptr;
    assert(!CheckImage());
    munmap(unreadable, page);
    std::puts("PASS: AOT host-call arguments on active fiber stacks, dispatch cache publication and incompatible image rejection");
}
