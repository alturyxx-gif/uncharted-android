/* g2-arm64: guest_cpu.h on x86-64 hosts: guest code runs natively (the port's original model). */
#include "guest_cpu.h"
#if defined(__x86_64__) || defined(_M_X64)
#define ABI __attribute__((sysv_abi))
typedef uint64_t (ABI *Fn8)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

#include <stdlib.h>
#include <string.h>
/* BB_CPU=aot: ahead-of-time compiled guest code (docs/AOT_RUNTIME_PLAN.md); else the native model. */
int guest_cpu_emulated(void) {
    static int cached = -1;
    if (cached < 0) { const char *cpu = getenv("BB_CPU"); cached = cpu && !strcmp(cpu, "aot"); }
    return cached;
}
#ifndef _WIN32
/* ---- BB_CPU=aot on x86-64 (docs/AOT_RUNTIME_PLAN.md): guest code runs from the ahead-of-time compiled library
 * (src/aot/aot_core.cpp), with the guest state's TLS, stacks and fibers as on ARM64. Host functions stay what they are
 * natively (the guest gets their own address); the core recognizes a call to one and calls it here. ---- */
#include "aot/aot_core.h"
#include <cpuid.h>
#include <unistd.h>
#include <pthread.h>
#include <stdio.h>
#include <x86intrin.h>
#define HOST_TABLE 8192 /* open addressing, power of two: the registered host functions */
static struct { uint64_t fn; GuestAbi abi; const char *name; } host_table[HOST_TABLE];
static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned host_slot(uint64_t fn) { return (unsigned)((fn >> 4) * 0x9E3779B97F4A7C15ull >> 51) & (HOST_TABLE - 1); }
static void host_register(uint64_t fn, GuestAbi abi, const char *name) {
    pthread_mutex_lock(&host_lock);
    unsigned i = host_slot(fn);
    while (host_table[i].fn && host_table[i].fn != fn) i = (i + 1) & (HOST_TABLE - 1);
    host_table[i].abi = abi;
    if (!host_table[i].name) host_table[i].name = name;
    __atomic_store_n(&host_table[i].fn, fn, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&host_lock);
}
static const char *aot_host_name(uint64_t target) {
    for (unsigned i = host_slot(target);; i = (i + 1) & (HOST_TABLE - 1)) {
        const uint64_t f = __atomic_load_n(&host_table[i].fn, __ATOMIC_ACQUIRE);
        if (f == target) return host_table[i].name;
        if (!f) return NULL;
    }
}
static int aot_is_host(uint64_t target) {
    for (unsigned i = host_slot(target);; i = (i + 1) & (HOST_TABLE - 1)) {
        const uint64_t f = __atomic_load_n(&host_table[i].fn, __ATOMIC_ACQUIRE);
        if (f == target) return 1;
        if (!f) return 0;
    }
}
/* aot_x86_call(fn, gpr6, xmm8, stack16, out4, ms_abi): ABI argument registers = gpr6[], xmm0..7 = xmm8[], 16 stack words from
 * stack16 (the guest's arguments above its return address: a SysV or Microsoft x64 callee finds them where the guest put
 * them, shadow space included), then out = {rax, rdx, xmm0 low, xmm1 low}. */
void aot_x86_call(uint64_t fn, const uint64_t *gpr6, const uint64_t (*xmm8)[2], const uint64_t *stack16, uint64_t *out, int ms_abi);
__asm__(".text\n.globl aot_x86_call\naot_x86_call:\n"
        " push %rbp\n mov %rsp,%rbp\n push %rbx\n push %r12\n"
        " mov %r8,%rbx\n"            /* out */
        " mov %r9d,%r12d\n"          /* ms_abi */
        " sub $128,%rsp\n and $-16,%rsp\n"
        " xor %eax,%eax\n"
        "1: mov (%rcx,%rax,8),%r11\n mov %r11,(%rsp,%rax,8)\n inc %eax\n cmp $16,%eax\n jne 1b\n"
        " movdqu 0(%rdx),%xmm0\n movdqu 16(%rdx),%xmm1\n movdqu 32(%rdx),%xmm2\n movdqu 48(%rdx),%xmm3\n"
        " movdqu 64(%rdx),%xmm4\n movdqu 80(%rdx),%xmm5\n movdqu 96(%rdx),%xmm6\n movdqu 112(%rdx),%xmm7\n"
        " mov %rdi,%r11\n mov %rsi,%r10\n"
        " test %r12d,%r12d\n jnz 2f\n"
        " mov 0(%r10),%rdi\n mov 8(%r10),%rsi\n mov 16(%r10),%rdx\n mov 24(%r10),%rcx\n mov 32(%r10),%r8\n mov 40(%r10),%r9\n"
        " mov $8,%eax\n"             /* varargs: vector registers in use */
        " jmp 3f\n"
        "2: mov 0(%r10),%rcx\n mov 8(%r10),%rdx\n mov 16(%r10),%r8\n mov 24(%r10),%r9\n"
        "3: call *%r11\n"
        " mov %rax,0(%rbx)\n mov %rdx,8(%rbx)\n movq %xmm0,16(%rbx)\n movq %xmm1,24(%rbx)\n"
        " lea -16(%rbp),%rsp\n pop %r12\n pop %rbx\n pop %rbp\n ret\n");
static AotHostResult aot_call_host(uint64_t target, const uint64_t *gpr, const uint64_t (*xmm)[2], const uint64_t *stack) {
    int ms_abi=0;
    for (unsigned i=host_slot(target);; i=(i+1)&(HOST_TABLE-1)) {
        const uint64_t fn=__atomic_load_n(&host_table[i].fn,__ATOMIC_ACQUIRE);
        if (fn==target) { ms_abi=host_table[i].abi==GUEST_ABI_MS; break; }
        if (!fn) break;
    }
    const uint64_t g[6] = {
        gpr[ms_abi ? GUEST_RCX : GUEST_RDI], gpr[ms_abi ? GUEST_RDX : GUEST_RSI],
        gpr[ms_abi ? GUEST_R8 : GUEST_RDX], gpr[ms_abi ? GUEST_R9 : GUEST_RCX],
        gpr[GUEST_R8], gpr[GUEST_R9]};
    uint64_t out[4];
    aot_x86_call(target, g, xmm, stack, out, ms_abi);
    return (AotHostResult){out[0], out[1], out[2], out[3]};
}
static uint64_t aot_cpuid(uint64_t leaf, uint64_t subleaf, uint64_t *hi) {
    unsigned a, b, c, d;
    __cpuid_count((unsigned)leaf, (unsigned)subleaf, a, b, c, d);
    *hi = (uint64_t)c | (uint64_t)d << 32;
    return (uint64_t)a | (uint64_t)b << 32;
}
static uint64_t aot_rdtsc(void) { return __rdtsc(); }
static int aot_requested(void) { return guest_cpu_emulated(); }
#else
static int aot_requested(void) { return 0; }
#endif

int guest_cpu_init(void) { return 0; }
uintptr_t guest_host_function(const void *fn, const char *name, GuestAbi abi) {
#ifndef _WIN32
    if (fn && aot_requested()) host_register((uint64_t)(uintptr_t)fn, abi, name);
#else
    (void)name;
    (void)abi;
#endif
    return (uintptr_t)fn;
}
uint64_t guest_call(uintptr_t entry, const uint64_t *args, unsigned count) {
#ifndef _WIN32
    if (aot_requested()) {
        if (!aot_active()) { fprintf(stderr, "STOP: BB_CPU=aot: guest code called before the AOT library was loaded\n"); fflush(NULL); _exit(31); }
        return aot_call(entry, args, count, NULL);
    }
#endif
    uint64_t a[8] = {0};
    for (unsigned i = 0; i < count && i < 8; ++i) a[i] = args[i];
    /* Extra integer arguments are ignored by SysV callees (rdi..r9, then two stack slots). */
    return ((Fn8)entry)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
}
#ifndef _WIN32
void enter_on_stack(void *entry, void *arg0, void *arg1, void *top);
#endif
uint64_t guest_call_on_stack(uintptr_t entry, const uint64_t *args, unsigned count, void *stack_top) {
#ifndef _WIN32
    if (aot_requested()) return aot_call(entry, args, count, stack_top);
#endif
#ifdef _WIN32
    (void)stack_top;
    return guest_call(entry, args, count);
#else
    /* probe.c enter_on_stack: entry(arg0, arg1) on a new stack (the guest main thread). */
    enter_on_stack((void *)entry, (void *)(uintptr_t)(count > 0 ? args[0] : 0),
                   (void *)(uintptr_t)(count > 1 ? args[1] : 0), stack_top);
    return 0;
#endif
}
/* The TCB is installed by runtime_thread.c (arch_prctl / TEB slot) on x86-64. */
void guest_set_gs_base(uint64_t base) {
#ifndef _WIN32
    if (aot_requested()) aot_set_gs_base(base);
#endif
    (void)base;
}
void guest_set_stack(void *stack_top) {
#ifndef _WIN32
    if (aot_requested()) aot_set_stack(stack_top);
#endif
    (void)stack_top;
}
int guest_cpu_signal(int sig, void *info, void *context) { (void)sig; (void)info; (void)context; return 0; }
void guest_cpu_code_cache(const char *image_path, const void *image, uint64_t size, const uint64_t (*code)[2], size_t count,
                          const uint64_t *varying, size_t nvarying, int stable) {
    (void)image_path; (void)code; (void)count; (void)varying; (void)nvarying;
#ifndef _WIN32
    /* BB_CPU=aot: the image is final here and no guest code has run yet: load the library (BB_AOT_LIB). */
    if (aot_requested()) {
        if (!stable) { /* the thunks are not at their fixed place: the library's copies of them would be wrong */
            fprintf(stderr, "STOP: BB_CPU=aot: the port's thunks were placed by search this run (their region was taken): "
                            "the AOT library cannot run; start again\n");
            fflush(NULL);
            _exit(31);
        }
        static const AotHooks hooks = {aot_is_host, aot_call_host, NULL, aot_cpuid, aot_rdtsc, aot_host_name, NULL, NULL, NULL};
        const char *lib = getenv("BB_AOT_LIB");
        if (!lib || aot_load(lib, (uintptr_t)image, size, &hooks)) {
            fprintf(stderr, "STOP: BB_CPU=aot needs BB_AOT_LIB=<the unit library of this image>\n");
            fflush(NULL);
            _exit(31);
        }
    }
#else
    (void)image; (void)size;
#endif
}
void guest_cpu_code_cache_crashed(int sig, void *context) { (void)sig; (void)context; }
int guest_context_get(GuestContext *out) {
#ifndef _WIN32
    if (aot_requested()) return aot_context_get(out);
#endif
    (void)out;
    return 0;
}
int guest_context_set(const GuestContext *in) {
#ifndef _WIN32
    if (aot_requested()) return aot_context_set(in);
#endif
    (void)in;
    return 0;
}
int guest_cpu_describe_thread(char *out, size_t size) {
#ifndef _WIN32
    if (aot_requested()) return aot_describe_thread(out, size);
#endif
    (void)out; (void)size;
    return 0;
}
int guest_cpu_describe_stack(char *out, size_t size) { (void)out; (void)size; return 0; }
int guest_cpu_describe_registers(char *out, size_t size) { (void)out; (void)size; return 0; }
int guest_cpu_describe_fault(char *out, size_t size, const void *context) { (void)out; (void)size; (void)context; return 0; }
uint64_t guest_cpu_guest_rsp(void) {
#ifndef _WIN32
    if (aot_requested()) return aot_guest_rsp();
#endif
    return 0;
}
void guest_cpu_hle_trace_save(void) {}
#endif
