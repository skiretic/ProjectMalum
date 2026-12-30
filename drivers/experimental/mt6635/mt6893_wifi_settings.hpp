// SPDX-License-Identifier: BSD-3-Clause AND MIT
#pragma once
/* What the MT6893's Wi-Fi firmware has to be told after each start, before it can scan and connect.
 *
 * The order and payloads follow MediaTek's gen4m (wlan_lib.c), used under its BSD licence: licenses/mediatek-bsd.txt. */

#include "mt6893_radio_files.hpp"
#include "mt6893_wifi_country.hpp"
#include "mt6893_wifi_mcu.hpp"

namespace malum::mt6893_wifi {

inline constexpr uint32_t kReceiveForUs = bit(0) | bit(1) | bit(3); /* to us, multicast, broadcast */
inline constexpr uint32_t kDataBytes = 1500u;                       /* each part of the device's data */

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

/* Channels and power limits. Nothing may be sent on the air before the firmware has them. */
template <class Bus> bool send_country(Mcu<Bus> &mcu, const Country &country) noexcept {
    uint8_t channels[kChannelListBytes], power[kPowerBytes];
    static constexpr bool kListenOnly[] = {true, false};
    for (const bool listen_only : kListenOnly) {
        encode_channels(channels, country, listen_only);
        if (!mcu.send(Command::Channels, true, {channels, sizeof(channels)})) return false;
    }
    encode_power(power, country, PowerTable::Legacy);
    if (!mcu.send(Command::PowerLimits, true, {power, sizeof(power)})) return false;
    encode_power(power, country, PowerTable::Ax);
    return mcu.send(Command::PowerLimits, true, {power, sizeof(power)});
}

template <class Bus>
bool send_settings(Bus &bus, Mcu<Bus> &mcu, const mt6893_radio::DeviceData &data,
                   const Country &country) noexcept {
    uint8_t zero[12] = {}, filter[68] = {};
    put32(filter, kReceiveForUs);
    return send_device_data(bus, mcu, data) && mcu.send(Command::BasicConfig, true, {zero, 12u}) &&
           send_country(mcu, country) && mcu.send(Command::ReceiveFilter, true, {filter, sizeof(filter)}) &&
           mcu.send(Command::PowerSave, true, {zero, 4u});
}

} // namespace malum::mt6893_wifi
