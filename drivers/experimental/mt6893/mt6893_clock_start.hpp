// SPDX-License-Identifier: MIT
#pragma once
/* Starts the CPU clock firmware when nobody did before: only after a start without Linux (mt6893_clock_start.cpp).
 * Sources of the table and of the bus's rows: mt6893_clock_start.cpp. */

#include <stdint.h>

namespace malum::mt6893_clock_start {

/* One word for each row, the fastest first: MHz in the lower half, the supply in 6.25 mV steps in the upper one. The chip
 * maker's own table for this class of the chip. mt6893_voltage.hpp works out lower voltages for the single chip. */
inline constexpr uint32_t kDomains = 4u, kTableRows = 16u; /* A55, A78, fast A78, the bus between them */
inline constexpr uint32_t row_word(uint32_t mhz, uint32_t steps) noexcept {
    return steps << 16 | mhz;
}
inline constexpr uint32_t kTable[kDomains][kTableRows] = {
    {row_word(2000, 160), row_word(1800, 152), row_word(1725, 149), row_word(1625, 145), row_word(1525, 141),
     row_word(1450, 138), row_word(1350, 134), row_word(1250, 130), row_word(1075, 123), row_word(1000, 120),
     row_word(925, 117), row_word(850, 114), row_word(750, 110), row_word(675, 107), row_word(600, 104),
     row_word(500, 104)},
    {row_word(2600, 168), row_word(2507, 165), row_word(2354, 160), row_word(2200, 155), row_word(1985, 147),
     row_word(1855, 143), row_word(1740, 139), row_word(1624, 135), row_word(1537, 133), row_word(1451, 130),
     row_word(1335, 126), row_word(1162, 120), row_word(1046, 116), row_word(902, 111), row_word(700, 104),
     row_word(437, 104)},
    {row_word(2600, 168), row_word(2529, 165), row_word(2410, 161), row_word(2292, 157), row_word(2127, 151),
     row_word(2032, 148), row_word(1938, 144), row_word(1820, 140), row_word(1745, 137), row_word(1632, 133),
     row_word(1482, 128), row_word(1370, 124), row_word(1258, 120), row_word(1108, 116), row_word(921, 111),
     row_word(659, 104)},
    {row_word(1700, 160), row_word(1540, 160), row_word(1400, 160), row_word(1322, 155), row_word(1288, 152),
     row_word(1255, 150), row_word(1182, 145), row_word(1092, 139), row_word(1021, 134), row_word(949, 130),
     row_word(895, 126), row_word(824, 121), row_word(770, 118), row_word(716, 115), row_word(627, 110),
     row_word(520, 104)}};
/* What the PLL is divided by: 1 up to the first of the two rows, 2 up to the second, then 4. */
inline constexpr uint32_t kDivider[kDomains][2] = {{4u, 13u}, {8u, 14u}, {10u, 15u}, {1u, 13u}};
/* The bus's row, which the firmware picks itself: a digit for each row of the faster A78 cluster, the first one on the left, in
 * the line of the A55's row. Two halves, for a slow and a fast bus: on the device, without anybody choosing, it is the
 * second half (all 18875 entries of the firmware's own log). The bus and the A55 have one supply, which gets what the higher
 * of the two needs. */
inline constexpr uint64_t kBusRows[32] = {
    0x4566788888888888, 0x4566789AAAAAAAAA, 0x4566789AAAAAAAAA, 0x4566789AABBBBBBB, 0x4566789AABCCCCCC,
    0x4566789AABDDDDDD, 0x4566789AABDDDDDD, 0x4566789AABDDEEEE, 0x4566789AABDDEFFF, 0x4566789AABDDEFFF,
    0x4566789AABDDEFFF, 0x4566789AABDDEFFF, 0x4566789AABDDEFFF, 0x4566789AABDDEFFF, 0x4566789AABDDEFFF,
    0x4566789AABDDEFFF, 0x0001122222222222, 0x0001123455555555, 0x0001123456666666, 0x0001123456666666,
    0x0001123456777777, 0x0001123456888888, 0x0001123456899999, 0x000112345689AAAA, 0x000112345689ACCC,
    0x000112345689ACDD, 0x000112345689ACEE, 0x000112345689ACEE, 0x000112345689ACEF, 0x000112345689ACEF,
    0x000112345689ACEF, 0x000112345689ACEF};

inline constexpr uint32_t kHighestSteps = 168u; /* 1.05 V */
constexpr bool table_falls() noexcept {
    for (const auto &domain : kTable)
        for (uint32_t r = 0u; r < kTableRows; ++r) {
            const uint32_t mhz = domain[r] & 0xFFFFu, steps = domain[r] >> 16;
            if (steps > kHighestSteps || steps < 104u) return false;
            if (r != 0u && (mhz >= (domain[r - 1u] & 0xFFFFu) || steps > domain[r - 1u] >> 16)) return false;
        }
    return true;
}
static_assert(table_falls());

/* The supplies alone, in steps: the clocks of kTable never change. */
struct Volts {
    uint8_t steps[kDomains][kTableRows];
};
constexpr Volts stock_volts() noexcept {
    Volts v = {};
    for (uint32_t d = 0u; d < kDomains; ++d)
        for (uint32_t r = 0u; r < kTableRows; ++r)
            v.steps[d][r] = static_cast<uint8_t>(kTable[d][r] >> 16);
    return v;
}
inline constexpr Volts kStock = stock_volts();

/* The bus's row in the table that the firmware gets. A row that needs more than `most` steps gives way to the first one that
 * does not: clock and voltage of a row always stay together. */
inline constexpr uint32_t bus_row(uint32_t line, uint32_t column, uint32_t most,
                                  const Volts &volts = kStock) noexcept {
    uint32_t row = static_cast<uint32_t>(kBusRows[line] >> (60u - 4u * column)) & 15u;
    while (row < kTableRows - 1u && volts.steps[3][row] > most)
        ++row;
    return row;
}

/* In mV, malum_cpu_mv. No row above it is asked for, and the bus gets none. The default is the maker's own limit. */
inline constexpr uint32_t kLeastMv = 850u, kMostMv = 1050u;

enum class Outcome : uint8_t {
    NotOurs, /* Linux was here, or nobody asked for clocks: nothing was touched */
    Started,
    Refused, /* before the firmware took over: the clocks are the bootloader's */
    Failed   /* after that */
};

/* Before the GPU's driver, which uses the same way to the power chip. Takes a few ms, and never more than about 10 s. */
void run() noexcept;
Outcome outcome() noexcept;
const char *why() noexcept; /* Refused, Failed */
/* Started: the highest supply that a row may get, in steps of 6.25 mV. */
uint32_t most_steps() noexcept;
/* Started: a log line with the supply that the A55 and the bus share. */
void print_shared_supply() noexcept;
/* Started: null, or what is wrong with the supplies that the firmware reports. `settled`: no row has changed lately. */
const char *wrong_supplies(bool settled) noexcept;

} // namespace malum::mt6893_clock_start
