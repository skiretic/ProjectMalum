// SPDX-License-Identifier: MIT
#pragma once
/* The hands-on audio test, in place of the audio device. */
#include <stdint.h>

namespace malum::mt6893_audio::test {

bool start(uint32_t number, bool real, uint32_t cap) noexcept;

} // namespace malum::mt6893_audio::test
