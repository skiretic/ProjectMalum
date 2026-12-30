// SPDX-License-Identifier: MIT
/* The host behind the simulated access points: just enough IPv4 for an address and a ping. */
#include "wifi_sim_ap.hpp"

#include "vma2_kpi.hpp"

namespace malum::wifi_native::sim {
namespace {

constexpr unsigned kEthernet = 14, kIp = 20, kUdp = 8;
constexpr unsigned kBootp = 236; // Up to the options, which begin with a magic number.

void store_be16(uint8_t *out, unsigned value) noexcept {
    out[0] = static_cast<uint8_t>(value >> 8);
    out[1] = static_cast<uint8_t>(value);
}

uint16_t checksum(const uint8_t *bytes, size_t count) noexcept {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < count; i += 2)
        sum += net_u16(bytes + i);
    if (count & 1) sum += static_cast<uint32_t>(bytes[count - 1]) << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
}

void write_ethernet(const uint8_t *to, const uint8_t *from, uint16_t type, uint8_t *out) noexcept {
    mem_copy(out, to, 6);
    mem_copy(out + 6, from, 6);
    store_be16(out + 12, type);
}

void write_ip(uint8_t *ip, unsigned bytes, uint8_t protocol, const uint8_t *to) noexcept {
    mem_zero(ip, kIp);
    ip[0] = 0x45;
    store_be16(ip + 2, bytes);
    ip[8] = 64;
    ip[9] = protocol;
    mem_copy(ip + 12, kSimHostIp, 4);
    mem_copy(ip + 16, to, 4);
    store_be16(ip + 10, checksum(ip, kIp));
}

unsigned arp_reply(ByteView frame, const uint8_t *mac, uint8_t *out) noexcept {
    const auto *arp = frame.bytes + kEthernet;
    if (frame.count < kEthernet + 28u || net_u16(arp + 6) != 1 || !same_bytes(arp + 24, kSimHostIp, 4))
        return 0;
    write_ethernet(frame.bytes + 6, mac, 0x0806, out);
    auto *reply = out + kEthernet;
    mem_copy(reply, arp, 6);
    store_be16(reply + 6, 2);
    mem_copy(reply + 8, mac, 6);
    mem_copy(reply + 14, kSimHostIp, 4);
    mem_copy(reply + 18, arp + 8, 10);
    return kEthernet + 28;
}

unsigned ping_reply(const uint8_t *to, const uint8_t *ip, unsigned bytes, const uint8_t *mac,
                    uint8_t *out) noexcept {
    if (ip[kIp] != 8 || !same_bytes(ip + 16, kSimHostIp, 4)) return 0;
    const unsigned length = bytes - kIp;
    write_ethernet(to, mac, 0x0800, out);
    write_ip(out + kEthernet, bytes, 1, ip + 12);
    auto *icmp = out + kEthernet + kIp;
    mem_copy(icmp, ip + kIp, length);
    icmp[0] = 0;
    store_be16(icmp + 2, 0);
    store_be16(icmp + 2, checksum(icmp, length));
    return kEthernet + bytes;
}

// 1 discover, 3 request.
uint8_t dhcp_type(ByteView options) noexcept {
    while (options.count >= 3 && options.bytes[0] != 255) {
        if (options.bytes[0] == 53) return options.bytes[2];
        const size_t length = options.bytes[0] ? 2u + options.bytes[1] : 1u;
        if (length > options.count) break;
        options.bytes += length;
        options.count -= length;
    }
    return 0;
}

unsigned dhcp_reply(const uint8_t *ip, unsigned bytes, const uint8_t *mac, uint8_t *out) noexcept {
    // Offer or acknowledge; server 10.77.0.1, one hour, netmask, router.
    static constexpr uint8_t kOptions[]{0x63, 0x82, 0x53, 0x63, 53, 1,  2,  54, 4, 10, 77,
                                        0,    1,    51,   4,    0,  0,  14, 16, 1, 4,  255,
                                        255,  255,  0,    3,    4,  10, 77, 0,  1, 255};
    const auto *udp = ip + kIp, *request = udp + kUdp;
    const unsigned options = kIp + kUdp + kBootp + 4;
    if (bytes < options || net_u16(udp + 2) != 67 || request[0] != 1 || request[2] != 6) return 0;
    const uint8_t type = dhcp_type({ip + options, bytes - options});
    if (type != 1 && type != 3) return 0;
    write_ethernet(request + 28, mac, 0x0800, out);
    auto *header = out + kEthernet + kIp, *reply = header + kUdp;
    const unsigned length = kUdp + kBootp + sizeof(kOptions);
    mem_zero(header, kUdp + kBootp);
    store_be16(header, 67);
    store_be16(header + 2, 68);
    store_be16(header + 4, length); // The checksum stays 0: not used.
    mem_copy(reply, request, 8);
    reply[0] = 2;
    reply[3] = 0;
    mem_copy(reply + 10, request + 10, 2);
    mem_copy(reply + 16, kSimStationIp, 4);
    mem_copy(reply + 20, kSimHostIp, 4);
    mem_copy(reply + 28, request + 28, 16);
    mem_copy(reply + kBootp, kOptions, sizeof(kOptions));
    if (type == 3) reply[kBootp + 6] = 5;
    write_ip(out + kEthernet, kIp + length, 17, kSimStationIp);
    return kEthernet + kIp + length;
}

} // namespace

unsigned host_reply(ByteView frame, const uint8_t mac[6], uint8_t *out) noexcept {
    if (frame.count < kEthernet || frame.count > kStationFrameMax) return 0;
    if (net_u16(frame.bytes + 12) == 0x0806) return arp_reply(frame, mac, out);
    const auto *ip = frame.bytes + kEthernet;
    if (net_u16(frame.bytes + 12) != 0x0800 || frame.count < kEthernet + kIp + 8u || ip[0] != 0x45) return 0;
    const unsigned bytes = net_u16(ip + 2);
    if (bytes < kIp + 8 || bytes > frame.count - kEthernet) return 0;
    if (ip[9] == 1) return ping_reply(frame.bytes + 6, ip, bytes, mac, out);
    return ip[9] == 17 ? dhcp_reply(ip, bytes, mac, out) : 0;
}

} // namespace malum::wifi_native::sim
