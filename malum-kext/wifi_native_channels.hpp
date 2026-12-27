#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "wifi_80211.hpp"

namespace malum::wifi_native::native {

inline constexpr int kIoctlSupportedChannels = 27;
inline constexpr size_t kSupportedChannelBytes = 0x12d8;
inline constexpr size_t kChannelIncludeFlagsOffset = 0x12c8;
inline constexpr size_t kChannelExcludeFlagsOffset = 0x12cc;
inline constexpr size_t kChannelCountryRequestedOffset = 0x12d1;
inline constexpr size_t kChannelCountryOffset = 0x12d2;
inline constexpr uint16_t kChannel20Mhz = 0x02, kChannel2Ghz = 0x08, kChannel5Ghz = 0x10;
inline constexpr uint16_t kChannelActive = 0x80, kChannelDfs = 0x100;
inline constexpr unsigned kFirmwareScanChannelMax = 14 + (196 - 34 + 1);

struct FirmwareScanChannel {
    uint16_t chanspec;
    uint16_t flags;
};

struct FirmwareScanChannels {
    unsigned count;
    char country[4];
    FirmwareScanChannel entries[kFirmwareScanChannelMax];
};

constexpr uint16_t primary_scan_chanspec(uint32_t number, uint32_t flags) noexcept {
    switch (flags & (kChannel2Ghz | kChannel5Ghz)) {
    case kChannel2Ghz:
        return number >= 1 && number <= 14 ? static_cast<uint16_t>(0x1000u | number) : 0;
    case kChannel5Ghz:
        return number >= 34 && number <= 196 ? static_cast<uint16_t>(0xd000u | number) : 0;
    default:
        return 0;
    }
}

constexpr bool channel_country_matches(const FirmwareScanChannels &channels, const uint8_t *data) noexcept {
    if (!data[kChannelCountryRequestedOffset]) return true;
    if (!channels.country[0]) return false;
    for (unsigned i = 0; i < 3; ++i)
        if (data[kChannelCountryOffset + i] != static_cast<uint8_t>(channels.country[i])) return false;
    return true;
}

constexpr unsigned write_supported_channels(const FirmwareScanChannels &channels, uint8_t *data) noexcept {
    uint32_t include = load_le32(data + kChannelIncludeFlagsOffset);
    const uint32_t exclude = load_le32(data + kChannelExcludeFlagsOffset);
    if (!include && !exclude) {
        include = UINT32_MAX;
        store_le32(data + kChannelIncludeFlagsOffset, include);
    }
    unsigned count = 0;
    for (unsigned i = 0; i < channels.count; ++i) {
        const auto channel = channels.entries[i];
        if (!(channel.flags & include) || (channel.flags & exclude)) continue;
        auto *entry = data + 8 + 12 * count++;
        store_le32(entry, 1);
        store_le32(entry + 4, channel.chanspec & 0xffu);
        store_le32(entry + 8, channel.flags);
    }
    store_le32(data, 1);
    store_le32(data + 4, count);
    return count;
}

static_assert(8 + 12 * kFirmwareScanChannelMax <= kChannelIncludeFlagsOffset);
static_assert(kChannelCountryOffset + 3 <= kSupportedChannelBytes);

} // namespace malum::wifi_native::native
