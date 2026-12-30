// SPDX-License-Identifier: MIT
#pragma once
/* Notices a desktop that stands still for good, and brings it back (mt6893_unfreeze.cpp). */

#include <stdint.h>

namespace malum::mt6893_unfreeze {

/* malum_unfreeze=1: only says what it would do. 2: ends WindowServer, and restarts the Mac if that does not help. Else nothing. */
void start() noexcept;

/* What the drivers tell. None of these waits, and without start() they only count. */
int32_t opened() noexcept; /* a program opens the display, on its own thread; returns what closed() wants */
void closed(int32_t pid) noexcept;
void swapped() noexcept;                          /* it has sent a swap */
void pointer_to(uint32_t x, uint32_t y) noexcept; /* the touchscreen, 0 to 32767; one thread */
void pointer_by(int32_t dx, int32_t dy) noexcept; /* the gamepad's mouse; one thread */

} // namespace malum::mt6893_unfreeze
