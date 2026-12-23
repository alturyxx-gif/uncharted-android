// SPDX-License-Identifier: GPL-2.0-or-later
// Synthetic 54-dword scattered resource walker; see the renderer optimization progress log.
#define BB_SRT_INTERP_TEST
#ifndef SRT_SOURCE
#define SRT_SOURCE "shader_recompiler/ir/passes/srt_interp.cpp"
#endif
#include SRT_SOURCE
#include <xbyak/xbyak.h>
#include <barrier>
#include <cassert>
#include <thread>

extern "C" {
__thread sigjmp_buf* runtime_fault_recover = nullptr;
}

int main() {
    Xbyak::CodeGenerator code;
    for (int i = 0; i < 54; ++i) {
        const int from = (i * 17 % 67) * 4;
        code.mov(code.r10d, code.dword[code.rdi + from]);
        code.mov(code.dword[code.rsi + i * 4], code.r10d);
    }
    code.ret();
    auto walker = code.getCode<Shader::PFN_SrtWalker>();
    std::array<u32, 67> input{};
    for (u32 i = 0; i < input.size(); ++i) {
        input[i] = i + 1;
    }
    std::array<u32, 54> output{};
    assert(Shader::RunSrtWalkerInterpreted(walker, input.data(), output.data()));
    for (int i = 0; i < 54; ++i) {
        assert(output[i] == input[i * 17 % 67]);
    }
    // Report wall-clock aggregate throughput, including interpreter dispatch, cache lookup
    // and fault-handler setup. Every thread uses its own destination and validates its result.
    constexpr int iterations = 200'000;
    for (int workers : {1, 4}) {
        for (int round = 0; round < 5; ++round) {
            std::barrier start(workers + 1), finish(workers + 1);
            std::vector<std::thread> threads;
            for (int t = 0; t < workers; ++t) {
                threads.emplace_back([&] {
                    std::array<u32, 54> result{};
                    start.arrive_and_wait();
                    for (int i = 0; i < iterations; ++i) {
                        Shader::RunSrtWalkerInterpreted(walker, input.data(), result.data());
                    }
                    finish.arrive_and_wait();
                    assert(result == output);
                });
            }
            const auto t0 = std::chrono::steady_clock::now();
            start.arrive_and_wait();
            finish.arrive_and_wait();
            const double ns = std::chrono::duration<double, std::nano>(
                std::chrono::steady_clock::now() - t0).count();
            for (auto& thread : threads) {
                thread.join();
            }
            std::printf("%d threads %.2f ns/walk aggregate\n", workers,
                        ns / (iterations * workers));
        }
    }
}
