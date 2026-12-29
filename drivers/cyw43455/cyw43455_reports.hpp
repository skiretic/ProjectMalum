#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* What the CYW43455 firmware answers to queries, in the terms of wifi_radio.hpp. */

#include "cyw43455_control.hpp"
#include "wifi_link_report.hpp"
#include "wifi_native_channels.hpp"
#include "wifi_radio.hpp"

namespace malum::wifi_native {

using native::FirmwareScanChannels;
using native::kChannel20Mhz;
using native::kChannel2Ghz;
using native::kChannel5Ghz;
using native::kChannelActive;
using native::kChannelDfs;
using native::primary_scan_chanspec;

inline constexpr uint32_t kFirmwareCounterBytes = 1300;

// The flat "counters" block: version, length, then one 32-bit total after another. Versions from 30 on
// use a list of tagged blocks instead and are not read here.
constexpr bool parse_firmware_counters(ByteView data, FirmwareTotals &totals) noexcept {
    constexpr uint32_t tx = 4, tx_retry = 12, beacons = 344, tx_fail = 432, needed = 436;
    if (data.count < needed) return false;
    const unsigned version = load_le16(data.bytes), length = load_le16(data.bytes + 2);
    if (!version || version >= 30 || length < needed) return false;
    totals = {load_le32(data.bytes + tx), load_le32(data.bytes + tx_fail), load_le32(data.bytes + tx_retry),
              load_le32(data.bytes + beacons)};
    return true;
}

// The little-endian list starts with a count followed by 32-bit D11 chanspecs.
constexpr bool parse_firmware_scan_channels(ByteView wire, FirmwareScanChannels &channels) noexcept {
    channels.count = 0;
    if (!wire.bytes || wire.count < 4) return false;
    const uint32_t count = load_le32(wire.bytes);
    if (count > (wire.count - 4) / 4) return false;
    bool seen[197]{};
    for (unsigned index = 0; index < count; ++index) {
        const uint32_t spec = load_le32(wire.bytes + 4 + 4 * index);
        const unsigned number = spec & 0xffu;
        const uint16_t band = (spec & 0xc000u) ? kChannel5Ghz : kChannel2Ghz;
        const auto primary = primary_scan_chanspec(number, band);
        if (!primary || spec != primary || seen[number]) continue;
        seen[number] = true;
        channels.entries[channels.count++] = {static_cast<uint16_t>(spec),
                                              static_cast<uint16_t>(band | kChannel20Mhz)};
    }
    return channels.count != 0;
}

// Broadcom per_chan_info defines hardware/software validity and TX restrictions.
constexpr uint16_t firmware_scan_flags(uint16_t flags, uint32_t info) noexcept {
    constexpr uint32_t valid = (1u << 0) | (1u << 1);
    constexpr uint32_t radar = 1u << 3;
    constexpr uint32_t tx_restricted = radar | (1u << 4) | (1u << 5) | (1u << 6);
    if ((info & valid) != valid) return 0;
    if (info & radar) flags |= kChannelDfs;
    if (!(info & tx_restricted)) flags |= kChannelActive;
    return flags;
}

constexpr bool read_firmware_country(ByteView country, char (&code)[4]) noexcept {
    if (!country.bytes || country.count < 4 || country.bytes[3] != 0) return false;
    const auto valid = [](uint8_t c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    if (!valid(country.bytes[0]) || !valid(country.bytes[1]) ||
        (country.bytes[2] && !valid(country.bytes[2])))
        return false;
    for (unsigned i = 0; i < 4; ++i)
        code[i] = static_cast<char>(country.bytes[i]);
    return true;
}

constexpr bool decode_rate_word(uint32_t word, RateDetails &out) noexcept {
    const unsigned encoding = (word >> 24) & 7u, width = (word >> 16) & 7u;
    if ((encoding != 1 && encoding != 2) || width < 1 || width > 3) return false;
    out.vht = encoding == 2;
    out.mhz = static_cast<uint16_t>(10u << width);
    out.guard_ns = (word & (1u << 23)) ? 400 : 800;
    if (out.vht) {
        out.mcs = word & 15u;
        out.streams = (word >> 4) & 15u;
        return out.mcs <= 9 && out.streams >= 1 && out.streams <= 8;
    }
    out.mcs = word & 0x7fu;
    out.streams = static_cast<uint8_t>(out.mcs / 8u + 1u);
    return out.mcs <= 31;
}

} // namespace malum::wifi_native
