#pragma once
/* Sending data frames through the MT6893's Wi-Fi: descriptors, and who owns which frame buffer.
 *
 * SPDX-License-Identifier: BSD-3-Clause-Clear AND BSD-3-Clause AND MIT
 * Layouts from Linux's mt76 (mt76_connac2_mac.h, licenses/mediatek-bsd-clear.txt) and MediaTek's gen4m (nic_txd_v2.c,
 * hal_pdma.c, nic_rx.h, used under its BSD licence, licenses/mediatek-bsd.txt).
 *
 * The chip takes Ethernet frames and makes 802.11 of them. It fetches the descriptor from the ring at once, but the frame
 * itself later, from the address in the descriptor's appendix. So a buffer is only free when the chip has returned its
 * token, not when the ring has moved on. */

#include "mt6893_wifi_frames.hpp"
#include "mt6893_wifi_rings.hpp"

namespace malum::mt6893_wifi {

inline constexpr uint32_t kSendDescriptor = 32u, kSendHead = 64u; /* with the appendix */
inline constexpr uint32_t kSendFrameMax = 1514u;
inline constexpr uint16_t kRateCck1 = 0x000u, kRateOfdm6 = 0x04Bu;
inline constexpr uint32_t kSendTries = 30u;

struct SendOptions {
    uint8_t entry;   /* station table */
    uint8_t tid;     /* 0 to 7 */
    bool group;      /* to more than one station */
    bool encrypt;    /* a key is installed for it */
    bool basic_rate; /* slow and robust: handshakes, ARP, DHCP */
    bool band5;
    uint8_t report; /* number of the "send done" event that is wanted, or 0 */
};

/* Which of the four queues a traffic class uses: background 0, best effort 1, video 2, voice 3. */
inline constexpr unsigned send_queue(uint8_t tid) noexcept {
    constexpr uint8_t kQueue[8] = {1, 0, 0, 1, 2, 2, 3, 3};
    return kQueue[tid & 7u];
}

/* The class that the sender of an IP packet asked for. */
inline uint8_t traffic_class(Bytes ethernet) noexcept {
    if (ethernet.count < 16u) return 0u;
    const uint8_t *p = ethernet.data;
    if (p[12] == 0x08u && p[13] == 0x00u) return p[15] >> 5;
    if (p[12] == 0x86u && p[13] == 0xDDu) return p[14] >> 1 & 7u;
    return p[12] == 0x88u && p[13] == 0x8Eu ? 7u : 0u;
}

/* `address`: where the frame lies, 4-byte aligned. */
inline void encode_data(uint8_t (&out)[kSendHead], const SendOptions &o, Bytes frame, uint16_t token,
                        uint32_t address) noexcept {
    constexpr uint32_t kTypeOffset = (8u + 12u) / 2u;
    clear(out, sizeof(out));
    const bool type = frame.data[12] >= 6u; /* a type, not a length: Ethernet II */
    put32(out, (kSendDescriptor + frame.count) | kTypeOffset << 16 | send_queue(o.tid) << 25);
    put32(out + 4, o.entry | 1u << 10 | (type ? 1u << 15 : 0u) | (o.tid & 7u) << 20 | 1u << 31);
    put32(out + 8, (o.group ? 1u << 10 : 0u) | (o.basic_rate ? 1u << 31 : 0u));
    put32(out + 12, (o.group ? 1u : 0u) | (o.encrypt ? 1u << 1 : 0u) | kSendTries << 11 |
                        (o.basic_rate ? 1u << 28 : 0u)); /* not in an aggregate */
    put32(out + 20, o.report != 0u ? o.report | 1u << 9 : 0u);
    if (o.basic_rate) {
        put32(out + 24, static_cast<uint32_t>(o.band5 ? kRateOfdm6 : kRateCck1) << 16);
        put32(out + 28, 0x18u << 11); /* both antennas */
    }
    put16(out + 32, 0x8000u | token);
    put32(out + 40, address);
    put16(out + 44, frame.count | 0x8000u); /* the only part */
}

/* A management frame goes through the command ring, whole, behind its descriptor. `frame` begins with its 24-byte header.
 * Returns the length, or 0. */
inline uint32_t encode_management(uint8_t (&out)[kCommandBytesMax], uint8_t entry, bool band5, bool encrypt,
                                  uint8_t report, Bytes frame) noexcept {
    if (frame.count < 24u || frame.count > sizeof(out) - kSendDescriptor) return 0u;
    const uint32_t type = frame.data[0] >> 2 & 3u, subtype = frame.data[0] >> 4;
    const bool joining =
        subtype == 0u || subtype == 2u || subtype == 11u; /* these leave even if the peer sleeps */
    clear(out, kSendDescriptor);
    put32(out,
          (kSendDescriptor + frame.count) | (8u + 24u) / 2u << 16 | 2u << 23 | (joining ? 0x10u : 1u) << 25);
    put32(out + 4, entry | 1u << 10 | (24u / 2u) << 11 | 2u << 16 | 1u << 31);
    put32(out + 8, subtype | type << 4 | 30u << 16 | 1u << 31);
    put32(out + 12, (encrypt ? 1u << 1 : 0u) | kSendTries << 11);
    put32(out + 20, report | 1u << 9);
    put32(out + 24, static_cast<uint32_t>(band5 ? kRateOfdm6 : kRateCck1) << 16);
    put32(out + 28, 0x18u << 11 | subtype << 16 | type << 20);
    copy(out + kSendDescriptor, frame.data, frame.count);
    if (encrypt) out[kSendDescriptor + 1u] |= 0x40u;
    return kSendDescriptor + frame.count;
}

/* The chip returns tokens: calls take(token) for each. False if the report makes no sense; what was read until then has
 * been passed on. */
template <class Take> bool decode_sent(Bytes in, Take take) noexcept {
    if (in.count < 8u) return false;
    const uint32_t word0 = le32(in.data), version = le32(in.data + 4) >> 16 & 7u;
    const uint32_t bytes = word0 & 0xFFFFu;
    if (bytes < 8u || bytes > in.count || (version != 2u && version != 3u)) return false;
    uint32_t left = word0 >> 16 & (version == 3u ? 0x3FFu : 0x7Fu);
    for (uint32_t at = 8u; left != 0u; at += 4u) {
        if (at + 4u > bytes) return false;
        const uint32_t word = le32(in.data + at);
        if (version == 3u && (word >> 31) != 0u) continue; /* rate and queue, no token */
        take(static_cast<uint16_t>(version == 3u ? word >> 16 & 0x7FFFu : word & 0x7FFFu));
        --left;
    }
    return true;
}

enum class Sent : uint8_t { Yes, Full, No }; /* Full: try again later */

template <class Bus> class Sender {
  public:
    static constexpr unsigned kTokens = 256u;
    static constexpr uint64_t kTokenUs = 5000000u;
    static_assert(kTokens <= kDataBufferCount);

    Sender(Bus &bus, Rings<Bus> &rings) noexcept : bus_(bus), rings_(rings) {}

    /* After each start of the rings: the chip has forgotten everything. */
    void reset() noexcept {
        for (unsigned i = 0u; i < kTokens; ++i) {
            free_[i] = static_cast<uint16_t>(i);
            since_us_[i] = 0u;
        }
        free_count_ = kTokens;
    }

    Sent send(const SendOptions &options, Bytes frame) noexcept {
        if (frame.count < 14u || frame.count > kSendFrameMax) return Sent::No;
        (void)rings_.reap(TxRing::Data0);
        /* The last few are for the handshake, so that data cannot keep a new key waiting. */
        if (free_count_ <= (options.basic_rate ? 0u : kReserve)) return Sent::Full;
        const uint16_t token = free_[free_count_ - 1u];
        const uint32_t buffer = kDataBuffers + token * kBufferStride;
        uint8_t head[kSendHead];
        encode_data(head, options, frame, token, buffer + kSendHead);
        bus_.to_memory(buffer + kSendHead, frame.data, frame.count);
        bus_.to_memory(buffer, head, sizeof(head));
        if (!rings_.send_data(buffer, kSendHead)) return rings_.running() ? Sent::Full : Sent::No;
        --free_count_;
        since_us_[token] = bus_.now_us() | 1u; /* never 0 */
        return Sent::Yes;
    }

    void returned(Bytes report) noexcept {
        const bool good = decode_sent(report, [&](uint16_t token) {
            if (token >= kTokens || since_us_[token] == 0u) {
                ++strange_; /* giving it back twice would let two frames share a buffer */
                return;
            }
            since_us_[token] = 0u;
            free_[free_count_++] = token;
        });
        if (!good) ++strange_;
    }

    unsigned pending() const noexcept { return kTokens - free_count_; }
    uint32_t strange() const noexcept { return strange_; }
    /* A frame never came back: the chip has stopped working. */
    bool stuck() const noexcept {
        if (free_count_ == kTokens) return false;
        const uint64_t now = bus_.now_us();
        for (const uint64_t since : since_us_)
            if (since != 0u && now > since && now - since > kTokenUs) return true;
        return false;
    }

  private:
    static constexpr unsigned kReserve = 8u;
    Bus &bus_;
    Rings<Bus> &rings_;
    uint16_t free_[kTokens] = {};
    uint64_t since_us_[kTokens] = {}; /* 0: ours */
    unsigned free_count_ = 0u;
    uint32_t strange_ = 0u;
};

} // namespace malum::mt6893_wifi
