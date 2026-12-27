#pragma once
/* Fan, temperature and battery watch of the Retroid Pocket 4 Pro (mt6893_safety.cpp). */

#include <stdint.h>

namespace malum::mt6893_safety {

/* First thing of the kext: fan to full speed, speaker amplifiers off, then the watching thread. Does nothing without the
 * device tree node that malum-boot/mt6893/pack.py adds. */
void start() noexcept;

/* Switch both speaker amplifiers off and read back that they are. True also where there are none (QEMU).
 * `for_good`: nothing can switch them on again before the next boot, even if they do not answer now. */
bool amplifiers_off(uint32_t wait_ms, bool for_good) noexcept;

/* The last amplifiers_off() has read both back as off, so nobody will switch them off again without being asked. Before that
 * they must not be switched on: the watching thread keeps trying. Never true without the safety layer. */
bool amplifiers_confirmed() noexcept;

} // namespace malum::mt6893_safety
