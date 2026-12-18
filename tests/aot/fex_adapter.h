/* Exercise Uncharted's existing FEX backend and persistent code cache. */
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#include "guest_cpu.h"
#include "kernel_addresses.h"

#define IMAGE_BASE UINT64_C(0x800000000)

static void fault(int sig, siginfo_t *info, void *context)
{
    if (guest_cpu_signal(sig, info, context)) return;
    guest_cpu_code_cache_crashed(sig, context);
    _exit(128 + sig);
}

static void initialize_fex(void)
{
    const char *path = "inventory/eboot.image.bin";
    FILE *file = fopen(path, "rb");
    if (!file || fseek(file, 0, SEEK_END)) abort();
    long length = ftell(file);
    long page = sysconf(_SC_PAGESIZE);
    if (length <= 0 || page <= 0 || fseek(file, 0, SEEK_SET)) abort();
    size_t mapped = ((size_t)length + page - 1) / page * page;
    uint8_t *image = mmap((void *)IMAGE_BASE, mapped, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (image != (void *)IMAGE_BASE || fread(image, 1, length, file) != (size_t)length)
        abort();
    fclose(file);
    if (guest_cpu_init()) abort();
    struct sigaction action = {.sa_sigaction = fault, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL) || sigaction(SIGBUS, &action, NULL) ||
        sigaction(SIGILL, &action, NULL)) abort();
    const uint64_t code[][2] = {{AOT_SEGMENT_ADDRESS, AOT_SEGMENT_SIZE}};
    const uint64_t varying = 0;
    guest_cpu_code_cache(path, image, mapped, code, 1, &varying, 0, 1);
}

static uint64_t invoke(uint64_t entry, uint64_t a, uint64_t b, uint64_t c)
{
    const uint64_t args[] = {a, b, c};
    return guest_call(entry, args, 3);
}
#define CALL(name, a, b, c) invoke(aot_##name, a, b, c)
