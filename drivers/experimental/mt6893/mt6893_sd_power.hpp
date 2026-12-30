// SPDX-License-Identifier: MIT
#pragma once
/* Clocks, pins and card power of the MT6893 microSD slot (mt6893_sd_power.cpp). Not thread-safe: the MSDC driver
 * calls all of this under its own lock. */

#include <stdint.h>

namespace malum::mt6893_sd {

/* Map the clock and GPIO blocks, start MSDC1's clocks and return its source clock in Hz. 0 = failure, logged. */
uint32_t start_clocks() noexcept;
/* Everything that the controller's clock depends on. After start_clocks(). */
void log_clocks(const char *when) noexcept;

/* The source gate must be closed while the MSDC clock divider changes. */
void gate_source(bool running) noexcept;

/* The SD pins with 8 mA, which SDR104 needs, or again as Linux had set them. False if it did not take. */
bool drive_strongly(bool strong) noexcept;

bool pins_ready() noexcept;
bool card_present() noexcept;

/* Switch both card supplies off and on again, with 3.3 V signalling. Leaves the card in its power-on state. */
bool power_cycle_card() noexcept;

/* The middle of the switch to 1.8 V signalling: the card has agreed (CMD11), and its clock is off. Only
 * power_cycle_card() goes back to 3.3 V. */
bool signal_1v8() noexcept;

/* The touchscreen's supply: 2.8 V and on. Writes nothing if it is, as after Linux. Waits for the chip's start if it was not.
 * May be called at any time from a thread. False: it is not known to be on. */
bool supply_touchscreen() noexcept;

/* State of the USB port's supplies in the same chip, for the log. Reads only. */
struct PortPower {
    uint8_t charger_control; /* bit 0: the boost converter drives 5 V out of the port */
    uint8_t charger_status;
    uint8_t status; /* USB-C port controller, POWER_STATUS */
    uint8_t fault;
    bool boost_on() const noexcept { return (charger_control & 1u) != 0u; }
    bool vbus_present() const noexcept { return (status & 4u) != 0u; }
    bool sinking() const noexcept { return (status & 1u) != 0u; }
    bool sourcing() const noexcept { return (status & 0x10u) != 0u; }
};
/* May be called at any time from a thread, unlike the functions above. */
/* `quiet` keeps a failure out of the log. */
bool read_port_power(PortPower &power, bool quiet) noexcept;

} // namespace malum::mt6893_sd
