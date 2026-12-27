#pragma once
/* The scans of mt6893_wifi_link.hpp, which includes this file. */

#include "mt6893_wifi_link.hpp"

namespace malum::mt6893_wifi {

template <class Bus>
void Link<Bus>::read_channels(wifi_native::native::FirmwareScanChannels &channels) noexcept {
    using namespace wifi_native::native;
    channels.count = 0u;
    copy(reinterpret_cast<uint8_t *>(channels.country), reinterpret_cast<const uint8_t *>(country_.code), 3u);
    channels.country[3] = 0;
    for (const Range &r : country_.ranges)
        for (unsigned i = 0u; r.band != 0u && i < r.count; ++i) {
            const auto flags =
                static_cast<uint16_t>(kChannel20Mhz | (r.band == 1u ? kChannel2Ghz : kChannel5Ghz) |
                                      (r.listen_only ? 0u : kChannelActive) | (r.radar ? kChannelDfs : 0u));
            channels.entries[channels.count++] = {primary_scan_chanspec(r.first + i * r.step, flags), flags};
        }
}

/* One request to the firmware. False if it did not run to its end. */
template <class Bus>
bool Link<Bus>::scan_part(const ScanChannel *channels, unsigned count, bool ask, const Bytes *names,
                          unsigned name_count, wifi_native::ScanCompletion &result) noexcept {
    if (count == 0u) return true;
    scan_sequence_ = scan_sequence_ == 127u ? 1u : static_cast<uint8_t>(scan_sequence_ + 1u);
    if (!encode_scan(request_, {scan_sequence_, channels, count, ask ? names : nullptr, ask ? name_count : 0u,
                                ask, ask ? uint16_t{0u} : kListenMs}) ||
        !tell(Command::Scan, request_))
        return false;
    scan_done_ = false;
    const uint64_t start = bus_.now_us();
    while (!scan_done_ && !result.stopped && bus_.now_us() - start < kScanUs) {
        if (!service()) return false;
        if (!events_.during_scan)
            bus_.ms(1u);
        else if (!events_.during_scan(events_.context))
            result.stopped = true;
    }
    if (scan_done_) return true;
    const uint8_t cancel[4] = {scan_sequence_, 0u, 0u, 0u};
    (void)tell(Command::CancelScan, cancel);
    if (!result.stopped) MT6893_RADIO_LOG(bus_, "the scan does not end\n");
    return false;
}

template <class Bus>
bool Link<Bus>::scan(wifi_native::ScanReport report, void *context, wifi_native::ScanCompletion *completion,
                     const wifi_native::ScanTarget *target) noexcept {
    wifi_native::ScanCompletion result{};
    if (completion) *completion = result;
    if (dead_ || !powered_ || station_ == Station::Joining || scanning_ || !set_active(true)) return false;

    wifi_native::native::FirmwareScanChannels allowed;
    read_channels(allowed);
    const bool listed = target && target->channel_count != 0u, ask = target && target->active;
    Bytes names[wifi_native::kScanMaxSsids];
    unsigned name_count = 0u;
    for (unsigned i = 0u; ask && i < target->ssid_count && name_count < wifi_native::kScanMaxSsids; ++i)
        if (target->ssids[i].count != 0u && target->ssids[i].count <= 32u)
            names[name_count++] = {target->ssids[i].bytes, static_cast<uint32_t>(target->ssids[i].count)};

    /* Where we may ask, and where we may only listen. */
    ScanChannel list[2][kScanChannelsMax];
    unsigned counts[2] = {};
    for (unsigned i = 0u; i < allowed.count; ++i) {
        const auto channel = allowed.entries[i];
        bool wanted = !listed;
        for (unsigned k = 0u; listed && k < target->channel_count; ++k)
            wanted = wanted || target->channels[k] == channel.chanspec;
        const unsigned which = ask && (channel.flags & wifi_native::native::kChannelActive) != 0u ? 1u : 0u;
        if (wanted && counts[which] < kScanChannelsMax)
            list[which][counts[which]++] = {static_cast<uint8_t>(channel.chanspec >= 0xC000u ? 2u : 1u),
                                            static_cast<uint8_t>(channel.chanspec)};
    }
    if (events_.counters) ++events_.counters->scans;
    const uint64_t start = bus_.now_us();
    scanning_ = true;
    scan_report_ = report;
    scan_context_ = context;
    result.received = scan_part(list[1], counts[1], true, names, name_count, result) &&
                      scan_part(list[0], counts[0], false, nullptr, 0u, result);
    scanning_ = false;
    scan_report_ = nullptr;
    if (!result.received && !result.stopped) result.firmware_status = 1u;
    if (events_.counters) {
        const uint64_t took = (bus_.now_us() - start) / 1000u;
        if (took > events_.counters->longest_scan_ms) events_.counters->longest_scan_ms = took;
        if (result.stopped) ++events_.counters->scans_stopped;
    }
    if (completion) *completion = result;
    return result.received;
}

} // namespace malum::mt6893_wifi
