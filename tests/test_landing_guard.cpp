// SPDX-License-Identifier: GPL-2.0-or-later
#include "../gpu/shadps4/video_core/buffer_cache/landing_guard.h"
#include <array>
#include <cassert>

int main() {
    using VideoCore::FirstLandingConflict;
    using Bytes = std::array<std::uint8_t, 8>;
    Bytes expected{};
    const Bytes now{0, 1, 0, 0, 7, 8, 9, 10};
    const Bytes gpu{1, 1, 0, 0, 1, 1, 1, 1};
    // Every byte of the first word individually matches the original or GPU.
    // The word as a whole matches neither. A later forced word must still land.
    const std::array<std::uint8_t, 2> force{0, 1};
    assert(FirstLandingConflict(0, expected, now, gpu, force) == 0);
    assert((expected == Bytes{0, 0, 0, 0, 7, 8, 9, 10}));
    assert(FirstLandingConflict(0, expected, expected, gpu, {}) == 8);
    assert(FirstLandingConflict(0, expected, gpu, gpu, {}) == 8);

    for (std::size_t offset = 0; offset < 4; ++offset) {
        for (std::size_t size = 1; size <= 8; ++size) {
            for (std::size_t i = 0; i < size; ++i) {
                Bytes before{}, guest{};
                guest[i] = 2;
                const auto start = (offset + i) & ~std::size_t{3};
                const auto unit = start >= offset && start + 4 <= offset + size ? start - offset : i;
                assert(FirstLandingConflict(offset, std::span{before}.first(size),
                                            guest, gpu, {}) == unit);
            }
        }
    }
}
