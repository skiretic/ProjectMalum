#pragma once
/* The commands that turn an association into a connection in the MT6893's Wi-Fi firmware: channel, station record, BSS,
 * WMM, keys. Only encoding and decoding.
 *
 * SPDX-License-Identifier: BSD-3-Clause AND MIT
 * Channel request, WMM, cipher numbers and the use of the key table from MediaTek's gen4m driver (nic_cmd_event.h, cnm.c,
 * que_mgt.h, privacy.c), used under its BSD licence: licenses/mediatek-bsd.txt.
 * Channel grant, station record, BSS with its channel part, "connected" and key come from gen4m's wsys_cmd_handler_fw.h,
 * which has a proprietary notice in this device's kernel: facts from a written description, no code taken.
 * THIRD_PARTY_NOTICES.md names public files under a BSD licence with the same facts. */

#include "mt6893_wifi_elements.hpp"

namespace malum::mt6893_wifi {

/* The firmware's tables. We have one BSS, 0, with one station record, 0. Entries 0 to 3 of the key table are its own. */
inline constexpr uint8_t kBroadcastEntry = 4u, kPeerEntry = 5u, kGroupEntry = 6u; /* and 7 */
inline constexpr uint8_t kNoEntry = 255u;

enum class StationState : uint8_t { None = 0, Authenticated = 1, Associated = 2 };

inline constexpr uint32_t kChannelRequestBytes = 24u;
inline void encode_channel_request(uint8_t (&out)[kChannelRequestBytes], uint8_t token, bool want,
                                   const Channel &c, uint32_t ms) noexcept {
    clear(out, sizeof(out));
    out[1] = token;
    out[2] = want ? 0u : 1u;
    out[3] = c.primary;
    out[4] = c.second;
    out[5] = c.band;
    out[6] = c.width >= Width::W80 ? static_cast<uint8_t>(static_cast<unsigned>(c.width) - 1u) : 0u;
    out[7] = c.width >= Width::W80 ? c.centre : 0u;
    out[10] = 4u; /* the firmware picks the radio */
    put32(out + 12, ms);
}
struct ChannelGrant {
    uint8_t token, status; /* 0 granted, 1 refused, 2 recovered, 3 the firmware wants it back */
};
inline bool decode_channel_grant(Bytes in, ChannelGrant &out) noexcept {
    if (in.count < 16u || in.data[0] != 0u) return false;
    out = {in.data[1], in.data[2]};
    return true;
}

inline uint8_t phy_set(const Common &c) noexcept {
    const bool b = (c.rates & kRatesB) != 0u, g = (c.rates & kRatesG) != 0u, band5 = c.channel.band == 2u;
    return static_cast<uint8_t>((b ? 1u : 0u) | (g && !band5 ? 2u : 0u) | (g && band5 ? 8u : 0u) |
                                (c.ht ? 0x10u : 0u) | (c.vht ? 0x20u : 0u));
}

inline constexpr uint32_t kStationBytes = 200u;
inline void encode_station(uint8_t (&out)[kStationBytes], const Peer &p, const Common &c, StationState state,
                           uint16_t association, bool answer) noexcept {
    clear(out, sizeof(out));
    out[1] = 0x41u; /* the access point of a network */
    copy(out + 2, p.bssid, 6u);
    put16(out + 8, association);
    put16(out + 10, kListenInterval);
    out[13] = phy_set(c);
    put16(out + 14, c.rates);
    put16(out + 16, c.basic);
    out[18] = p.wmm.present ? 1u : 0u;
    out[20] = static_cast<uint8_t>(state);
    if (c.ht) {
        out[21] = static_cast<uint8_t>((c.ht_rates[0] != 0u ? 1u : 0u) | (c.ht_rates[1] != 0u ? 2u : 0u));
        out[24] = c.ht_rates[0];
        out[25] = c.ht_rates[1];
        put16(out + 40, c.ht_capability);
        out[48] = p.ampdu;
        out[76] = out[77] = 1u;
    }
    out[50] = static_cast<uint8_t>(p.dbm < 0 && p.dbm > -110 ? (p.dbm + 110) * 2 : 0);
    out[51] = answer ? 1u : 0u;
    out[54] = kPeerEntry;
    out[55] = kNoEntry;
    if (c.vht) {
        put32(out + 56, c.vht_capability);
        put16(out + 60, c.vht_receive);
        put16(out + 64, c.vht_send);
    }
    out[68] = 3u; /* RTS as in the days before 802.11n */
    out[72] = 1u; /* short guard */
    out[92] = out[93] = 64u;
    put16(out + 96, 0xFFFFu);
}

enum class Protection : uint8_t { Open, Wpa2, Wpa3 };

inline constexpr uint32_t kBssBytes = 116u;
inline void encode_bss(uint8_t (&out)[kBssBytes], const Peer &p, const Common &c, ByteView ssid,
                       Protection how, bool connected) noexcept {
    clear(out, sizeof(out));
    out[1] = connected ? 0u : 1u;
    out[3] = static_cast<uint8_t>(ssid.count < 32u ? ssid.count : 32u);
    copy(out + 4, ssid.bytes, out[3]);
    copy(out + 36, p.bssid, 6u);
    out[42] = p.wmm.present ? 1u : 0u;
    put16(out + 44, c.rates);
    put16(out + 46, c.basic);
    out[48] = connected ? 0u : kNoEntry;
    const uint8_t phy = phy_set(c);
    out[52] = c.channel.band == 2u ? 3u : (phy & 2u) != 0u ? 1u : 0u;
    out[53] = how == Protection::Open ? 0u : how == Protection::Wpa2 ? 7u : 11u;
    out[54] = how == Protection::Open ? 1u : 6u;
    out[55] = phy;
    out[58] = kBroadcastEntry;
    uint8_t *const r = out + 68;
    r[1] = c.channel.band;
    r[2] = c.channel.primary;
    r[3] = c.channel.second;
    r[4] = p.erp >> 1 & 1u; /* protect from 802.11b */
    if (c.ht) {
        r[5] = p.ht_operation[1] & 3u;
        copy(r + 8, p.ht_operation, 5u);
    }
    r[13] = c.channel.band == 1u && (p.capability & 0x20u) != 0u && (p.erp & 4u) == 0u ? 1u : 0u;
    r[14] = c.channel.band == 2u || (p.capability & 0x400u) != 0u ? 1u : 0u;
    r[15] = c.channel.width >= Width::W80 ? static_cast<uint8_t>(static_cast<unsigned>(c.channel.width) - 1u)
                                          : 0u;
    r[16] = c.channel.width >= Width::W80 ? c.channel.centre : 0u;
    put16(r + 18, c.vht ? p.vht_basic : 0u);
    r[20] = r[21] = 2u;
    out[90] = 4u;
    out[93] = 2u;
}

inline constexpr uint32_t kWmmBytes = 44u;
inline void encode_wmm(uint8_t (&out)[kWmmBytes], const Wmm &wmm) noexcept {
    /* Without WMM all classes are sent like best effort. */
    clear(out, sizeof(out));
    constexpr uint8_t kFrom[4] = {1, 0, 2, 3}; /* the firmware begins with best effort */
    for (unsigned i = 0u; i < 4u; ++i) {
        uint8_t *const p = out + i * 10u;
        const unsigned k = kFrom[i];
        put16(p, wmm.present ? wmm.min[k] : 15u);
        put16(p + 2, wmm.present ? wmm.max[k] : 1023u);
        put16(p + 4, wmm.present ? wmm.txop[k] : 0u);
        put16(p + 6, wmm.present ? wmm.aifs[k] : 3u);
        p[9] = wmm.present && wmm.admission[k] ? 1u : 0u;
    }
    out[41] = wmm.present ? 1u : 0u;
}

inline constexpr uint32_t kConnectedBytes = 12u;
inline void encode_connected(uint8_t (&out)[kConnectedBytes], const Peer &p, uint16_t association) noexcept {
    clear(out, sizeof(out));
    out[1] = p.dtim;
    put16(out + 2, association);
    put16(out + 4, p.interval);
}

enum class Cipher : uint8_t { Ccmp = 4, Bip = 6 };
inline constexpr uint32_t kKeyBytes = 64u;
/* `key` null removes it. */
inline void encode_key(uint8_t (&out)[kKeyBytes], const uint8_t bssid[6], Cipher cipher, bool pairwise,
                       uint8_t index, uint8_t entry, bool protect_management, const uint8_t *key,
                       const uint8_t *received) noexcept {
    clear(out, sizeof(out));
    out[0] = key ? 1u : 0u;
    out[1] = out[2] = pairwise ? 1u : 0u;
    copy(out + 4, bssid, 6u);
    out[11] = static_cast<uint8_t>(cipher);
    out[12] = index;
    out[13] = 16u;
    out[14] = entry;
    out[15] = pairwise && protect_management ? 1u : 0u;
    if (key) copy(out + 16, key, 16u);
    if (received) copy(out + 48, received, 6u);
}

} // namespace malum::mt6893_wifi
