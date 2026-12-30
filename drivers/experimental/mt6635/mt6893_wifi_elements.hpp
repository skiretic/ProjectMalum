// SPDX-License-Identifier: MIT
#pragma once
/* What an access point says about itself in beacons and answers, what both sides can do, and our association request.
 *
 * Offered: 802.11a/b/g/n/ac, two streams, 20 to 80 MHz on 5 GHz and 20 MHz on 2.4 GHz. LDPC, STBC, beamforming,
 * 160 MHz and 802.11ax are left out: the link works without them, and each needs a look at the hardware first. Everything
 * received is untrusted; elements are only read when they are long enough.
 *
 * The elements are those of IEEE 802.11. Sources of the firmware's layouts: mt6893_wifi_frames.hpp. */

#include "mt6893_wifi_country.hpp"
#include "mt6893_wifi_frames.hpp"
#include "wifi_80211.hpp"

namespace malum::mt6893_wifi {

using wifi_native::ByteView;

/* Rates of 802.11b/g/a as the firmware counts them: 1, 2, 5.5, 11, then from bit 6 on 6 to 54 Mbit/s. */
inline constexpr uint8_t kLegacyRates[14] = {2,  4,  11, 22, 0,  0,  12,
                                             18, 24, 36, 48, 72, 96, 108}; /* x 0.5 Mbit/s */
inline constexpr uint16_t kRatesB = 0x000Fu, kRatesG = 0x3FC0u;

inline constexpr uint16_t rate_bit(uint8_t rate) noexcept {
    for (unsigned i = 0u; i < 14u; ++i)
        if ((rate & 0x7Fu) != 0u && kLegacyRates[i] == (rate & 0x7Fu)) return static_cast<uint16_t>(1u << i);
    return 0u;
}

inline constexpr uint16_t kOurHt20 = 0x002Cu,
                          kOurHt40 = 0x006Eu;    /* no spatial power saving, short guard; 40 MHz */
inline constexpr uint8_t kOurAmpdu = 0x17u;      /* 64 KiB, 4 us between frames */
inline constexpr uint32_t kOurVht = 0x03800020u; /* 3895 bytes, 80 MHz, short guard, 1 MiB */
inline constexpr uint16_t kOurVhtMap = 0xFFFAu;  /* two streams, MCS 0 to 9 */

enum class Width : uint8_t { W20, W40, W80, W160 };

struct Channel {
    uint8_t band, primary, centre; /* band 1: 2.4 GHz, 2: 5 GHz */
    Width width;
    uint8_t second; /* the other half of 40 MHz: 0 none, 1 above, 3 below */

    uint16_t chanspec() const noexcept {
        const unsigned half = width == Width::W20   ? 0u
                              : width == Width::W40 ? 2u
                              : width == Width::W80 ? 6u
                                                    : 14u;
        const unsigned part = (primary + half - centre) / 4u;
        return static_cast<uint16_t>((band == 2u ? 0xC000u : 0u) | (2u + static_cast<unsigned>(width)) << 11 |
                                     (part & 7u) << 8 | centre);
    }
};

struct Wmm {
    bool present, admission[4]; /* background 0, best effort 1, video 2, voice 3, as send_queue() */
    uint16_t min[4], max[4], txop[4];
    uint8_t aifs[4];
};

struct Peer {
    uint8_t bssid[6];
    int8_t dbm;
    uint16_t interval, capability;
    uint8_t dtim; /* 0: not heard yet */
    uint16_t rates, basic;
    Channel channel;
    bool ht, vht;
    uint16_t ht_capability;
    uint8_t ampdu, ht_rates[2];
    uint8_t ht_operation[5];
    uint32_t vht_capability;
    uint16_t vht_receive, vht_send, vht_basic;
    uint8_t erp;
    Wmm wmm;
    uint32_t offered[8]; /* a bit for the number of each element */
};

/* The width that the operation elements describe, if it is consistent; else what remains. */
inline Channel channel_of(uint8_t band, uint8_t primary, const uint8_t *ht, const uint8_t *vht) noexcept {
    Channel c{band, primary, primary, Width::W20, 0u};
    if (!ht || (ht[1] & 4u) == 0u) return c;
    const unsigned second = ht[1] & 3u;
    if ((second != 1u && second != 3u) || (second == 3u && primary < 3u)) return c;
    c.second = static_cast<uint8_t>(second);
    c.width = Width::W40;
    c.centre = static_cast<uint8_t>(second == 1u ? primary + 2u : primary - 2u);
    if (!vht || band != 2u) return c;
    const auto fits = [&](unsigned centre, unsigned half) {
        return primary + half >= centre && centre + half >= primary && (primary + half - centre) % 4u == 0u;
    };
    const unsigned a = vht[1], b = vht[2];
    if (vht[0] >= 1u && vht[0] <= 3u && fits(a, 6u)) {
        c.width = Width::W80;
        c.centre = static_cast<uint8_t>(a);
        if ((b == a + 8u || b + 8u == a) && fits(b, 14u))
            c.width = Width::W160, c.centre = static_cast<uint8_t>(b);
    } else if (vht[0] == 2u && fits(a, 14u)) {
        c.width = Width::W160;
        c.centre = static_cast<uint8_t>(a);
    }
    return c;
}

/* The widest part of the access point's channel that we use: the 80 MHz or 20 MHz around the primary channel. */
inline Channel our_channel(const Channel &c, bool ht, bool vht) noexcept {
    Channel out = c;
    if (c.band == 1u || !ht) return {c.band, c.primary, c.primary, Width::W20, 0u};
    if (!vht && c.width > Width::W40) {
        out.width = Width::W40;
        out.centre = static_cast<uint8_t>(c.second == 1u ? c.primary + 2u : c.primary - 2u);
    } else if (c.width == Width::W160) {
        out.width = Width::W80;
        out.centre = static_cast<uint8_t>(c.primary > c.centre ? c.centre + 8u : c.centre - 8u);
    }
    return out;
}

inline bool is_vendor(ByteView e, uint8_t type) noexcept {
    return e.count >= 6u && e.bytes[2] == 0x00u && e.bytes[3] == 0x50u && e.bytes[4] == 0xF2u &&
           e.bytes[5] == type;
}

/* Fills in what the elements of a beacon, probe response or association response say; what they leave out stays. */
inline void read_elements(ByteView all, Peer &p, uint8_t band) noexcept {
    const uint8_t *ht = nullptr, *vht = nullptr;
    uint8_t primary = p.channel.primary;
    uint16_t rates = 0u, basic = 0u;
    while (all.count >= 2u) {
        const ByteView e{all.bytes, 2u + all.bytes[1]};
        if (e.count > all.count) break;
        const uint8_t *const v = e.bytes + 2;
        const uint32_t n = e.bytes[1];
        p.offered[e.bytes[0] / 32u] |= 1u << e.bytes[0] % 32u;
        switch (e.bytes[0]) {
        case 1u:
        case 50u:
            for (uint32_t i = 0u; i < n; ++i) {
                rates |= rate_bit(v[i]);
                if ((v[i] & 0x80u) != 0u) basic |= rate_bit(v[i]);
            }
            break;
        case 3u:
            if (n >= 1u) primary = v[0];
            break;
        case 5u:
            if (n >= 3u && v[1] != 0u) p.dtim = v[1];
            break;
        case 42u:
            if (n >= 1u) p.erp = v[0];
            break;
        case 45u:
            if (n < 26u) break;
            p.ht = true;
            p.ht_capability = static_cast<uint16_t>(le16(v));
            p.ampdu = v[2];
            copy(p.ht_rates, v + 3, 2u);
            break;
        case 61u:
            if (n < 22u) break;
            ht = v;
            primary = v[0];
            copy(p.ht_operation, v + 1, 5u);
            break;
        case 191u:
            if (n < 12u) break;
            p.vht = true;
            p.vht_capability = le32(v);
            p.vht_receive = static_cast<uint16_t>(le16(v + 4));
            p.vht_send = static_cast<uint16_t>(le16(v + 8));
            break;
        case 192u:
            if (n < 5u) break;
            vht = v;
            p.vht_basic = static_cast<uint16_t>(le16(v + 3));
            break;
        case 221u:
            /* Version 1 of the parameter element: four classes from offset 8. */
            if (!is_vendor(e, 2u) || n < 24u || v[4] != 1u) break;
            p.wmm.present = true;
            for (unsigned i = 0u; i < 4u; ++i) {
                constexpr uint8_t kClass[4] = {1, 0, 2, 3}; /* on the air best effort is 0 */
                const uint8_t *const c = v + 8 + i * 4u;
                const unsigned to = kClass[c[0] >> 5 & 3u];
                p.wmm.admission[to] = (c[0] & 0x10u) != 0u;
                p.wmm.aifs[to] = c[0] & 0xFu;
                p.wmm.min[to] = static_cast<uint16_t>((1u << (c[1] & 0xFu)) - 1u);
                p.wmm.max[to] = static_cast<uint16_t>((1u << (c[1] >> 4)) - 1u);
                p.wmm.txop[to] = static_cast<uint16_t>(le16(c + 2));
            }
            break;
        default:
            break;
        }
        all = {all.bytes + e.count, all.count - e.count};
    }
    if (rates != 0u) p.rates = rates, p.basic = basic;
    if (!p.wmm.present) p.ht = p.vht = false; /* 802.11n needs it */
    if (!p.ht || band == 1u) p.vht = false;
    if (ht || p.channel.primary != primary) p.channel = channel_of(band, primary, ht, p.vht ? vht : nullptr);
}

/* `body`: a beacon or probe response from its time stamp on. False if it is damaged. */
inline bool read_beacon(const Beacon &beacon, Peer &p, ByteView &elements) noexcept {
    if (beacon.body.count < 12u || beacon.channel == 0u) return false;
    elements = {beacon.body.data + 12, beacon.body.count - 12u};
    if (!wifi_native::valid_ies(elements) || !wifi_native::unicast_bssid(beacon.bssid)) return false;
    p = {};
    copy(p.bssid, beacon.bssid, 6u);
    p.dbm = beacon.dbm;
    p.interval = static_cast<uint16_t>(le16(beacon.body.data + 8));
    p.capability = static_cast<uint16_t>(le16(beacon.body.data + 10));
    const uint8_t band = beacon.channel <= 14u ? 1u : 2u;
    read_elements(elements, p, band);
    if (p.channel.primary == 0u) p.channel = {band, beacon.channel, beacon.channel, Width::W20, 0u};
    return (p.channel.primary <= 14u) == (band == 1u);
}

/* Our side of the capabilities, for what the access point can do. */
struct Common {
    Channel channel;
    uint16_t rates, basic;
    bool ht, vht;
    uint16_t ht_capability;
    uint8_t ht_rates[2];
    uint32_t vht_capability;
    uint16_t vht_receive, vht_send;
};

inline uint16_t lower_map(uint16_t a,
                          uint16_t b) noexcept { /* 2 bits a stream: 0 to 2 for MCS 7, 8, 9; 3 none */
    uint16_t out = 0u;
    for (unsigned i = 0u; i < 16u; i += 2u) {
        const unsigned x = a >> i & 3u, y = b >> i & 3u;
        out = static_cast<uint16_t>(out | (x == 3u || y == 3u ? 3u : x < y ? x : y) << i);
    }
    return out;
}

/* `ht`: allowed. An encrypted link needs CCMP for it. */
inline Common common(const Peer &p, bool ht) noexcept {
    Common c{};
    c.ht = ht && p.ht;
    c.vht = c.ht && p.vht;
    c.channel = our_channel(p.channel, c.ht, c.vht);
    const uint16_t ours = c.channel.band == 1u ? kRatesB | kRatesG : kRatesG;
    c.rates = p.rates & ours;
    c.basic = p.basic & ours;
    c.ht_capability = c.ht ? p.ht_capability & (c.channel.width == Width::W20 ? kOurHt20 : kOurHt40) : 0u;
    c.ht_rates[0] = c.ht ? p.ht_rates[0] : 0u;
    c.ht_rates[1] = c.ht ? p.ht_rates[1] : 0u;
    if (c.vht) {
        c.vht_capability =
            p.vht_capability & 0x20u; /* the length of a frame and of an aggregate are the peer's */
        c.vht_capability |= p.vht_capability & 0x03800003u;
        c.vht_receive = lower_map(p.vht_receive, kOurVhtMap);
        c.vht_send = lower_map(p.vht_send, kOurVhtMap);
    }
    return c;
}

inline constexpr uint32_t kAssociationMax = 640u;

/* Listen interval in beacons; the firmware sleeps no longer than one DTIM. */
inline constexpr uint16_t kListenInterval = 10u;

/* The body of an association request. Returns its length, 0 if it does not fit. */
inline uint32_t encode_association(uint8_t (&out)[kAssociationMax], const Peer &p, const Common &c,
                                   ByteView ssid, ByteView rsn, ByteView rsnxe,
                                   const Country &country) noexcept {
    if (ssid.count == 0u || ssid.count > 32u || c.rates == 0u) return 0u;
    uint32_t at = 0u;
    bool fits = true;
    const auto add = [&](const uint8_t *from, uint32_t n) {
        fits = fits && n <= sizeof(out) - at;
        if (fits) copy(out + at, from, n), at += n;
    };
    const auto element = [&](uint8_t id, const uint8_t *from, uint32_t n) {
        const uint8_t head[2] = {id, static_cast<uint8_t>(n)};
        add(head, 2u);
        add(from, n);
    };
    const bool spectrum = (p.capability & 0x0100u) != 0u && c.channel.band == 2u;
    uint8_t fixed[4];
    put16(fixed, 0x0001u | (p.capability & 0x0010u) | (c.channel.band == 1u ? p.capability & 0x0420u : 0u) |
                     (spectrum ? 0x0100u : 0u));
    put16(fixed + 2, kListenInterval);
    add(fixed, sizeof(fixed));
    element(0u, ssid.bytes, static_cast<uint32_t>(ssid.count));

    uint8_t rates[14];
    uint32_t n = 0u;
    for (unsigned i = 0u; i < 14u; ++i)
        if ((c.rates & 1u << i) != 0u)
            rates[n++] = static_cast<uint8_t>(kLegacyRates[i] | ((c.basic & 1u << i) != 0u ? 0x80u : 0u));
    element(1u, rates, n < 8u ? n : 8u);
    if (n > 8u) element(50u, rates + 8, n - 8u);
    if (spectrum) { /* the access point refuses without them */
        const Range *const r = find_range(country, c.channel.band, c.channel.primary);
        const uint8_t power[2] = {0u, static_cast<uint8_t>((r ? r->half_dbm : kQuiet) / 2u)};
        element(33u, power, 2u);
        uint8_t list[kRanges * 2u];
        uint32_t k = 0u;
        for (const Range &range : country.ranges)
            if (range.band == 2u) list[k++] = range.first, list[k++] = range.count;
        element(36u, list, k);
    }
    add(rsn.bytes, static_cast<uint32_t>(rsn.count));
    if (c.ht) {
        uint8_t ht[26] = {};
        put16(ht, c.channel.band == 1u ? kOurHt20 : kOurHt40);
        ht[2] = kOurAmpdu;
        ht[3] = ht[4] = 0xFFu; /* MCS 0 to 15 */
        element(45u, ht, sizeof(ht));
    }
    if (c.vht) {
        uint8_t vht[12] = {};
        put32(vht, kOurVht);
        put16(vht + 4, kOurVhtMap);
        put16(vht + 8, kOurVhtMap);
        element(191u, vht, sizeof(vht));
    }
    add(rsnxe.bytes, static_cast<uint32_t>(rsnxe.count));
    if (p.wmm.present) {
        const uint8_t wmm[7] = {0x00u, 0x50u, 0xF2u, 2u, 0u, 1u, 0u};
        element(221u, wmm, sizeof(wmm));
    }
    return fits ? at : 0u;
}

} // namespace malum::mt6893_wifi
