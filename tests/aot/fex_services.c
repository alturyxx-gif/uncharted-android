/* The synthetic fixture invokes no PS4 services or renderer entry points. */
#include <stdlib.h>
#include "guest_cpu.h"
#include "bb_profile.h"

const int bbp_deep = 0, bbp_detail = 0;
void bbp_add_reporter(BbpReporter reporter) { (void)reporter; abort(); }
uint64_t *bbp_register(void) { abort(); }
void runtime_report(void) {}
int runtime_fiber_describe(char *out, size_t size, uint64_t rsp)
{
    (void)out;
    (void)size;
    (void)rsp;
    return 0;
}
MutexCall runtime_mutex_fast_call(const void *fn) { (void)fn; return NULL; }

uint64_t runtime_fiber_stack_top(uint64_t rsp) { (void)rsp; return 0; }
uint64_t runtime_fiber_stack_bounds(uint64_t *bottom) { *bottom=0; return 0; }
