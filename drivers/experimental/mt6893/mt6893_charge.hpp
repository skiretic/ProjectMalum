// SPDX-License-Identifier: MIT
#pragma once
/* The supply of the Retroid Pocket 4 Pro and its battery's level (mt6893_charge.cpp). */

#include <stdint.h>

namespace malum::mt6893_charge {

/* Does nothing without the boot-arg malum_charge. */
void start() noexcept;

/* The input back to what any supply can give, and no more changes. For the last steps of a halt or restart: waits at most
 * `wait_ms` for the bus. True if there was nothing to do, too. */
bool quiesce(uint32_t wait_ms) noexcept;

} // namespace malum::mt6893_charge
