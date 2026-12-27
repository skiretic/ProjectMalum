#pragma once
/* Fan, temperature and battery watch of the Retroid Pocket 4 Pro (mt6893_safety.cpp). */

#include <stdint.h>

namespace malum::mt6893_safety {

/* First thing of the kext: fan to full speed, speaker amplifiers off, then the watching thread. Does nothing without the
 * device tree node that malum-boot/mt6893/pack.py adds. */
void start() noexcept;

/* Switch both speaker amplifiers off and read back that they are. True also where there are none (QEMU). */
bool amplifiers_off(uint32_t wait_ms) noexcept;

/* What the thread knew last, for mt6893_load.cpp. The parts may be a sample apart. */
inline constexpr int32_t kNoReading = INT32_MIN;
struct Reading {
    bool protects; /* it watches, may power off, and may use the whole fan */
    bool stopping, soc_ok, board_ok, exact;
    int32_t soc_mc, board_mc, mv, ma;
    int32_t cpu_mc[8]; /* the big cores, then the little ones; kNoReading */
    uint32_t duty;
    uint32_t at_ms, now_ms; /* when, and what the same clock says now */
};
Reading last_reading() noexcept;

} // namespace malum::mt6893_safety
