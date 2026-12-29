#pragma once
/* Which channels a country allows, and how loud: for macOS, and as the MT6893's Wi-Fi firmware wants to be told.
 *
 * SPDX-License-Identifier: BSD-3-Clause AND MIT
 * Payloads from MediaTek's gen4m driver (rlm_domain.c, nic_cmd_event.h), used under its BSD licence:
 * licenses/mediatek-bsd.txt. The channel groups and limits are ours.
 *
 * The limits are deliberately low and the same for all rates: 16 dBm, or 11 dBm where a country allows only 14 dBm
 * radiated. That is below what the regulations of the listed countries allow for an antenna of up to 3 dBi. The firmware
 * uses the lower one of this and the device's own calibrated limit. */

#include "mt6893_wifi_frames.hpp"

namespace malum::mt6893_wifi {

struct Range {
    uint8_t reg_class, band; /* band 0: unused; 1: 2.4 GHz, 2: 5 GHz */
    uint8_t step, first, count;
    bool listen_only; /* never send before a beacon was heard */
    bool radar;
    uint8_t half_dbm;
};
inline constexpr unsigned kRanges = 6u;
struct Country {
    char code[3];
    Range ranges[kRanges];
};

inline constexpr uint8_t kLoud = 32u, kQuiet = 22u, kNoLimit = 63u; /* in half dBm */

/* Before macOS has named a country, and for one that is not listed: what is allowed everywhere. */
inline constexpr Country kWorld = {"00",
                                   {{81, 1, 1, 1, 11, false, false, kLoud},
                                    {81, 1, 1, 12, 2, true, false, kLoud},
                                    {115, 2, 4, 36, 4, true, false, kLoud},
                                    {118, 2, 4, 52, 4, true, true, kLoud},
                                    {121, 2, 4, 100, 12, true, true, kLoud},
                                    {125, 2, 4, 149, 5, true, false, kQuiet}}};
inline constexpr Country kAmerica = {"US",
                                     {{81, 1, 1, 1, 11, false, false, kLoud},
                                      {115, 2, 4, 36, 4, false, false, kLoud},
                                      {118, 2, 4, 52, 4, true, true, kLoud},
                                      {121, 2, 4, 100, 12, true, true, kLoud},
                                      {125, 2, 4, 149, 5, false, false, kLoud},
                                      {}}};
inline constexpr Country kEurope = {"DE",
                                    {{81, 1, 1, 1, 13, false, false, kLoud},
                                     {115, 2, 4, 36, 4, false, false, kLoud},
                                     {118, 2, 4, 52, 4, true, true, kLoud},
                                     {121, 2, 4, 100, 11, true, true, kLoud},
                                     {125, 2, 4, 149, 5, false, false, kQuiet},
                                     {}}};
inline constexpr Country kJapan = {"JP",
                                   {{81, 1, 1, 1, 13, false, false, kLoud},
                                    {115, 2, 4, 36, 4, false, false, kLoud},
                                    {118, 2, 4, 52, 4, true, true, kLoud},
                                    {121, 2, 4, 100, 12, true, true, kLoud},
                                    {},
                                    {}}};

/* The rules for a country, with its own code in them. */
inline constexpr Country country_rules(const char code[2]) noexcept {
    constexpr char kAmerican[][3] = {"US", "CA", "PR"};
    constexpr char kEuropean[][3] = {"AT", "BE", "BG", "CH", "CY", "CZ", "DE", "DK", "EE", "ES", "FI",
                                     "FR", "GB", "GR", "HR", "HU", "IE", "IS", "IT", "LI", "LT", "LU",
                                     "LV", "MT", "NL", "NO", "PL", "PT", "RO", "SE", "SI", "SK"};
    const auto in = [&](const auto &list) {
        for (const auto &c : list)
            if (c[0] == code[0] && c[1] == code[1]) return true;
        return false;
    };
    Country out = in(kAmerican)                        ? kAmerica
                  : in(kEuropean)                      ? kEurope
                  : (code[0] == 'J' && code[1] == 'P') ? kJapan
                                                       : kWorld;
    if (out.code[0] != '0') {
        out.code[0] = code[0];
        out.code[1] = code[1];
    }
    return out;
}

inline constexpr const Range *find_range(const Country &country, uint8_t band, unsigned channel) noexcept {
    for (const Range &r : country.ranges)
        if (r.band == band && channel >= r.first && channel < r.first + unsigned{r.count} * r.step &&
            (channel - r.first) % r.step == 0u)
            return &r;
    return nullptr;
}

/* The firmware gets the ranges twice: the ones where it may only listen, and all of them. */
inline constexpr uint32_t kChannelListBytes = 56u;
inline constexpr void encode_channels(uint8_t (&out)[kChannelListBytes], const Country &country,
                                      bool listen_only) noexcept {
    clear(out, sizeof(out));
    out[0] = static_cast<uint8_t>(country.code[1]);
    out[1] = static_cast<uint8_t>(country.code[0]);
    out[2] = listen_only ? 1u : 0u;
    for (unsigned i = 0u; i < kRanges; ++i) {
        const Range &r = country.ranges[i];
        uint8_t *const p = out + 4u + i * 8u;
        p[0] = r.reg_class;
        p[1] = r.band;
        p[2] = r.step;
        p[3] = r.first;
        p[4] = listen_only && !r.listen_only ? 0u : r.count;
    }
}

/* One entry for each centre channel, also those of the wide channels: 14 on 2.4 GHz, 47 on 5 GHz. */
inline constexpr uint32_t kPowerBytes = 1472u;
inline constexpr unsigned kCentres = 61u;
enum class PowerTable : uint8_t { Legacy = 1, Ax = 8 }; /* up to 802.11ac; 802.11ax */

inline constexpr uint8_t centre_limit(const Country &country, uint8_t band, unsigned centre) noexcept {
    /* A wide channel gets the lowest limit of what it may cover. Outside of all ranges nothing is sent anyway. */
    uint8_t lowest = kNoLimit;
    const unsigned reach = band == 1u ? 2u : 14u;
    for (const Range &r : country.ranges)
        for (unsigned i = 0u; r.band == band && i < r.count; ++i) {
            const unsigned channel = r.first + i * r.step;
            const unsigned away = channel > centre ? channel - centre : centre - channel;
            if (away <= reach && r.half_dbm < lowest) lowest = r.half_dbm;
        }
    return lowest == kNoLimit ? kQuiet : lowest;
}

inline constexpr void encode_power(uint8_t (&out)[kPowerBytes], const Country &country,
                                   PowerTable table) noexcept {
    clear(out, sizeof(out));
    out[0] = static_cast<uint8_t>(country.code[1]);
    out[1] = static_cast<uint8_t>(country.code[0]);
    out[3] = kCentres;
    out[4] = table == PowerTable::Legacy ? 0u : 1u; /* the second table is added to the first */
    out[6] = static_cast<uint8_t>(table);
    out[7] = 1u;
    const unsigned size = table == PowerTable::Legacy ? 15u : 24u;
    uint8_t *p = out + 8u;
    const auto add = [&](uint8_t band, unsigned first, unsigned last, unsigned step) {
        for (unsigned c = first; c <= last; c += step, p += size) {
            p[0] = static_cast<uint8_t>(c);
            for (unsigned i = 1u; i < size - 2u; ++i)
                p[i] = centre_limit(country, band, c);
        }
    };
    add(1u, 1u, 14u, 1u);
    add(2u, 36u, 50u, 2u);
    add(2u, 52u, 64u, 2u);
    add(2u, 100u, 144u, 2u);
    add(2u, 149u, 165u, 2u);
}

} // namespace malum::mt6893_wifi
