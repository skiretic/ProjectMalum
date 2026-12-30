// SPDX-License-Identifier: BSD-3-Clause-Clear AND BSD-3-Clause AND MIT
#pragma once
/* What the MT6893's Wi-Fi firmware and hardware put in front of commands, events and received frames, and some payloads.
 * Only encoding and decoding: no hardware access. Everything received is untrusted: all lengths are checked.
 *
 * Headers, received frames and most of the scan request from Linux's mt76 (mt76_connac_mcu.h, mt76_connac2_mac.h;
 * licenses/mediatek-bsd-clear.txt) and MediaTek's gen4m (nic_cmd_event.h, nic_init_cmd_event.h, nic_rxd_v2.c; under its
 * BSD licence, licenses/mediatek-bsd.txt). The end of the scan request, and the command and event numbers that mt76 does
 * not have, come from gen4m's wsys_cmd_handler_fw.h, which has a proprietary notice in this device's kernel: facts from a
 * written description, no code taken. THIRD_PARTY_NOTICES.md names public files under a BSD licence with the same facts. */

#include <stdint.h>

namespace malum::mt6893_wifi {

inline constexpr uint32_t le16(const uint8_t *p) noexcept {
    return static_cast<uint32_t>(p[0]) | p[1] << 8;
}
inline constexpr uint32_t le32(const uint8_t *p) noexcept {
    return le16(p) | le16(p + 2) << 16;
}
inline constexpr void put16(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
inline constexpr void put32(uint8_t *p, uint32_t v) noexcept {
    put16(p, v);
    put16(p + 2, v >> 16);
}
inline constexpr void clear(uint8_t *p, uint32_t n) noexcept {
    for (uint32_t i = 0u; i < n; ++i)
        p[i] = 0u;
}
inline constexpr void copy(uint8_t *to, const uint8_t *from, uint32_t n) noexcept {
    for (uint32_t i = 0u; i < n; ++i)
        to[i] = from[i];
}
inline constexpr bool same(const uint8_t *a, const uint8_t *b, uint32_t n) noexcept {
    for (uint32_t i = 0u; i < n; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

struct Bytes {
    const uint8_t *data;
    uint32_t count;
};

enum class Command : uint8_t {
    BasicConfig = 0x02,
    Scan = 0x03,
    Key = 0x07,
    ReceiveFilter = 0x0A,
    Channels = 0x0F,
    BssActive = 0x11,
    Bss = 0x12,
    Station = 0x13,
    StationRemove = 0x14,
    Connected = 0x16,
    Aborted = 0x17,
    CancelScan = 0x1B,
    Channel = 0x1C,
    Wmm = 0x1D,
    PowerSave = 0x21,
    DeviceData = 0x48,
    PowerLimits = 0x49,
    LinkQuality = 0x81,
    StationStatistics = 0x85,
    Capability = 0x8A,
};
/* Before the main firmware runs, a loader answers. It has numbers of its own, and shorter event headers. */
enum class LoaderCommand : uint8_t { Calibrate = 0x08, PatchDone = 0x40, FirmwareDone = 0x41 };
enum class LoaderEvent : uint8_t { Result = 1, Calibrated = 5 };
enum class EventId : uint8_t {
    LinkQuality = 0x02,
    BlockAckStart = 0x0A,
    BlockAckEnd = 0x0B,
    StationReady = 0x0C,
    ScanDone = 0x0D,
    SendDone = 0x0F,
    ChannelGranted = 0x10,
    BeaconLost = 0x13,
    StationStatistics = 0x21,
    Capability = 0xEC,
    Assert = 0xF0,
};

inline constexpr uint32_t kCommandHeader = 64u; /* send descriptor and command header */

/* `out` has room for kCommandHeader + payload.count bytes. Returns the length. */
inline uint32_t encode_command(uint8_t *out, Command id, bool set, uint8_t sequence, Bytes payload) noexcept {
    const uint32_t total = kCommandHeader + payload.count;
    clear(out, kCommandHeader);
    put32(out, total | 2u << 23); /* packet format: command */
    put32(out + 4, 1u << 16);     /* header format: command */
    put16(out + 32, total - 32u);
    put16(out + 34, 0x8000u);
    out[36] = static_cast<uint8_t>(id);
    out[37] = 0xA0u;
    out[38] = set ? 1u : 0u;
    out[39] = sequence;
    copy(out + kCommandHeader, payload.data, payload.count);
    return total;
}

inline uint32_t encode_loader_command(uint8_t *out, LoaderCommand id, uint8_t sequence,
                                      Bytes payload) noexcept {
    return encode_command(out, static_cast<Command>(id), false, sequence, payload);
}

struct Event {
    uint8_t id, sequence; /* sequence 0: nobody asked for it */
    Bytes payload;
    Bytes loader_payload; /* if it came from the loader */
};

/* The chip may take an aggregate of Ethernet frames apart and hand over one part at a time. */
enum class Part : uint8_t { Whole, Last, Middle, First };

struct Frame {
    bool ethernet; /* the chip has already replaced the 802.11 header */
    bool decrypted, protected_frame;
    bool unicast; /* sent to one station */
    Part part;
    uint8_t channel; /* 0: not told */
    int8_t dbm;      /* 0: not told */
    uint8_t tid, key;
    uint16_t entry;  /* station table */
    uint64_t number; /* packet number, if it was encrypted */
    const uint8_t
        *head; /* of the 802.11 header: control 2, sender 6, sequence 2, QoS 2, HT 4. Null: not told */
    Bytes data;
};

enum class Received : uint8_t { Nothing, Event, Frame, Sent, Bad };

/* One received buffer. The views point into it. */
inline Received decode(Bytes in, Event &event, Frame &frame) noexcept {
    constexpr uint32_t kFixed = 24u;
    if (in.count < 8u) return Received::Bad;
    const uint32_t word0 = le32(in.data), word1 = le32(in.data + 4);
    const uint32_t bytes = word0 & 0xFFFFu, type = word0 >> 27, flag = word0 >> 16 & 0xFu;
    if (type == 6u) return Received::Sent; /* another layout, and with few tokens shorter: decode_sent() */
    if (in.count < kFixed || bytes < kFixed || bytes > in.count) return Received::Bad;
    const uint32_t word2 = le32(in.data + 8), word3 = le32(in.data + 12);
    if (type == 7u && flag == 0u) {
        constexpr uint32_t kHeader = kFixed + 12u, kLoaderHeader = kFixed + 8u;
        if (bytes < kLoaderHeader) return Received::Bad;
        event = {
            in.data[kFixed + 4u], in.data[kFixed + 5u], {}, {in.data + kLoaderHeader, bytes - kLoaderHeader}};
        if (bytes > kHeader) event.payload = {in.data + kHeader, bytes - kHeader};
        return Received::Event;
    }
    /* 2: from the air. The others are frames that the firmware looked at first. */
    if (type != 2u && type != 8u && !(type == 7u && flag == 1u)) return Received::Nothing;
    /* Integrity check, MIC, checksum; an aggregate that makes no sense, a frame that is too long. */
    if ((word1 & (1u << 25 | 1u << 26 | 1u << 27)) != 0u || (word2 & (1u << 23 | 1u << 24)) != 0u)
        return Received::Bad;

    uint32_t at = kFixed;
    const uint8_t *signal = nullptr, *head = nullptr, *number = nullptr;
    if ((word1 & 1u << 14) != 0u) {
        head = in.data + at;
        at += 16u;
    }
    if ((word1 & 1u << 11) != 0u) {
        number = in.data + at;
        at += 16u;
    }
    if ((word1 & 1u << 12) != 0u) at += 8u;
    if ((word1 & 1u << 13) != 0u) {
        signal = in.data + at + 4u;
        at += 8u;
    }
    if ((word1 & 1u << 15) != 0u) at += 72u;
    at += (word2 >> 14 & 3u) * 2u;
    if (at >= bytes) return Received::Bad;
    frame = {};
    frame.ethernet = (word2 & 1u << 13) != 0u;
    frame.data = {in.data + at, bytes - at};
    frame.head = head;
    /* The chip had a key for it, and neither of its two complaints: not encrypted at all, or with another cipher. */
    frame.decrypted = (word1 >> 16 & 0x1Fu) != 0u && (word1 & (1u << 23 | 1u << 24)) == 0u;
    const uint8_t *const control = frame.ethernet ? head : frame.data.data;
    frame.protected_frame = frame.decrypted || (control && (frame.ethernet || frame.data.count >= 2u) &&
                                                (control[1] & 0x40u) != 0u);
    if (number && frame.decrypted)
        for (unsigned i = 6u; i-- != 0u;)
            frame.number = frame.number << 8 | number[i];
    frame.key = static_cast<uint8_t>(word1 >> 21 & 3u);
    frame.unicast = (word3 >> 16 & 3u) == 1u;
    frame.part = static_cast<Part>(le32(in.data + 16) & 3u);
    frame.channel = static_cast<uint8_t>(word3 >> 8);
    frame.tid = static_cast<uint8_t>(word2 >> 16 & 0xFu);
    frame.entry = static_cast<uint16_t>(word1 & 0x3FFu);
    if (signal) { /* two receivers, in half dBm above -110 dBm; 255: none */
        uint32_t best = 0u;
        for (unsigned i = 0u; i < 2u; ++i)
            if (signal[i] != 255u && signal[i] > best) best = signal[i];
        if (best != 0u && best < 220u)
            frame.dbm = static_cast<int8_t>((static_cast<int32_t>(best) - 220) / 2);
    }
    return Received::Frame;
}

struct Capability {
    bool has_address, has_radio;
    uint8_t address[6];
    uint16_t chip, firmware, build, radio_chip;
    uint8_t eco;
    uint8_t streams, width; /* width: 0 to 4 = 20, 40, 80, 160, 80+80 MHz */
    bool ht, vht, he, band5;
    uint8_t table_entries;
    unsigned elements;
};

inline bool station_address(const uint8_t *p) noexcept {
    const uint8_t zero[6] = {};
    return (p[0] & 1u) == 0u && !same(p, zero, 6u);
}

inline bool decode_capability(Bytes in, Capability &out) noexcept {
    out = {};
    if (in.count < 4u) return false;
    const uint32_t count = le16(in.data);
    uint32_t at = 4u;
    for (uint32_t i = 0u; i < count; ++i) {
        if (in.count - at < 8u) return false;
        const uint32_t tag = le32(in.data + at), bytes = le32(in.data + at + 4u);
        at += 8u;
        if (bytes > in.count - at) return false;
        const uint8_t *p = in.data + at;
        if (tag == 5u && bytes >= 3u) {
            out.chip = static_cast<uint16_t>(le16(p));
            out.eco = p[2];
        } else if (tag == 6u && bytes >= 4u) {
            out.firmware = static_cast<uint16_t>(le16(p));
            out.build = static_cast<uint16_t>(le16(p + 2));
        } else if (tag == 7u && bytes >= 6u) {
            copy(out.address, p, 6u);
            out.has_address = station_address(p);
        } else if (tag == 8u && bytes >= 12u) {
            out.has_radio = true;
            out.ht = p[0] != 0u;
            out.vht = p[1] != 0u;
            out.band5 = p[2] != 0u;
            out.width = p[3];
            out.streams = p[4];
            out.he = p[11] != 0u;
        } else if (tag == 9u && bytes >= 3u) {
            out.table_entries = p[2];
        } else if (tag == 20u && bytes >= 2u) {
            out.radio_chip = static_cast<uint16_t>(le16(p));
        }
        at += bytes;
        ++out.elements;
    }
    return count != 0u;
}

inline constexpr uint32_t kBssActiveBytes = 12u;
inline void encode_bss_active(uint8_t (&out)[kBssActiveBytes], bool active, const uint8_t address[6],
                              uint8_t broadcast_entry) noexcept {
    clear(out, sizeof(out));
    out[1] = active ? 1u : 0u;
    copy(out + 4, address, 6u);
    out[10] = broadcast_entry;
}

/* Channels of a scan: band 1 = 2.4 GHz, 2 = 5 GHz. */
struct ScanChannel {
    uint8_t band, number;
};
struct ScanRequest {
    uint8_t sequence; /* 1 to 127 */
    const ScanChannel *channels;
    unsigned channel_count; /* at most 64 */
    /* Names to ask for; none: only listen. At most 10. */
    const Bytes *names;
    unsigned name_count;
    bool active;       /* without names: ask for any network */
    uint16_t dwell_ms; /* 0: the firmware's own */
};
inline constexpr uint32_t kScanRequestBytes = 1188u;
inline constexpr unsigned kScanChannelsMax = 64u;
/* For listening. Access points send a beacon every 102 ms as a rule, and the firmware's own time, about 66 ms seen on the
 * device, misses a third of them. */
inline constexpr uint16_t kListenMs = 120u;

inline bool encode_scan(uint8_t (&out)[kScanRequestBytes], const ScanRequest &scan) noexcept {
    constexpr uint32_t kNames = 8u, kNameBytes = 36u, kTimes = 152u, kChannels = 160u, kElements = 224u;
    constexpr uint32_t kMore = kElements + 2u + 600u, kMoreChannels = kMore + 4u;
    /* Then, two bytes later than in mt76: six more names, an address to ask for, a random one of ours, 64 zeros. */
    constexpr uint32_t kMoreNames = kMoreChannels + 64u + 2u;
    static_assert(kMoreNames == 896u &&
                  kMoreChannels + 64u + 2u + 6u * kNameBytes + 6u + 6u + 64u == kScanRequestBytes);
    if (scan.channel_count == 0u || scan.channel_count > kScanChannelsMax || scan.name_count > 10u)
        return false;
    clear(out, sizeof(out));
    const bool active = scan.active || scan.name_count != 0u;
    out[0] = scan.sequence;
    out[2] = active ? 1u : 0u;
    out[3] = scan.name_count != 0u ? 8u : active ? 1u : 0u; /* only these names, or any */
    out[4] = static_cast<uint8_t>(scan.name_count < 4u ? scan.name_count : 4u);
    out[5] = active ? 2u : 0u; /* probe requests for each */
    out[7] = 1u;               /* the fields from kMore on are valid */
    out[kMore + 1u] = static_cast<uint8_t>(scan.name_count - out[4]);
    for (unsigned i = 0u; i < scan.name_count; ++i) {
        if (scan.names[i].count > 32u) return false;
        uint8_t *const p = out + (i < 4u ? kNames + i * kNameBytes : kMoreNames + (i - 4u) * kNameBytes);
        put32(p, scan.names[i].count);
        copy(p + 4u, scan.names[i].data, scan.names[i].count);
    }
    put16(out + kTimes + 2u, scan.dwell_ms);
    out[kTimes + 6u] = 4u; /* the channels below */
    const unsigned first = scan.channel_count < 32u ? scan.channel_count : 32u;
    out[kTimes + 7u] = static_cast<uint8_t>(first);
    out[kMore] = static_cast<uint8_t>(scan.channel_count - first);
    put16(out + kMore + 2u, scan.dwell_ms);
    for (unsigned i = 0u; i < scan.channel_count; ++i) {
        uint8_t *p = i < 32u ? out + kChannels + i * 2u : out + kMoreChannels + (i - 32u) * 2u;
        p[0] = scan.channels[i].band;
        p[1] = scan.channels[i].number;
    }
    return true;
}

/* A beacon or a probe response. */
struct Beacon {
    const uint8_t *bssid;
    uint8_t channel; /* where it was heard, or what it says itself */
    int8_t dbm;
    Bytes body; /* from the time stamp on */
};
/* The report on a sent frame, "send done". Its acknowledgement comes from the receiver's hardware, however busy it is. */
inline bool acknowledged(Bytes p) noexcept {
    if (p.count < 9u || p.data[0] == 0u || p.data[1] != 0u) return false;
    const bool hardware = (p.data[8] & 2u) != 0u && p.count >= 32u;
    return !hardware || (le32(p.data + 28) & 7u << 16) == 0u;
}

inline bool decode_beacon(const Frame &frame, Beacon &out) noexcept {
    constexpr uint32_t kHeader = 24u, kFixed = 12u;
    const uint8_t *p = frame.data.data;
    if (frame.ethernet || frame.data.count < kHeader + kFixed) return false;
    if (p[0] != 0x80u && p[0] != 0x50u) return false;
    out = {p + 16, frame.channel, frame.dbm, {p + kHeader, frame.data.count - kHeader}};
    for (uint32_t at = kFixed; at + 2u <= out.body.count;) {
        const uint8_t *element = out.body.data + at;
        const uint32_t bytes = element[1];
        if (bytes > out.body.count - at - 2u) break;
        if (element[0] == 3u && bytes == 1u) out.channel = element[2]; /* 2.4 GHz channels overlap */
        at += 2u + bytes;
    }
    return true;
}

} // namespace malum::mt6893_wifi
