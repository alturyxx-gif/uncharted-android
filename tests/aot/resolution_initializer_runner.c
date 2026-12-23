/* Linux/QEMU test shim for the compiled resolution initializer. The real generated
 * unit bodies are used; this small dispatcher deliberately supports only the
 * internal calls/jumps needed by this test, without the Android runtime. */
#include <dlfcn.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* The relevant fields of the version-2 state in src/aot/aot_state.h. */
struct State {
    uint64_t header[2];
    uint32_t pf, af;
    uint64_t rip, gpr[16];
    unsigned char remaining[1472 - 160];
} __attribute__((aligned(64)));
_Static_assert(sizeof(struct State) == 1472 && offsetof(struct State, rip) == 24 &&
               offsetof(struct State, gpr) == 32, "GuestState ABI");

typedef void (*UnitFn)(struct State *);
struct Unit { uint64_t offset; UnitFn fn; };
static const struct Unit *units;
static void **bodies;
static uint64_t count, base;
static const uint64_t sentinel = UINT64_C(0x7000deadb000);

static uint64_t find(uint64_t target) {
    uint64_t lo = 0, hi = count, offset = target - base;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (units[mid].offset < offset) lo = mid + 1;
        else hi = mid;
    }
    return lo < count && units[lo].offset == offset ? lo : count;
}

void *bbr_lookup_c(uint64_t target) {
    uint64_t i = find(target);
    return i < count ? bodies[i] : NULL;
}

void bbr_dispatch_tail(struct State *state) {
    while (state->rip != sentinel) {
        uint64_t i = find(state->rip);
        if (i == count) {
            fprintf(stderr, "missing unit +%#" PRIx64 "\n", state->rip - base);
            exit(2);
        }
        units[i].fn(state);
    }
}

void bbr_dispatch(struct State *state, uint64_t target) {
    state->rip = target;
    bbr_dispatch_tail(state);
}
void bbr_unwound(struct State *state) { bbr_dispatch_tail(state); }
void bbr_dirty_entry(struct State *state, uint64_t offset) {
    (void)state;
    fprintf(stderr, "dirty unit +%#" PRIx64 "\n", offset);
    exit(3);
}
void bbr_trap(struct State *state, uint64_t kind) {
    fprintf(stderr, "trap %" PRIu64 " at +%#" PRIx64 "\n", kind, state->rip - base);
    exit(4);
}
uint64_t bbr_rdtsc(void) { abort(); }
void bbr_set_rounding(uint64_t mode, uint64_t mxcsr, uint64_t daz) {
    (void)mode;
    (void)mxcsr;
    (void)daz;
    abort();
}

int main(int argc, char **argv) {
    if (argc != 5) return 1;
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    int fd = open(argv[2], O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) return 1;
    unsigned char *image = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (image == MAP_FAILED) return 1;
    close(fd);
    base = (uintptr_t)image;
    uint64_t entry = strtoull(argv[3], NULL, 16), output = strtoull(argv[4], NULL, 16);
    if (entry >= (uint64_t)st.st_size || output + 0x98 > (uint64_t)st.st_size) return 1;
    uint64_t *image_base = dlsym(library, "bbr_image_base");
    const uint64_t *unit_count = dlsym(library, "bbr_unit_count");
    units = dlsym(library, "bbr_units");
    bodies = dlsym(library, "bbr_units_c");
    if (!image_base || !unit_count || !units || !bodies) return 1;
    *image_base = base;
    count = *unit_count;

    struct State state = {0};
    state.rip = base + entry;
    state.pf = 1;
    state.gpr[2] = UINT64_C(0x123456789abcdef0); /* RDX must survive the ten stores. */
    _Alignas(16) uint64_t stack[64] = {0};
    stack[62] = sentinel;
    state.gpr[4] = (uintptr_t)&stack[62];
    uint64_t i = find(state.rip);
    if (i == count) return 1;
    memset(image + output, 0, 0x98);
    units[i].fn(&state);
    if (state.rip != sentinel) bbr_dispatch_tail(&state);
    if (state.gpr[2] != UINT64_C(0x123456789abcdef0) || state.gpr[4] != (uintptr_t)&stack[63]) {
        fprintf(stderr, "register preservation failed\n");
        return 5;
    }
    for (unsigned j = 0; j < 0x98; ++j) printf("%02x", image[output + j]);
    puts("");
    return 0;
}
