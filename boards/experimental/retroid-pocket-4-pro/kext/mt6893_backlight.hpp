// SPDX-License-Identifier: MIT
#pragma once
/* The panel's backlight, see mt6893_backlight.cpp. All of these do nothing while the driver is off. */

#include <stdint.h>

namespace malum::mt6893_backlight {

/* What tells macOS that this backlight belongs to this display. */
inline constexpr char kContainer[] = "4D4C4D00-6893-4B35-4244-4953504C4159";

void start() noexcept;
bool running() noexcept;
void set(uint64_t nits) noexcept; /* the bits of a double */
void set_power(bool on) noexcept; /* with the display's */
void panicked() noexcept;         /* makes the panel readable; takes no lock */

} // namespace malum::mt6893_backlight
