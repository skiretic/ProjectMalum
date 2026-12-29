#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "cyw43455_scan.hpp"

namespace malum::wifi_native {

inline constexpr unsigned kStationFrameHead = kSdpcmHeader + 4;
inline constexpr uint32_t kSetSsidEvent = 0;
inline constexpr uint32_t kAuthEvent = 3;
inline constexpr uint32_t kDeauthEvent = 5;
inline constexpr uint32_t kDeauthIndEvent = 6;
inline constexpr uint32_t kAssocEvent = 7;
inline constexpr uint32_t kDisassocIndEvent = 12;
inline constexpr uint32_t kLinkEvent = 16;
inline constexpr uint32_t kRoamEvent = 19;
inline constexpr uint32_t kPskSupEvent = 46;
inline constexpr uint32_t kSupKeyedStatus = 6;
inline constexpr uint32_t kExtAuthRequest = 187;
inline constexpr uint32_t kExtAuthFrame = 188;
inline constexpr uint32_t kExtAuthTxStatus = 189;

constexpr uint8_t kExtendedEventBytes = (197 + 7) / 8;

constexpr void pack_sae_events(uint8_t (&request)[4 + kExtendedEventBytes],
                               const uint8_t (&legacy)[16]) noexcept {
    for (auto &byte : request)
        byte = 0;
    request[0] = 1; // EVENTMSGS_VER.
    request[1] = 3; // EVENTMSGS_SET_MASK.
    request[2] = kExtendedEventBytes;
    for (unsigned i = 0; i < sizeof(legacy); ++i)
        request[4 + i] = legacy[i];
    constexpr unsigned events[]{kExtAuthRequest, kExtAuthFrame, kExtAuthTxStatus};
    for (const auto event : events)
        request[4 + event / 8] |= 1u << (event % 8);
}

enum class SaeRequest : unsigned { Invalid, Start, Abort };

constexpr SaeRequest parse_sae_request(ByteView payload, ByteView ssid, const uint8_t *bssid) noexcept {
    if (payload.count < 60 || !ssid.count || ssid.count > 32 || !same_bytes(payload.bytes + 2, bssid, 6) ||
        load_le32(payload.bytes + 8) != ssid.count || !same_bytes(payload.bytes + 12, ssid.bytes, ssid.count))
        return SaeRequest::Invalid;
    const unsigned flags = load_le16(payload.bytes);
    // The CYW external-auth event itself requests START. Retain the defined ABORT flag.
    if (flags == 2) return SaeRequest::Abort;
    return flags <= 1 ? SaeRequest::Start : SaeRequest::Invalid;
}

constexpr bool dhcp_frame(ByteView frame) noexcept {
    constexpr unsigned ethernet = 14, ipv4_min = 20, udp = 8;
    if (frame.count < ethernet + ipv4_min + udp || net_u16(frame.bytes + 12) != 0x0800) return false;
    const auto *ip = frame.bytes + ethernet;
    if (ip[0] >> 4 != 4 || ip[9] != 17 || (net_u16(ip + 6) & 0x3fffu)) return false;
    const unsigned ip_bytes = (ip[0] & 15u) * 4;
    const unsigned length = net_u16(ip + 2);
    if (ip_bytes < ipv4_min || length < ip_bytes + udp || length > frame.count - ethernet) return false;
    const unsigned source = net_u16(ip + ip_bytes), dest = net_u16(ip + ip_bytes + 2);
    return (source == 67 && dest == 68) || (source == 68 && dest == 67);
}

constexpr bool validate_wpa2_roam(const ScanBss &bss, ByteView ssid, const uint8_t *indicated_peer,
                                  const uint8_t *firmware_peer) noexcept {
    return unicast_bssid(indicated_peer) && same_bytes(indicated_peer, firmware_peer, 6) &&
           matches_personal_network(bss, ssid, indicated_peer) &&
           rsn_personal(find_ie(bss.information_elements, 48), false);
}

constexpr void pack_station_join(uint8_t (&join)[70], ByteView ssid, const StationBss &bss) noexcept {
    for (auto &byte : join)
        byte = 0;
    store_le32(join, static_cast<uint32_t>(ssid.count));
    for (unsigned i = 0; i < ssid.count && i < 32; ++i)
        join[4 + i] = ssid.bytes[i];
    join[36] = 0xff; // Default scan type.
    // The network was just seen on this one channel. Stay long enough for its next beacon, one every 102 ms as a
    // rule, so that finding it does not hang on a single answered probe.
    store_le32(join + 40, 3);   // Probes.
    store_le32(join + 44, 150); // Active, ms.
    store_le32(join + 48, 250); // Passive, ms.
    for (unsigned i = 52; i < 56; ++i)
        join[i] = 0xff; // Home channel: firmware default.
    for (unsigned i = 0; i < 6; ++i)
        join[56 + i] = bss.bssid[i];
    store_le32(join + 64, 1);
    store_le16(join + 68, station_join_chanspec(bss));
}

// The authentication frame's body, with or without its management header in front.
constexpr ByteView sae_event_body(ByteView payload) noexcept {
    constexpr unsigned metadata = 16, management = 24, authentication = 6;
    if (payload.count >= metadata + authentication && payload.count <= metadata + kSaeFrameMax &&
        load_le16(payload.bytes + metadata) == 3)
        return {payload.bytes + metadata, payload.count - metadata};
    if (payload.count < metadata + management + authentication ||
        payload.count > metadata + management + kSaeFrameMax)
        return {};
    const auto *frame = payload.bytes + metadata;
    if ((load_le16(frame) & 0x00fcu) != 0x00b0u || load_le16(frame + management) != 3) return {};
    return {frame + management, payload.count - metadata - management};
}

constexpr void pack_sae_tx(uint8_t *command, ByteView body, const StationBss &bss, uint32_t id) noexcept {
    for (unsigned i = 0; i < 32; ++i)
        command[i] = 0;
    store_le32(command + 4, 4000); // MGMT_AUTH_FRAME_DWELL_TIME, milliseconds.
    store_le16(command + 8, static_cast<uint16_t>(body.count));
    store_le16(command + 10, 0x00b0);
    store_le16(command + 12, bss.channel);
    for (unsigned i = 0; i < 6; ++i)
        command[14 + i] = command[20 + i] = bss.bssid[i];
    store_le32(command + 28, id);
    for (unsigned i = 0; i < body.count; ++i)
        command[32 + i] = body.bytes[i];
}

constexpr void pack_sae_result(uint8_t (&command)[60], ByteView ssid, const uint8_t *bssid,
                               const uint8_t *pmkid) noexcept {
    for (auto &byte : command)
        byte = 0;
    store_le16(command, pmkid ? 4 : 3); // BRCMF_EXTAUTH_SUCCESS / BRCMF_EXTAUTH_FAIL.
    for (unsigned i = 0; i < 6; ++i)
        command[2 + i] = bssid[i];
    store_le32(command + 8, static_cast<uint32_t>(ssid.count));
    for (unsigned i = 0; i < ssid.count && i < 32; ++i)
        command[12 + i] = ssid.bytes[i];
    if (pmkid)
        for (unsigned i = 0; i < 16; ++i)
            command[44 + i] = pmkid[i];
}

inline constexpr unsigned kWsecKeyBytes = 164;

constexpr void pack_ccmp_key(uint8_t (&out)[kWsecKeyBytes], const uint8_t *bssid, unsigned index,
                             const uint8_t *key, const uint8_t *rsc) noexcept {
    for (auto &byte : out)
        byte = 0;
    store_le32(out, index);
    if (!bssid) store_le32(out + 116, 1u << 1); // BRCMF_PRIMARY_KEY for default/group slots.
    if (key) {
        store_le32(out + 4, 16);
        for (unsigned i = 0; i < 16; ++i)
            out[8 + i] = key[i];
        store_le32(out + 112, 4); // CRYPTO_ALGO_AES_CCM.
    }
    if (rsc) {
        store_le32(out + 132, 1);
        store_le32(out + 140, load_le32(rsc + 2));
        store_le16(out + 144, load_le16(rsc));
    }
    if (bssid)
        for (unsigned i = 0; i < 6; ++i)
            out[156 + i] = bssid[i];
}

// Only for diagnosis: join, start, frame given up, candidate refused (with its reason), automatic authentication, and
// beacons lost.
inline constexpr uint8_t kJoinDetailEvents[]{1, 2, 20, 23, 24, 31};

constexpr void pack_station_data(uint8_t *frame, uint16_t size, uint8_t sequence) noexcept {
    pack_sdpcm_control(frame, size, sequence);
    frame[5] = 2;     // SDPCM data.
    frame[12] = 0x20; // BDC version 2, no checksum offload.
    frame[13] = 0;
    frame[14] = 0;
    frame[15] = 0;
}

} // namespace malum::wifi_native
