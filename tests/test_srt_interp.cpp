// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the actual SRT interpreter on a desktop host as well as ARM64.
#define BB_SRT_INTERP_TEST
#include "shader_recompiler/ir/passes/srt_interp.cpp"
#include <xbyak/xbyak.h>
#include <cassert>
#include <csignal>
#include <thread>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
__thread sigjmp_buf* runtime_fault_recover = nullptr;
}

namespace {
using namespace Shader;

void RecoverFault(int signal) {
    if (runtime_fault_recover) {
        siglongjmp(*runtime_fault_recover, 1);
    }
    std::_Exit(128 + signal);
}

void Compare(Xbyak::CodeGenerator& code, const u32* src, u32* dst, size_t size) {
    auto walker = code.getCode<PFN_SrtWalker>();
    auto program = Prepare(reinterpret_cast<const u8*>(walker));
    assert(program->supported && program->gathers > 0);
    std::vector<u32> reference(dst, dst + size);
    volatile size_t op = 0;
    Execute(*program, src, reference.data(), false, op);
    Execute(*program, src, dst, true, op);
    assert(std::equal(reference.begin(), reference.end(), dst));
}

void TestGather() {
    static Xbyak::CodeGenerator code;
    code.mov(code.r10d, code.dword[code.rdi - 4]);
    code.mov(code.dword[code.rsi + 16], code.r10d);
    code.mov(code.r10d, code.dword[code.rdi + 20]);
    code.mov(code.dword[code.rsi + 4], code.r10d);
    code.mov(code.r10d, code.dword[code.rdi + 4]);
    code.mov(code.dword[code.rsi + 12], code.r10d);
    // Observe the register value after the gather.
    code.mov(code.dword[code.rsi + 28], code.r10d);
    code.ret();
    std::array<u32, 16> src{}, dst{};
    for (u32 i = 0; i < src.size(); ++i) src[i] = i + 100;
    Compare(code, src.data() + 1, dst.data(), dst.size());
    assert(dst[4] == 100 && dst[1] == 106 && dst[3] == 102 && dst[7] == 102);
    auto walker = code.getCode<PFN_SrtWalker>();
    // Warm the decoder/cache, then check simultaneous invocations on independent buffers.
    assert(RunSrtWalkerInterpreted(walker, src.data() + 1, dst.data()));
    std::array<std::thread, 4> threads;
    for (auto& thread : threads) {
        thread = std::thread([&] {
            std::array<u32, 16> result{};
            for (int i = 0; i < 10'000; ++i) {
                assert(RunSrtWalkerInterpreted(walker, src.data() + 1, result.data()));
                assert(result == dst);
            }
        });
    }
    for (auto& thread : threads) thread.join();
}

void TestAliasing() {
    static Xbyak::CodeGenerator code;
    code.mov(code.r10d, code.dword[code.rdi]);
    code.mov(code.dword[code.rsi + 8], code.r10d);
    code.mov(code.r10d, code.dword[code.rdi + 8]);
    code.mov(code.dword[code.rsi + 4], code.r10d);
    code.ret();
    auto program = Prepare(code.getCode());
    assert(program->gathers == 1);
    std::array<u32, 4> fused{11, 22, 33, 44}, reference = fused;
    volatile size_t op = 0;
    Execute(*program, reference.data(), reference.data(), false, op);
    Execute(*program, fused.data(), fused.data(), true, op);
    assert(fused == reference && fused[1] == 11 && fused[2] == 11);
}

void TestFaultRecovery(bool contiguous) {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* src = static_cast<u32*>(mmap(nullptr, page * 2, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(src != MAP_FAILED);
    src[page / 4 - 1] = 7;
    src[page / 4] = 13;
    assert(mprotect(src + page / 4, page, PROT_NONE) == 0);
    static Xbyak::CodeGenerator scatter_code, contiguous_code;
    auto& code = contiguous ? contiguous_code : scatter_code;
    code.mov(code.r10d, code.dword[code.rdi]);
    code.mov(code.dword[code.rsi], code.r10d);
    code.mov(code.r10d, code.dword[code.rdi + 4]);
    code.mov(code.dword[code.rsi + (contiguous ? 4 : 12)], code.r10d);
    code.ret();
    auto walker = code.getCode<PFN_SrtWalker>();
    auto program = Prepare(reinterpret_cast<const u8*>(walker));
    assert(contiguous ? program->copies == 1 : program->gathers == 1);
    std::array<u32, 4> dst{};
    const size_t target = contiguous ? 1 : 3;
    assert(RunSrtWalkerInterpreted(walker, src + page / 4 - 1, dst.data()));
    assert(dst[0] == 7 && dst[target] == 0);
    assert(mprotect(src + page / 4, page, PROT_READ | PROT_WRITE) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    assert(RunSrtWalkerInterpreted(walker, src + page / 4 - 1, dst.data()));
    assert(dst[0] == 7 && dst[target] == 13);
    assert(munmap(src, page * 2) == 0);
}
}

int main() {
    struct sigaction action{};
    action.sa_handler = RecoverFault;
    action.sa_flags = SA_NODEFER;
    sigemptyset(&action.sa_mask);
    assert(sigaction(SIGSEGV, &action, nullptr) == 0);
    assert(sigaction(SIGBUS, &action, nullptr) == 0);
    // Keep walker code addresses distinct: the runtime caches programs by code address.
    TestGather();
    TestAliasing();
    TestFaultRecovery(false);
    TestFaultRecovery(true);
    std::puts("SRT scattered and contiguous copies, concurrent walks and fault expiry passed");
}
