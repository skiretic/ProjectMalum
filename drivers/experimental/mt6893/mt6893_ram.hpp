// SPDX-License-Identifier: MIT
#pragma once
/* The pieces of memory that macOS has on the MT6893, and a test of them: mt6893_ram.cpp. */

#include <stdint.h>

namespace malum::mt6893_ram {

inline constexpr uint32_t kPiecesMax = 16u;

struct Piece {
    uint64_t at, size;
};

/* The piece with this address, or count. */
constexpr uint32_t piece_of(const Piece *pieces, uint32_t count, uint64_t pa) noexcept {
    for (uint32_t i = 0u; i < count; ++i)
        if (pa >= pieces[i].at && pa - pieces[i].at < pieces[i].size) return i;
    return count;
}

/* What the test writes to a word: different for each address, and with bits of both kinds everywhere. */
constexpr uint64_t expected(uint64_t pa, uint64_t flip) noexcept {
    return (pa * 0x9E3779B97F4A7C15ull) ^ flip;
}

void start() noexcept;

} // namespace malum::mt6893_ram
