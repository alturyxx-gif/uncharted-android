// Exercise the emulated fiber implementation and AOT's actual host-call bridge.
#include "../src/aot/aot_core.cpp"
extern "C" {
#include "../src/runtime.h"
}
#include <cassert>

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

    // The final two stack words contain the return address and only one argument.
    t.s.gregs[RSP] = fiber_top - 16;
    words = reinterpret_cast<uint64_t*>(t.s.gregs[RSP]);
    words[0] = 0x5678;
    words[1] = 99;
    HostCall(&t.s, 0x2000, &t);
    assert(captured[0] == 99);
    for (unsigned i = 1; i < 16; ++i) assert(captured[i] == 0);

    assert(switch_to(other, 0, nullptr) == 0);
    assert(runtime_fiber_stack_top(context.gpr[GUEST_RSP]) == other_top);
    assert(runtime_fiber_stack_top(fiber_top - 16) == 0);
    assert(leave(42, nullptr) == 0);
    assert(result == 42);
    assert(runtime_fiber_stack_top(fiber_top - 16) == 0);
    assert(finalize(fiber) == 0);
    assert(finalize(other) == 0);
    std::puts("PASS: AOT host-call arguments on active fiber stacks");
}
