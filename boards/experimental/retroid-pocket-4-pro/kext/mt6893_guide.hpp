// SPDX-License-Identifier: MIT
#pragma once
/* The hands-on input test, malum_input_guide=1 for keyboard and gamepad, 2 for volume keys, touchscreen and the pad's directions. The drivers pass on what arrives only while it runs. */
#include <stdint.h>

namespace malum::mt6893_guide {

bool enabled() noexcept;
/* Prints a text in large letters: capital letters and spaces, up to about 15. */
void banner(const char *text) noexcept;
void keyboard_key(char letter) noexcept; /* 'A' to 'Z', or 0 for another key */
void pad_report(uint32_t held, uint32_t pressed, const uint8_t *keys, uint32_t key_count, int32_t x,
                int32_t y, int32_t up, int32_t right) noexcept;
/* A touch report's bits, and its position from 0 to 32767. */
void touch_report(uint8_t bits, int32_t x, int32_t y) noexcept;
void volume_keys(uint8_t bits) noexcept;
void start() noexcept;

} // namespace malum::mt6893_guide
