#pragma once
/* What the MT6893's Wi-Fi firmware has to be told after each start, before it can scan and connect.
 *
 * SPDX-License-Identifier: BSD-3-Clause-Clear AND BSD-3-Clause AND MIT
 * Payloads from Linux's mt76 (mt76_connac_mcu.c, licenses/mediatek-bsd-clear.txt) and MediaTek's gen4m (wlan_lib.c, under
 * its BSD licence, licenses/mediatek-bsd.txt). */

#include "mt6893_radio_files.hpp"
#include "mt6893_wifi_mcu.hpp"

namespace malum::mt6893_wifi {

inline constexpr uint32_t kReceiveForUs = bit(0) | bit(1) | bit(3); /* to us, multicast, broadcast */
inline constexpr uint32_t kDataBytes = 1500u;                       /* each part of the device's data */

/* One channel the country allows. `listen_only`: never send before a beacon was heard. */
struct AllowedChannel {
    uint8_t band, number; /* as in ScanChannel */
    bool listen_only, radar;
};
inline constexpr unsigned kAllowedMax = 64u;
inline constexpr uint32_t kChannelListMax = 12u + kAllowedMax * 8u;

/* The list has to be sorted by band. Returns its length, 0 if it does not fit. */
inline uint32_t encode_channels(uint8_t (&out)[kChannelListMax], const char country[2],
                                const AllowedChannel *list, unsigned count) noexcept {
    constexpr uint32_t kListenOnly = 1u << 1, kRadar = 1u << 3; /* as Linux's IEEE80211_CHAN_* */
    if (count == 0u || count > kAllowedMax) return 0u;
    clear(out, sizeof(out));
    out[0] = static_cast<uint8_t>(country[0]);
    out[1] = static_cast<uint8_t>(country[1]);
    out[4] = 0u; /* 2.4 GHz: 20 and 40 MHz; 5 GHz: up to 160 MHz */
    out[5] = 3u;
    out[6] = 3u;
    for (unsigned i = 0u; i < count; ++i) {
        if (list[i].band < 1u || list[i].band > 2u || (i != 0u && list[i].band < list[i - 1u].band))
            return 0u;
        ++out[7u + list[i].band];
        put16(out + 12u + i * 8u, list[i].number);
        put32(out + 16u + i * 8u, (list[i].listen_only ? kListenOnly : 0u) | (list[i].radar ? kRadar : 0u));
    }
    return 12u + count * 8u;
}

/* The data file in parts: its head with the first record, then record by record. */
template <class Bus>
bool send_device_data(Bus &bus, Mcu<Bus> &mcu, const mt6893_radio::DeviceData &data) noexcept {
    uint8_t part[kDataBytes];
    uint32_t at = 0u;
    unsigned parts = 0u;
    for (Bytes record = data.next(at); record.count != 0u; record = data.next(at), ++parts) {
        const Bytes all = parts == 0u ? Bytes{data.head().data, data.head().count + record.count} : record;
        if (all.count > sizeof(part)) {
            MT6893_RADIO_LOG(bus, "a record of the device's data is too long\n");
            return false;
        }
        clear(part, sizeof(part));
        copy(part, all.data, all.count);
        if (!mcu.send(Command::DeviceData, true, {part, sizeof(part)})) return false;
        bus.ms(1u);
    }
    MT6893_RADIO_LOG(bus, "the device's calibration data sent in %u parts\n", parts);
    return parts != 0u;
}

/* The channels are the ones that are allowed everywhere until macOS names a country. */
template <class Bus>
bool send_settings(Bus &bus, Mcu<Bus> &mcu, const mt6893_radio::DeviceData &data, const char country[2],
                   const AllowedChannel *list, unsigned count) noexcept {
    uint8_t channels[kChannelListMax];
    const uint32_t bytes = encode_channels(channels, country, list, count);
    uint8_t zero[12] = {}, filter[68] = {};
    put32(filter, kReceiveForUs);
    return bytes != 0u && send_device_data(bus, mcu, data) &&
           mcu.send(Command::BasicConfig, true, {zero, 12u}) &&
           mcu.send(Command::Channels, true, {channels, bytes}) &&
           mcu.send(Command::ReceiveFilter, true, {filter, sizeof(filter)}) &&
           mcu.send(Command::PowerSave, true, {zero, 4u});
}

} // namespace malum::mt6893_wifi
