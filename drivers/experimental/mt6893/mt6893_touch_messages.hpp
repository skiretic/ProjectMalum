// SPDX-License-Identifier: MIT
#pragma once
/* All that is ever sent to the touchscreen's chip: seven messages. mt6893_i2c.cpp refuses any other on I2C0, because commands from
 * A0 on overwrite the chip's firmware over the same wires. mt6893_touch_proto.hpp says what they mean, and where that is from. */

#include <stdint.h>

namespace malum::mt6893_touch {

inline constexpr uint8_t kChipAddress = 0x1Au;
inline constexpr uint8_t kInfoStart[] = {0xD1u, 0x01u}, kInfoEnd[] = {0xD1u, 0x09u};
inline constexpr uint8_t kCheckRegister[] = {0xD1u, 0xFCu}, kVersionRegister[] = {0xD2u, 0x08u};
inline constexpr uint8_t kFrameRegister[] = {0xD0u, 0x00u}, kMoreFingers[] = {0xD0u, 0x07u},
                         kAcknowledge[] = {0xD0u, 0x00u, 0xABu};

inline constexpr bool write_allowed(const uint8_t *data, uint32_t length) noexcept {
    const auto is = [&](const uint8_t *allowed, uint32_t bytes) {
        if (length != bytes) return false;
        for (uint32_t i = 0u; i < bytes; ++i)
            if (data[i] != allowed[i]) return false;
        return true;
    };
    return is(kInfoStart, 2u) || is(kInfoEnd, 2u) || is(kCheckRegister, 2u) || is(kVersionRegister, 2u) ||
           is(kFrameRegister, 2u) || is(kMoreFingers, 2u) || is(kAcknowledge, 3u);
}

} // namespace malum::mt6893_touch
