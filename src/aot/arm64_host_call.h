// Shared ARM64 host-call bridge, for FEX and AOT.
#ifndef BB_ARM64_HOST_CALL_H
#define BB_ARM64_HOST_CALL_H
#include "aot_core.h"

extern "C" void bb_call_host(const void* fn, const uint64_t* x, const uint64_t* d, uint64_t* out,
                             const uint64_t* stack);
AotHostResult aot_arm64_call_host(const void* fn, GuestAbi abi, const uint64_t* gpr,
                                  const uint64_t (*xmm)[2], const uint64_t* stack);
#endif
