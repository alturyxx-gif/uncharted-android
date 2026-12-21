// SPDX-License-Identifier: GPL-2.0-or-later
// The cost of a small register packet in ApplyGraphicsRegisterPacket: the register copy and
// dirty mark (as liverpool.cpp and regs.h do them) against the checksum (reg_checksum.h), one
// and two words a round. Synthetic SetContextReg packets; best of 9 runs, ns per packet.
//
//   c++ -std=c++20 -O3 -I gpu/shadps4 tests/bench_reg_checksum.cpp -o /tmp/bench-reg-checksum

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "video_core/amdgpu/reg_checksum.h"

namespace {
constexpr u32 NumRegs = 0xD000, BlockWords = 32;
constexpr u32 NumWords = (NumRegs / BlockWords + 63) / 64;
struct Dirty { // RegDirty::Mark
    std::array<u64, NumWords> blocks{};
    void Mark(u32 word, u32 count) {
        if (count == 0 || word >= NumRegs) {
            return;
        }
        const u32 last = std::min(word + count, NumRegs) - 1;
        for (u32 b = word / BlockWords; b <= last / BlockWords; ++b) {
            blocks[b / 64] |= u64(1) << (b % 64);
        }
    }
};
std::array<u32, NumRegs> regs;
volatile u64 sink;
} // namespace

int main() {
    std::mt19937 rng{1};
    for (const u32 words : {3u, 4u, 6u, 10u, 18u}) { // header, offset, 1-16 registers
        std::vector<u32> stream, packets;
        for (int p = 0; p < 4096; ++p) {
            packets.push_back(u32(stream.size()));
            stream.push_back(0xC0006900u | ((words - 2) << 16));
            stream.push_back(rng() % 0x300);
            for (u32 k = 2; k < words; ++k) {
                stream.push_back(rng());
            }
        }
        const auto run = [&](bool copy, int checksum) {
            Dirty dirty;
            u64 c = 0;
            const auto start = std::chrono::steady_clock::now();
            for (int r = 0; r < 200; ++r) {
                for (const u32 at : packets) {
                    const u32* packet = stream.data() + at;
                    const u32 reg = 0xA000 + packet[1];
                    if (copy) {
                        std::memcpy(&regs[reg], packet + 2, (words - 2) * sizeof(u32));
                        dirty.Mark(reg, words - 2);
                    }
                    if (checksum == 1) {
                        c = AmdGpu::RegChecksumOneWord(c, packet, words);
                    } else if (checksum == 2) {
                        c = AmdGpu::RegChecksumTwoWords(c, packet, words);
                    }
                }
            }
            sink = c + dirty.blocks[3];
            return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() -
                                                            start)
                       .count() /
                   (200.0 * double(packets.size()));
        };
        double best[4] = {1e9, 1e9, 1e9, 1e9};
        for (int rep = 0; rep < 9; ++rep) {
            best[0] = std::min(best[0], run(true, 0));
            best[1] = std::min(best[1], run(false, 1));
            best[2] = std::min(best[2], run(true, 1));
            best[3] = std::min(best[3], run(true, 2));
        }
        std::printf("%2u words: copy+mark %.2f ns, checksum %.2f ns, both %.2f ns, both with two "
                    "words a round %.2f ns\n",
                    words, best[0], best[1], best[2], best[3]);
    }
    return 0;
}
