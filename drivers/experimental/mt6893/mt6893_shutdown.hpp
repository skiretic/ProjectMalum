// SPDX-License-Identifier: MIT
#pragma once
/* Orderly stop of the Retroid Pocket 4 Pro (mt6893_shutdown.cpp). */

#include <stdint.h>

namespace malum::mt6893_shutdown {

/* Ask XNU for a halt: programs end, file systems are unmounted, then stop_devices() runs and the firmware cuts the power.
 * If that takes longer than `grace_ms`, check_deadline() skips the rest and cuts the power. Only the first call counts;
 * it returns at once. `orderly` = false goes straight to the deadline, for tests. */
void power_off(const char *why, uint32_t grace_ms, bool orderly = true) noexcept;

/* At once, without stopping programs, file systems or devices: the chip would not survive the wait. */
void cut_power(const char *why) noexcept;

/* To be called about four times a second after power_off(). Does not return once the deadline has passed. */
void check_deadline() noexcept;

} // namespace malum::mt6893_shutdown
