#pragma once
/* The packets inside macOS's H4 byte stream, and the vendor commands that never reach a chip which is not Broadcom's.
 * No kernel calls: tests/bt_port_driver.cpp covers it on the host. */
#include <stdint.h>

#include "bt_radio.hpp"

namespace malum::bt {

inline constexpr uint32_t kBadPacket = ~0u;

/* The size of the packet that starts with `head`, of which `count` bytes are there. 0: more bytes are needed to tell.
 * kBadPacket: nothing starts like this, or it is longer than any packet may be. */
inline uint32_t packet_bytes(const uint8_t *head, uint32_t count) noexcept {
    if (!count) return 0u;
    uint32_t bytes = 0u;
    switch (head[0]) {
    case 1u:
    case 3u:
        if (count < 4u) return 0u;
        bytes = 4u + head[3];
        break;
    case 2u:
        if (count < 5u) return 0u;
        bytes = 5u + (head[3] | static_cast<uint32_t>(head[4]) << 8);
        break;
    default:
        return kBadPacket;
    }
    return bytes <= kMaxPacketBytes ? bytes : kBadPacket;
}

inline uint16_t command_opcode(const uint8_t *packet) noexcept {
    return static_cast<uint16_t>(packet[1] | packet[2] << 8);
}
inline bool vendor_command(const uint8_t *packet) noexcept {
    return packet[0] == 1u && command_opcode(packet) >= 0xfc00u;
}

/* bluetoothd's question for the chip and its firmware. The answer names the Broadcom chip that the Pi 5's port also
 * claims; bluetoothd and BlueTool then load nothing. */
inline constexpr uint16_t kChipQuery = 0xfc79u;

inline constexpr uint32_t kVendorAnswerMax = 13u;
/* The event that answers a vendor command. All but the chip question are "unknown command", which bluetoothd also gets
 * from a Broadcom chip for the functions that this chip lacks. */
inline uint32_t vendor_answer(const uint8_t *command, uint8_t (&out)[kVendorAnswerMax]) noexcept {
    const uint16_t opcode = command_opcode(command);
    out[0] = 4u;
    out[1] = 0x0eu;
    out[3] = 1u;
    out[4] = static_cast<uint8_t>(opcode);
    out[5] = static_cast<uint8_t>(opcode >> 8);
    if (opcode != kChipQuery) {
        out[2] = 4u;
        out[6] = 1u;
        return 7u;
    }
    out[2] = 10u;
    out[6] = 0u;
    out[7] = 0x5cu;
    for (uint32_t i = 8u; i < 13u; ++i)
        out[i] = 0u;
    return 13u;
}

} // namespace malum::bt
