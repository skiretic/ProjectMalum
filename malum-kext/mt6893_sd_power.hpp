#pragma once
/* Clocks, pins and card power of the MT6893 microSD slot (mt6893_sd_power.cpp). Not thread-safe: the MSDC driver
 * calls all of this under its own lock. */

#include <stdint.h>

namespace malum::mt6893_sd {

/* Map the clock and GPIO blocks, start MSDC1's clocks and return its source clock in Hz. 0 = failure, logged. */
uint32_t start_clocks() noexcept;

/* The source gate must be closed while the MSDC clock divider changes. */
void gate_source(bool running) noexcept;

bool pins_ready() noexcept;
bool card_present() noexcept;

/* Switch both card supplies off and on again, with 3.3 V signalling. Leaves the card in its power-on state. */
bool power_cycle_card() noexcept;

/* The middle of the switch to 1.8 V signalling: the card has agreed (CMD11), and its clock is off. Only
 * power_cycle_card() goes back to 3.3 V. */
bool signal_1v8() noexcept;

} // namespace malum::mt6893_sd
