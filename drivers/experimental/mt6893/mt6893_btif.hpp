// SPDX-License-Identifier: MIT
#pragma once
/* BTIF, the serial link inside the MT6893 between macOS's processors and the Bluetooth firmware, and the HCI packets on it.
 *
 * Two rings of the peripherals' DMA engine carry the bytes. The engine moves blocks of eight by itself; the end of a
 * packet needs a flush. The rings lie behind Wi-Fi's in the reserved memory: 32-bit addresses, not coherent with the
 * caches, reached only through Bus. Everything is polled, and used by one thread.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/misc/mediatek/btif/common/btif_plat.c and btif_dma_plat.c, the
 * vendor's, not in mainline. No code taken. */

#include "mt6893_connsys.hpp"
#include "mt6893_wifi_frames.hpp"

namespace malum::mt6893_bluetooth {

using namespace mt6893_connsys;
using mt6893_wifi::Bytes;

inline constexpr uint32_t kBtif = 0x1100C000u, kSendDma = 0x11000D80u, kReceiveDma = 0x11000E00u;
inline constexpr uint32_t kLinkRing = 8192u;
inline constexpr uint32_t kSendRing = kDmaMemory + kDmaMemoryBytes - 2u * kLinkRing,
                          kReceiveRing = kSendRing + kLinkRing;

/* Clock gates: a register that starts, one that stops, and one that shows a 1 for "stopped". */
struct Clock {
    uint32_t stop, start, state, mask;
};
inline constexpr Clock kDmaParentClock = {0x10001088u, 0x1000108Cu, 0x10001094u, bit(18)};
inline constexpr Clock kDmaClock = {0x100010D0u, 0x100010D4u, 0x100010D8u, bit(31)};
inline constexpr Clock kLinkClock = {0x10001080u, 0x10001084u, 0x10001090u, bit(31)};

template <class Bus> class SerialLink {
  public:
    explicit SerialLink(Bus &bus) noexcept : bus_(bus) {}

    bool start() noexcept {
        running_ = false;
        static constexpr Clock kNeeded[] = {kDmaParentClock, kDmaClock, kLinkClock};
        for (const Clock &c : kNeeded) {
            bus_.wr(c.start, c.mask);
            if (!poll(bus_, 10u, 10u, [&] { return (bus_.rd(c.state) & c.mask) == 0u; })) {
                MT6893_RADIO_LOG(bus_, "clock %#x does not start\n", c.state);
                return false;
            }
        }
        clocked_ = true;
        bus_.wr(kBtif + 0x04u, 0u); /* no interrupts: polled */
        bus_.wr(kBtif + 0x0Cu, 0u);
        bus_.wr(kBtif + 0x48u, 0u);
        change(bus_, kBtif + 0x6Cu, 1u, 1u);
        change(bus_, kBtif + 0x08u, 6u, 6u);
        change(bus_, kBtif + 0x08u, 6u, 0u);
        bus_.wr(kBtif + 0x60u, 8u | 1u << 4);
        change(bus_, kBtif + 0x4Cu, 7u, 4u);
        if (!prepare(kSendDma, kSendRing, kLinkRing - 7u) || !prepare(kReceiveDma, kReceiveRing, 1u)) {
            MT6893_RADIO_LOG(bus_, "the serial link's DMA does not stop\n");
            return false;
        }
        bus_.discard_cache(kSendRing, 2u * kLinkRing);
        written_ = read_ = 0u;
        change(bus_, kBtif + 0x4Cu, 3u, 3u);
        bus_.wr(kReceiveDma + 0x08u, 1u);
        running_ = true;
        return true;
    }

    /* Also if it never ran. False: the engine may still write to memory. The DMA's clocks go on: all I2C buses use them, and
     * with them the fan, the charger and the amplifiers. */
    bool stop() noexcept {
        running_ = false;
        if (!clocked_) return true;
        bus_.wr(kBtif + 0x04u, 0u);
        change(bus_, kBtif + 0x4Cu, 3u, 0u);
        const bool a = halt(kSendDma), b = halt(kReceiveDma);
        if (!a || !b) return false;
        bus_.wr(kLinkClock.stop, kLinkClock.mask);
        clocked_ = false;
        return true;
    }

    /* From any thread: no more writes to memory. The link's clock goes on, since its own thread may be in the middle of an
     * access. */
    bool quiet() noexcept {
        if (!clocked_) return true;
        running_ = false;
        const bool a = halt(kSendDma);
        return halt(kReceiveDma) && a;
    }

    uint32_t room() noexcept {
        if (!running_) return 0u;
        const uint32_t used = distance(bus_.rd(kSendDma + 0x30u) & 0x1FFFFu, written_);
        return used > kLinkRing ? 0u : kLinkRing - used;
    }
    /* All or nothing. */
    bool send(Bytes data) noexcept {
        if (data.count == 0u || room() < data.count + 8u) return false;
        for (uint32_t done = 0u; done < data.count;) {
            const uint32_t at = written_ & 0xFFFFu, end = kLinkRing - at, left = data.count - done;
            const uint32_t n = left < end ? left : end;
            store(kSendRing + at, data.data + done, n);
            written_ = advance(written_, n);
            done += n;
        }
        bus_.barrier();
        bus_.wr(kSendDma + 0x08u, 1u);
        bus_.wr(kSendDma + 0x2Cu, written_);
        push_rest();
        return true;
    }
    /* Copies what has arrived. */
    uint32_t receive(uint8_t *to, uint32_t space) noexcept {
        if (!running_) return 0u;
        push_rest();
        const uint32_t there = distance(read_, bus_.rd(kReceiveDma + 0x2Cu) & 0x1FFFFu);
        if (there == 0u) return 0u;
        if (there > kLinkRing) {
            MT6893_RADIO_LOG(bus_, "the serial link lost its place\n");
            running_ = false;
            return 0u;
        }
        bus_.wr(kReceiveDma, 3u);
        bus_.barrier(); /* the position first, then the bytes */
        uint32_t done = 0u;
        while (done < there && done < space) {
            const uint32_t at = read_ & 0xFFFFu, end = kLinkRing - at;
            uint32_t n = there - done < space - done ? there - done : space - done;
            if (n > end) n = end;
            fetch(to + done, kReceiveRing + at, n);
            read_ = advance(read_, n);
            done += n;
        }
        bus_.wr(kReceiveDma + 0x30u, read_);
        return done;
    }
    bool running() const noexcept { return running_; }

  private:
    /* A position is an offset, and bit 16 changes with every round. */
    static constexpr uint32_t kRound = 1u << 16;
    static uint32_t advance(uint32_t at, uint32_t n) noexcept {
        const uint32_t next = (at & 0xFFFFu) + n;
        return next < kLinkRing ? (at & kRound) | next : ((at & kRound) ^ kRound) | (next - kLinkRing);
    }
    static uint32_t distance(uint32_t from, uint32_t to) noexcept {
        const uint32_t a = from & 0xFFFFu, b = to & 0xFFFFu;
        if (a >= kLinkRing || b >= kLinkRing) return ~0u;
        if (((from ^ to) & kRound) == 0u) return b >= a ? b - a : ~0u;
        return b <= a ? kLinkRing - a + b : ~0u;
    }

    void push_rest() noexcept {
        const uint32_t left = bus_.rd(kSendDma + 0x3Cu);
        if (left >= 1u && left <= 7u && (bus_.rd(kSendDma + 0x14u) & 1u) == 0u) bus_.wr(kSendDma + 0x14u, 1u);
    }

    bool stopped(uint32_t dma) noexcept {
        return poll(bus_, 10u, 100u, [&] { return (bus_.rd(dma + 0x08u) & 1u) == 0u; });
    }
    bool halt(uint32_t dma) noexcept {
        bus_.wr(dma + 0x04u, 0u);
        bus_.wr(dma + 0x0Cu, 1u);
        if (stopped(dma)) return true;
        bus_.wr(dma + 0x0Cu, 2u);
        bus_.us(10u);
        bus_.wr(dma + 0x0Cu, 0u);
        return stopped(dma);
    }
    bool prepare(uint32_t dma, uint32_t ring, uint32_t level) noexcept {
        if (!halt(dma)) return false;
        bus_.wr(dma, dma == kReceiveDma ? 3u : 0u);
        bus_.wr(dma + 0x1Cu, ring);
        bus_.wr(dma + 0x54u, 0u);
        bus_.wr(dma + 0x24u, kLinkRing);
        bus_.wr(dma + 0x2Cu, 0u);
        bus_.wr(dma + 0x30u, 0u);
        bus_.wr(dma + 0x28u, level);
        return true;
    }

    /* Bus takes whole words. The other bytes of a word in the send ring are ours too. */
    void store(uint32_t at, const uint8_t *from, uint32_t n) noexcept {
        while (n != 0u) {
            const uint32_t skip = at & 3u;
            uint32_t take = n & ~3u;
            if (skip != 0u || take == 0u) {
                uint8_t word[4];
                take = n < 4u - skip ? n : 4u - skip;
                bus_.from_memory(word, at - skip, 4u);
                mt6893_wifi::copy(word + skip, from, take);
                bus_.to_memory(at - skip, word, 4u);
            } else {
                bus_.to_memory(at, from, take);
            }
            at += take, from += take, n -= take;
        }
    }
    void fetch(uint8_t *to, uint32_t at, uint32_t n) noexcept {
        while (n != 0u) {
            uint8_t part[64];
            const uint32_t skip = at & 3u, most = static_cast<uint32_t>(sizeof(part)) - skip,
                           take = n < most ? n : most;
            bus_.from_memory(part, at - skip, skip + take);
            mt6893_wifi::copy(to, part + skip, take);
            at += take, to += take, n -= take;
        }
    }

    Bus &bus_;
    uint32_t written_ = 0u, read_ = 0u;
    bool running_ = false, clocked_ = false;
};

/* Finds the HCI packets in a stream of bytes. Each has a type in front: 1 command, 2 ACL, 3 SCO, 4 event. */
class PacketReader {
  public:
    static constexpr uint32_t kMax = 1u + 4u + 1024u;
    using Deliver = void (*)(void *, Bytes packet);

    void reset() noexcept {
        have_ = 0u;
        lost_ = false;
    }
    /* False: the stream makes no sense any more, and there is no way back but a new start. */
    bool feed(Bytes in, Deliver deliver, void *context) noexcept {
        for (uint32_t i = 0u; i < in.count && !lost_; ++i) {
            if (have_ == 0u && (in.data[i] < 2u || in.data[i] > 4u)) {
                lost_ = true;
                break;
            }
            packet_[have_++] = in.data[i];
            const uint32_t header = packet_[0] == 2u ? 5u : packet_[0] == 3u ? 4u : 3u;
            if (have_ < header) continue;
            const uint32_t body = packet_[0] == 2u ? mt6893_wifi::le16(packet_ + 3) : packet_[header - 1u];
            if (header + body > kMax) {
                lost_ = true;
                break;
            }
            if (have_ < header + body) continue;
            have_ = 0u;
            deliver(context, {packet_, header + body});
        }
        return !lost_;
    }

  private:
    uint32_t have_ = 0u;
    bool lost_ = false;
    uint8_t packet_[kMax];
};

} // namespace malum::mt6893_bluetooth
