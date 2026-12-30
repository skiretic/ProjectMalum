// SPDX-License-Identifier: MIT
#pragma once
/* The touchscreen (mt6893_touch.cpp) and the volume keys (mt6893_buttons.cpp). */
#include <stdint.h>

namespace malum::mt6893_touch {

void start() noexcept;
/* Before a halt or restart: ends its use of the I2C bus and its DMA. True: it is idle. */
bool quiesce(uint32_t wait_ms) noexcept;
/* QEMU, with pack.py --pad-test: what the gamepad's link carries for the other two, commands of its test only. */
inline constexpr uint8_t kTestTouch = 0x10u, kTestKeys = 0x11u;
void test_input(uint8_t command, const uint8_t *payload, uint32_t length) noexcept;
/* The frame, or the key register, of the last such command. The frame's bytes; 0 if there was no new one. */
uint32_t take_test_touch(uint8_t (&frame)[28]) noexcept;
uint32_t test_keys() noexcept;

} // namespace malum::mt6893_touch

namespace malum::mt6893_buttons {
void start() noexcept;
} // namespace malum::mt6893_buttons
