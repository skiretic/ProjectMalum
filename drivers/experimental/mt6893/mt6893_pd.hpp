// SPDX-License-Identifier: MIT
#pragma once
/* USB Power Delivery for the Retroid Pocket 4 Pro (mt6893_pd.cpp): 9 V from a supply that has them. */

#include <stdint.h>

#include "mt6893_charge_policy.hpp"

namespace malum::mt6893_pd {

struct Agreed {
    mt6893_charge::Talk talk = mt6893_charge::Talk::None;
    int32_t ma = 0;
};

/* Does nothing without the boot-arg malum_pd=1 and malum_charge=3. Before the charger's driver and the port's 5 V. */
void start() noexcept;
bool enabled() noexcept;
/* Both change only while the I2C bus of the port is held: ask with it held. active(): from the first look at a supply until it is
 * unplugged, also while a hard reset has its voltage away. The port must not give 5 V then. */
Agreed agreed() noexcept;
bool active() noexcept;
/* Before a halt or restart: asks for 5 V, and forces them if there is no answer. Ends within about `wait_ms`. True if the port has
 * 5 V or nothing. */
bool quiesce(uint32_t wait_ms) noexcept;
/* When there is no time: a hard reset, without waiting for what it does. */
void back_to_five(uint32_t wait_ms) noexcept;

} // namespace malum::mt6893_pd
