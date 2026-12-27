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

/* macOS gives up on a controller that refuses any of the settings it writes at the start, also two that a controller may
 * leave out: 0x0C2C, what to do in hold mode, which newer versions of the specification no longer have, and 0x0C5B, whether
 * damaged voice packets are marked. The MT6635 knows neither. If `event` is such a refusal, `out` gets the answer that lets
 * macOS go on. Nothing but voice loses by it. */
inline constexpr uint32_t kSettledBytes = 7u;
inline bool settle_refusal(const uint8_t *event, uint32_t bytes, uint8_t (&out)[kSettledBytes]) noexcept {
    constexpr uint8_t kUnknown = 1u;
    if (bytes != 7u || event[0] != 4u) return false;
    const bool status = event[1] == 0x0fu && event[2] == 4u && event[3] == kUnknown;
    const bool complete = event[1] == 0x0eu && event[2] == 4u && event[6] == kUnknown;
    if (!status && !complete) return false;
    const uint8_t *const opcode = event + (status ? 5 : 4);
    if (opcode[1] != 0x0cu || (opcode[0] != 0x2cu && opcode[0] != 0x5bu)) return false;
    out[0] = 4u;
    out[1] = 0x0eu;
    out[2] = 4u;
    out[3] = event[status ? 4 : 3];
    out[4] = opcode[0];
    out[5] = opcode[1];
    out[6] = 0u;
    return true;
}

} // namespace malum::bt
