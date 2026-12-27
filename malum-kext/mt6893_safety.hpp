#pragma once
/* Fan, temperature and battery watch of the Retroid Pocket 4 Pro (mt6893_safety.cpp). */

#include <stdint.h>

namespace malum::mt6893_safety {

/* First thing of the kext: fan to full speed, speaker amplifiers off, then the watching thread. Does nothing without the
 * device tree node that malum-boot/mt6893/pack.py adds. */
void start() noexcept;

/* Switch both speaker amplifiers off and read back that they are. True also where there are none (QEMU). */
bool amplifiers_off(uint32_t wait_ms) noexcept;

} // namespace malum::mt6893_safety
