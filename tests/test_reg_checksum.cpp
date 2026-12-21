// SPDX-License-Identifier: GPL-2.0-or-later
// The graphics-register checksum (reg_checksum.h): the one-word form is the checksum before
// 2026-12-21 bit for bit, and in the two-word form any single changed word, in any position of a
// packet of any length, changes the result. Synthetic data only.
//
//   c++ -std=c++20 -O2 -UNDEBUG -Wall -Wextra -Werror -I gpu/shadps4
//       tests/test_reg_checksum.cpp -o /tmp/reg-checksum-test && /tmp/reg-checksum-test

#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

#include "video_core/amdgpu/reg_checksum.h"

namespace {

// liverpool.cpp's HashRegisterPacket at da2f721.
u64 Previous(u64 checksum, const u32* words, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        checksum = (checksum ^ words[i]) * 0x9E3779B97F4A7C15ull;
        checksum ^= checksum >> 29;
    }
    return checksum;
}

} // namespace

int main() {
    std::mt19937_64 rng{42};
    std::vector<u32> words(64);
    u64 changed = 0;
    for (int trial = 0; trial < 20000; ++trial) {
        const u32 count = 1 + u32(rng() % 40);
        for (u32 i = 0; i < count; ++i) {
            words[i] = u32(rng());
        }
        const u64 state = rng();
        assert(AmdGpu::RegChecksumOneWord(state, words.data(), count) ==
               Previous(state, words.data(), count));
        const u64 two = AmdGpu::RegChecksumTwoWords(state, words.data(), count);
        // A different stream of packets folded after it keeps the difference: one changed word
        // in this packet, then the same following words.
        const u32 at = u32(rng() % count);
        const u32 flip = rng() % 2 ? u32(1) << (rng() % 32) : u32(rng() | 1);
        words[at] ^= flip;
        const u64 other = AmdGpu::RegChecksumTwoWords(state, words.data(), count);
        assert(other != two);
        std::vector<u32> tail(1 + rng() % 8);
        for (auto& w : tail) {
            w = u32(rng());
        }
        const u32 n = u32(tail.size());
        assert(AmdGpu::RegChecksumTwoWords(other, tail.data(), n) !=
               AmdGpu::RegChecksumTwoWords(two, tail.data(), n));
        words[at] ^= flip;
        ++changed;
    }
    // The odd last word is absorbed alone: [a, b, c] folds as [a, b] then [c]. In the stream
    // the packets' header words (opcode and count) tell such splits apart.
    const u32 abc[3] = {1, 2, 3};
    assert(AmdGpu::RegChecksumTwoWords(AmdGpu::RegChecksumTwoWords(7, abc, 2), abc + 2, 1) ==
           AmdGpu::RegChecksumTwoWords(7, abc, 3));
    // The default form is the two-word one unless BB_REG_CHECKSUM_WORDS=1.
    assert(AmdGpu::RegChecksum(7, abc, 3) == (AmdGpu::g_reg_checksum_one_word
                                                  ? AmdGpu::RegChecksumOneWord(7, abc, 3)
                                                  : AmdGpu::RegChecksumTwoWords(7, abc, 3)));
    std::printf("reg checksum: ok (%llu changed packets)\n", static_cast<unsigned long long>(changed));
    return 0;
}
