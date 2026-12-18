/* CUSA02320 01.02 U1 sample selected by compare_game_objects.py.
 * Native execution is limited to the 65-byte function whose digest is checked
 * by that driver. Inputs form a bounded object and vector output array.
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef AOT_REMILL
#include "ps4rt.h"
#elif defined(AOT_REFERENCE)
typedef struct { uint64_t offset; void (*entry)(uint64_t *); } Unit;
extern const Unit bbr_units[];
extern uint64_t bbr_image_base;
extern uint64_t bbr_unit_count;
void bbr_dirty_entry(uint64_t *s, uint64_t offset) { (void)s; (void)offset; abort(); }
void bbr_unwound(uint64_t *s) { (void)s; abort(); }
#else
#include <sys/mman.h>
#endif
#define GAME_ADDR UINT64_C(0x8001a4d80)
int main(int argc, char **argv) {
#if !defined(AOT_REMILL) && !defined(AOT_REFERENCE)
    if (argc != 2) abort();
    FILE *file = fopen(argv[1], "rb");
    if (!file) abort();
    void *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED || fread(code, 1, 65, file) != 65 || fgetc(file) != EOF) abort();
    fclose(file);
    if (mprotect(code, 4096, PROT_READ | PROT_EXEC)) abort();
    uint64_t (*fn)(void *, uint64_t, float) = code;
#else
    (void)argc;
    (void)argv;
#endif
    for (uint64_t i = 0; i < 64; i++) {
        _Alignas(16) uint8_t object[128] = {0}, output[128] = {0};
        uint32_t first = 4, counter = i % 3;
        uintptr_t ptr = (uintptr_t)output;
        memcpy(object, &first, 4);
        memcpy(object + 8, &ptr, 8);
        memcpy(object + 0x60, &counter, 4);
        memcpy(object + 0x64, &counter, 4);
        float value = (float)i * 0.25f - 5;
        uint64_t result;
#ifdef AOT_REMILL
        uint64_t args[] = {(uintptr_t)object, i % 2};
        double bit_arg = 0;
        memcpy(&bit_arg, &value, 4);
        struct ps4rt_result r = ps4rt_call(GAME_ADDR, args, 2, &bit_arg, 1, 0);
        if (r.escape) abort();
        result = r.rax;
#elif defined(AOT_REFERENCE)
        _Alignas(64) uint64_t s[184] = {0};
        _Alignas(16) uint64_t stack[16] = {0};
        bbr_image_base = UINT64_C(0x800000000);
        s[3] = GAME_ADDR;
        s[8] = (uintptr_t)&stack[15];
        s[10] = i % 2;
        s[11] = (uintptr_t)object;
        memcpy(s + 56, &value, 4);
        if (bbr_unit_count != 1 || bbr_units[0].offset != GAME_ADDR - bbr_image_base) abort();
        bbr_units[0].entry(s);
        if (s[3] || s[8] != (uintptr_t)(stack + 16)) abort();
        result = s[4];
#else
        result = fn(object, i % 2, value);
#endif
        printf("%" PRIu64 " ", result);
        for (int j = 0; j < 8; j++) printf("%02x", object[0x60+j]);
        for (int j = 0; j < 128; j++) printf("%02x", output[j]);
        putchar('\n');
    }
}
