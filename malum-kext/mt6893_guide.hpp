#pragma once
/* The hands-on input test, malum_input_guide=1. The drivers pass on what arrives only while it runs. */
#include <stdint.h>

namespace malum::mt6893_guide {

bool enabled() noexcept;
void keyboard_key(char letter) noexcept; /* 'A' to 'Z', or 0 for another key */
void pad_report(uint32_t held, uint32_t pressed, const uint8_t *keys, uint32_t key_count, int32_t x,
                int32_t y, int32_t up, int32_t right) noexcept;
void start() noexcept;

} // namespace malum::mt6893_guide
