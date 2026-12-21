// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the running checksum of graphics-register packets (Liverpool::HashRegisterPacket). The
// GPU thread (stage A) and the draw-preparation workers fold the same packets into it with this
// one function; equal checksums at a draw mean equal register files. It is compared only between
// those threads at run time, never stored.
//
// Each round absorbs two words (the first in the low half), a lone last word a round of its own.
// One word a round made the checksum a chain of a multiply and two eors per word, which set the
// time of a register packet: on the PC the register copy and dirty marks ran under it, and with
// two words a round a 6-word packet (4 registers) costs 4.9-6.1 ns instead of 8.7-11.1, an
// 18-word one 16-17 instead of 32-33, a 3-word one 3.7-4.7 instead of 4.4-5.5
// (tests/bench_reg_checksum.cpp, 2026-12-21). A round is a bijection of the state for a given input and an injection of the
// input for a given state, as before: packet streams that differ in one round never collide.
// BB_REG_CHECKSUM_WORDS=1: one word a round, the previous checksum.

#pragma once

#include <cstdlib>
#include <cstring>

#include "common/types.h"

namespace AmdGpu {

inline u64 RegChecksumRound(u64 checksum, u64 input) {
    checksum = (checksum ^ input) * 0x9E3779B97F4A7C15ull;
    return checksum ^ (checksum >> 29);
}

inline u64 RegChecksumOneWord(u64 checksum, const u32* words, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        checksum = RegChecksumRound(checksum, words[i]);
    }
    return checksum;
}

inline u64 RegChecksumTwoWords(u64 checksum, const u32* words, u32 count) {
    u32 i = 0;
    for (; i + 2 <= count; i += 2) {
        u64 pair;
        std::memcpy(&pair, words + i, sizeof(pair)); // little-endian: words[i] in the low half
        checksum = RegChecksumRound(checksum, pair);
    }
    if (i < count) {
        checksum = RegChecksumRound(checksum, words[i]);
    }
    return checksum;
}

/// Read once, before any packet: every thread must fold with the same function.
inline const bool g_reg_checksum_one_word = [] {
    const char* env = std::getenv("BB_REG_CHECKSUM_WORDS");
    return env && env[0] == '1';
}();

inline u64 RegChecksum(u64 checksum, const u32* words, u32 count) {
    return g_reg_checksum_one_word ? RegChecksumOneWord(checksum, words, count)
                                   : RegChecksumTwoWords(checksum, words, count);
}

} // namespace AmdGpu
