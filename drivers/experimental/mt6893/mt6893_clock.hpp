// SPDX-License-Identifier: MIT
#pragma once
/* The CPU's clocks (mt6893_clock.cpp). */

#include <stdint.h>

namespace malum::mt6893_clock {

/* Off without malum_cpu=1: the clocks then stay where the loader put them. */
void start() noexcept;

/* Every cluster back to the row it started with, and none leaves it again before the next start. Takes no lock and does
 * not wait: for a power off, a halt or a panic. */
void to_start_rows() noexcept;

/* For the thread that watches the temperatures (mt6893_safety.hpp, ClockDriver): is the clocks' own thread alive? If not,
 * to_start_rows(), and false once the cores are no longer fast. */
bool check(uint64_t now_us) noexcept;

/* For the load test. */
struct State {
    bool runs;           /* there is a driver, and it has not given up */
    bool simulated;      /* nothing real has a clock */
    bool at_top;         /* every allowed cluster */
    uint32_t why;        /* Why, of the last decision */
    uint32_t mhz[3];     /* what the firmware was asked for, by cluster */
    uint32_t settled_ms; /* for how long nothing has changed */
};
State state() noexcept;
/* The clocks that the firmware reports now, by cluster. False: unknown, or simulated. */
bool now_mhz(uint32_t (&mhz)[3]) noexcept;
/* Clusters that may leave their start rows, one bit each. All of them, unless somebody says otherwise. */
void allow(uint32_t clusters) noexcept;

} // namespace malum::mt6893_clock
