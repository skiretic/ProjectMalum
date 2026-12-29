#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* 802.11 pieces that do not depend on the radio: byte order, information elements, RSN and channels. */

#include <stddef.h>
#include <stdint.h>

namespace malum::wifi_native {

constexpr uint32_t load_le32(const uint8_t *bytes) noexcept {
    return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
           (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
}

constexpr uint16_t load_le16(const uint8_t *bytes) noexcept {
    return static_cast<uint16_t>(bytes[0] | (static_cast<uint16_t>(bytes[1]) << 8));
}

constexpr void store_le16(uint8_t *bytes, uint16_t value) noexcept {
    bytes[0] = static_cast<uint8_t>(value);
    bytes[1] = static_cast<uint8_t>(value >> 8);
}

constexpr void store_le32(uint8_t *bytes, uint32_t value) noexcept {
    bytes[0] = static_cast<uint8_t>(value);
    bytes[1] = static_cast<uint8_t>(value >> 8);
    bytes[2] = static_cast<uint8_t>(value >> 16);
    bytes[3] = static_cast<uint8_t>(value >> 24);
}

constexpr uint16_t net_u16(const uint8_t *bytes) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(bytes[0]) << 8) | bytes[1]);
}

constexpr uint32_t net_u32(const uint8_t *bytes) noexcept {
    return (static_cast<uint32_t>(net_u16(bytes)) << 16) | net_u16(bytes + 2);
}

struct ByteView {
    const uint8_t *bytes;
    size_t count;
};

inline constexpr unsigned kStationFrameMax = 1514; // An Ethernet frame without its checksum.
inline constexpr unsigned kRsnIeMax = 257, kRsnxeMax = 17;
inline constexpr unsigned kSaeFrameMax = 512;

inline void erase_secret(void *bytes, size_t count) noexcept {
    auto *p = static_cast<volatile uint8_t *>(bytes);
    while (count--)
        *p++ = 0;
}

constexpr bool same_bytes(const uint8_t *a, const uint8_t *b, size_t count) noexcept {
    for (size_t i = 0; i < count; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

inline constexpr uint8_t kAnyBssid[6]{};

constexpr bool unicast_bssid(const uint8_t *bssid) noexcept {
    return !(bssid[0] & 1) && !same_bytes(bssid, kAnyBssid, 6);
}

constexpr bool matches_bssid(const uint8_t *wanted, const uint8_t *reported) noexcept {
    return unicast_bssid(reported) && (same_bytes(wanted, kAnyBssid, 6) || same_bytes(wanted, reported, 6));
}

// The last two bytes, for logs: enough to tell access points apart, too little to locate one.
constexpr unsigned mac_tag(const uint8_t *mac) noexcept {
    return (static_cast<unsigned>(mac[4]) << 8) | mac[5];
}

constexpr bool eapol_frame(ByteView frame) noexcept {
    return frame.count >= 18 && net_u16(frame.bytes + 12) == 0x888e &&
           net_u16(frame.bytes + 16) <= frame.count - 18;
}

constexpr bool valid_ies(ByteView ies) noexcept {
    while (ies.count) {
        if (ies.count < 2) return false;
        const unsigned next = 2u + ies.bytes[1];
        if (next > ies.count) return false;
        ies.bytes += next;
        ies.count -= next;
    }
    return true;
}

constexpr ByteView find_ie(ByteView ies, uint8_t id) noexcept {
    while (ies.count >= 2) {
        const unsigned length = 2u + ies.bytes[1];
        if (length > ies.count) break;
        if (ies.bytes[0] == id) return {ies.bytes, length};
        ies.bytes += length;
        ies.count -= length;
    }
    return {};
}

// An access point as a scan reports it. The levels are in dBm and negative; a noise of 0 is not known.
struct ScanBss {
    uint8_t bssid[6];
    uint16_t chanspec;
    uint8_t control_channel; // The primary channel, or 0 to take it from the chanspec.
    int16_t rssi;
    int8_t phy_noise;
    int16_t snr;
    bool rssi_on_channel; // Heard on its own channel, not on a neighbour of it.
    uint16_t beacon_interval;
    uint16_t capability;
    ByteView ssid;                 // Empty for a hidden network.
    ByteView information_elements; // Whole elements only.
};

// The access point of a join.
struct StationBss {
    uint8_t bssid[6]{};
    uint16_t chanspec = 0;
    int16_t rssi = -128;
    uint16_t rsn_bytes = 0;
    uint8_t channel = 0;
    bool sae_h2e = false;
    uint8_t rsnxe_bytes = 0;
    uint8_t rsnxe[kRsnxeMax];
    uint8_t rsn[kRsnIeMax]{};
};

constexpr bool rsn_suite(const uint8_t *p, uint8_t suite) noexcept {
    return p[0] == 0 && p[1] == 0x0f && p[2] == 0xac && p[3] == suite;
}

constexpr bool rsn_contains(ByteView &suites, uint8_t suite) noexcept {
    if (suites.count < 2) return false;
    const unsigned count = load_le16(suites.bytes);
    if (!count || count > (suites.count - 2) / 4) return false;
    bool found = false;
    for (unsigned i = 0; i < count; ++i)
        found |= rsn_suite(suites.bytes + 2 + i * 4, suite);
    suites.bytes += 2 + count * 4;
    suites.count -= 2 + count * 4;
    return found;
}

constexpr bool rsn_personal(ByteView element, bool sae) noexcept {
    if (element.count < 20 || element.bytes[0] != 48 || element.bytes[1] + 2u != element.count ||
        load_le16(element.bytes + 2) != 1 || !rsn_suite(element.bytes + 4, 4))
        return false;
    ByteView suites{element.bytes + 8, element.count - 8};
    if (!rsn_contains(suites, 4) || !rsn_contains(suites, sae ? 8 : 2)) return false;
    if (!suites.count) return !sae;
    if (suites.count < 2) return false;
    const auto flags = load_le16(suites.bytes);
    if (!sae) return !(flags & (1u << 6));
    if (!(flags & (1u << 7))) return false; // WPA3 requires protected management frames.
    if (suites.count == 2) return true;     // Default group management cipher is BIP-CMAC-128.
    if (suites.count < 4) return false;
    const unsigned pmkids = load_le16(suites.bytes + 2);
    if (pmkids > (suites.count - 4) / 16) return false;
    const unsigned remaining = static_cast<unsigned>(suites.count - 4 - pmkids * 16);
    return remaining == 0 || (remaining == 4 && rsn_suite(suites.bytes + 4 + pmkids * 16, 6));
}

constexpr bool matches_personal_network(const ScanBss &bss, ByteView ssid, const uint8_t *peer) noexcept {
    return bss.chanspec && bss.ssid.count == ssid.count &&
           same_bytes(bss.ssid.bytes, ssid.bytes, ssid.count) && matches_bssid(peer, bss.bssid);
}

// Ported from Pectin (github.com/Cosmo/pectin, 7b9528af) by Cosmo; MIT license.
// A hidden network beacon has an empty name, or zeros in place of the name.
constexpr bool hidden_ssid(ByteView ssid) noexcept {
    for (size_t i = 0; i < ssid.count; ++i)
        if (ssid.bytes[i]) return false;
    return true;
}

// The 20 MHz chanspec of the primary channel, or 0.
constexpr uint16_t station_join_chanspec(const StationBss &bss) noexcept {
    constexpr uint16_t band_mask = 0xc000, width_mask = 0x3800, width20 = 0x1000;
    if ((bss.chanspec & width_mask) == width20) return bss.chanspec;
    unsigned primary = bss.channel;
    if (!primary) {
        const unsigned center = bss.chanspec & 0xffu;
        const unsigned width = (bss.chanspec >> 11) & 7u;
        const unsigned sideband = (bss.chanspec >> 8) & 7u;
        if (width >= 2 && width <= 5) {
            const unsigned sub = 1u << (width - 2);
            if (sideband < sub) {
                const int ch = static_cast<int>(center + 4u * sideband) - static_cast<int>(2u * (sub - 1u));
                if (ch > 0 && ch <= 196) primary = static_cast<unsigned>(ch);
            }
        }
    }
    if (!primary) return 0;
    return static_cast<uint16_t>((bss.chanspec & band_mask) | width20 | primary);
}

} // namespace malum::wifi_native
