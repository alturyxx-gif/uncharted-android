// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace VideoCore {

// expected initially holds the guest snapshot from enqueue. Match the CAS units of
// runtime_memory_land_backing, including byte CAS at the unaligned edges. A pending
// copy overrides its words even when a conflict was already found elsewhere.
inline std::size_t FirstLandingConflict(std::uintptr_t target, std::span<std::uint8_t> expected,
                                        std::span<const std::uint8_t> now,
                                        std::span<const std::uint8_t> gpu,
                                        std::span<const std::uint8_t> force) {
    const auto size = expected.size();
    auto first = size;
    for (std::size_t i = 0; i < size;) {
        const std::size_t n = ((target + i) % 4 == 0 && size - i >= 4) ? 4 : 1;
        const auto word = ((target & 3) + i) / 4;
        if (word < force.size() && force[word]) {
            std::memcpy(expected.data() + i, now.data() + i, n);
        } else if (first == size && std::memcmp(now.data() + i, expected.data() + i, n) &&
                   std::memcmp(now.data() + i, gpu.data() + i, n)) {
            first = i;
        }
        i += n;
    }
    return first;
}

} // namespace VideoCore
