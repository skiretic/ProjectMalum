// SPDX-License-Identifier: MIT
#pragma once
/* Fan, temperature and battery watch of the Retroid Pocket 4 Pro (mt6893_safety.cpp). */

#include <stdint.h>

namespace malum::mt6893_safety {

/* First thing of the kext: fan to full speed, speaker amplifiers off, then the watching thread. Does nothing without the
 * device tree node that boards/experimental/retroid-pocket-4-pro/boot/pack.py adds. */
void start() noexcept;

/* The first bootloader has started macOS, not Linux, so nobody has set up what the drivers else take over from Linux. After
 * start(). The boot-arg malum_no_linux=1 says so too, to try those steps after Linux. */
bool without_linux() noexcept;
/* The last look at the second charger, every 10 s, has found it off. */
bool second_charger_off() noexcept;
/* The same without that boot-arg: macOS came right after the bootloader: its fuse values are there, and no record of Linux. */
bool from_bootloader() noexcept;
/* The chip's class by those values, for mt6893_clock_start.cpp. 0: not known. */
uint32_t chip_class() noexcept;
/* The fuse words for the CPU's voltages (mt6893_voltage.hpp), only once: they are erased here. False: there are none. */
inline constexpr uint32_t kCpuFuses = 14u;
bool take_cpu_fuses(uint32_t (&words)[kCpuFuses]) noexcept;

/* Switch both speaker amplifiers off and read back that they are. True also where there are none (QEMU).
 * `for_good`: nothing can switch them on again before the next boot, even if they do not answer now. */
bool amplifiers_off(uint32_t wait_ms, bool for_good) noexcept;

/* The last amplifiers_off() has read both back as off, so nobody will switch them off again without being asked. Before that
 * they must not be switched on: the watching thread keeps trying. Never true without the safety layer. */
bool amplifiers_confirmed() noexcept;

/* What the thread knew last, for mt6893_load.cpp. The parts may be a sample apart. */
inline constexpr int32_t kNoReading = INT32_MIN;
struct Reading {
    bool protects; /* it watches, may power off, and may use the whole fan */
    bool stopping, soc_ok, board_ok, exact;
    int32_t soc_mc, board_mc, mv, ma;
    int32_t cpu_mc[8]; /* the big cores, then the little ones; kNoReading */
    int32_t gpu_mc[2]; /* the Mali's two; kNoReading */
    uint32_t duty;
    uint32_t at_ms, now_ms; /* when, and what the same clock says now */
    bool fast = false;      /* read with the clocks up: every 100 ms, and the fan does what the rules ask */
    int32_t min_mc = kNoReading; /* the coolest of cpu_mc, if all are there */
    bool battery_ok = false;     /* mv and ma are both known; otherwise either may be 0 */
    int32_t charge_uah = 0;      /* into the battery since the start, negative: out of it */
};
Reading last_reading() noexcept;

/* For a driver that raises the clocks of the cores. All of these neither lock nor wait.
 * clocks_up(true) asks for fast readings and the fan for them; the clocks may go up once Reading::fast says so. */
void clocks_up(bool up) noexcept;
/* In a panic, when nobody watches the temperatures any more: the fan as fast as it may. No lock, no wait, no log, and the
 * watching thread does not slow it down again. */
void panicked() noexcept;

/* A measuring program sets the fan, 30 to 100 %, and has to repeat that at least every kFanTestMs: after that the whole fan
 * runs until it answers again, or for kFanTestOverMs, then the rules apply. 0: back to the rules at once. Only with the clocks up,
 * and never against a sensor or a limit. */
inline constexpr uint32_t kFanTestMs = 10000u, kFanTestOverMs = 600000u;
bool test_fan(uint32_t percent) noexcept;

/* A test has ended: the watchdog resets the device after about that time and its own 31 s, as at the run limit. Nothing without one. */
void end_run(uint32_t seconds) noexcept;
/* With malum_safety=2, which only reports: from now on whatever would switch the power off ends the run instead. */
void stops_end_run() noexcept;

/* `check` is called at every look at the sensors, and false means that the clocks have been taken back: it ends clocks_up().
 * `to_start_rows` is called before every power off, halt and restart, maybe with interrupts off, and maybe
 * more than once. */
struct ClockDriver {
    bool (*check)(uint64_t now_us) noexcept;
    void (*to_start_rows)() noexcept;
    /* Do cores run faster than the start rows, by what the firmware says and not by what it was asked? */
    bool (*still_fast)() noexcept = nullptr;
    /* Has the driver taken the clocks back for good? Together with still_fast() the whole fan runs. */
    bool (*given_up)() noexcept = nullptr;
};
void set_clock_driver(const ClockDriver *driver) noexcept; /* it has to stay where it is */
void take_clocks_back() noexcept;                          /* to_start_rows(), if there is one */

} // namespace malum::mt6893_safety
