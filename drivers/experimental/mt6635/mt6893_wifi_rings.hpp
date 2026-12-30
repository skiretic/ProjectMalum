// SPDX-License-Identifier: BSD-3-Clause AND MIT
#pragma once
/* The rings between the MT6893's Wi-Fi firmware and the driver: descriptors and buffers in kDmaMemory, the start and
 * stop of the two DMA engines.
 *
 * Ring numbers, the order of the start and the prefetch windows follow MediaTek's gen4m driver (soc3_0.c, hal_pdma.c,
 * hif_pdma.h), used under its BSD licence: licenses/mediatek-bsd.txt.
 *
 * The engines take 32-bit addresses and do not snoop the caches. All of kDmaMemory is reached through Bus's
 * from_memory()/to_memory(), never by pointer, so there is one place that knows how it is mapped. */

#include "mt6893_connsys.hpp"

namespace malum::mt6893_wifi {

using namespace mt6893_connsys;

inline constexpr uint32_t kDescriptorBytes = 16u;
inline constexpr uint32_t kLastSegment = bit(30), kDone = bit(31);
inline constexpr uint32_t kBufferStride = 4096u;    /* no two buffers share a cache line */
inline constexpr uint32_t kReceiveBytes = 3840u;    /* what the firmware may put into one buffer */
inline constexpr uint32_t kCommandBytesMax = 1600u; /* descriptor, header and payload */

enum class RxRing : uint8_t { Data0, Data1, Sent0, Sent1, Events, Count };
enum class TxRing : uint8_t { Data0, Data1, Data2, Firmware, Commands, Count };
inline constexpr unsigned kRxRings = static_cast<unsigned>(RxRing::Count);
inline constexpr unsigned kTxRings = static_cast<unsigned>(TxRing::Count);

struct RingPlace {
    uint32_t dma, number, entries;
};
inline constexpr RingPlace kRxPlace[kRxRings] = {
    {kDma0, 0u, 256u}, {kDma0, 1u, 256u}, {kDma0, 2u, 128u}, {kDma0, 3u, 128u}, {kDma1, 0u, 128u}};
inline constexpr RingPlace kTxPlace[kTxRings] = {
    {kDma1, 0u, 256u}, {kDma1, 2u, 256u}, {kDma1, 4u, 256u}, {kDma1, 16u, 64u}, {kDma1, 17u, 64u}};

/* kDmaMemory: one page of descriptors for each ring, then the buffers. */
inline constexpr uint32_t kRingPage = 4096u;
inline constexpr uint32_t kProbeWord = kDmaMemory + (kRxRings + kTxRings) * kRingPage;
inline constexpr uint32_t kBuffers = kDmaMemory + 0x10000u;

inline constexpr uint32_t rx_ring_base(unsigned ring) noexcept {
    return kDmaMemory + ring * kRingPage;
}
inline constexpr uint32_t tx_ring_base(unsigned ring) noexcept {
    return kDmaMemory + (kRxRings + ring) * kRingPage;
}
inline constexpr uint32_t rx_buffer(unsigned ring, uint32_t entry) noexcept {
    uint32_t at = kBuffers;
    for (unsigned r = 0u; r < ring; ++r)
        at += kRxPlace[r].entries * kBufferStride;
    return at + entry * kBufferStride;
}
inline constexpr uint32_t kCommandBuffers = rx_buffer(kRxRings, 0u);
inline constexpr uint32_t kDataBuffers =
    kCommandBuffers + kTxPlace[static_cast<unsigned>(TxRing::Commands)].entries * kBufferStride;
inline constexpr uint32_t kDataBufferCount = 1024u;
inline constexpr uint32_t kDmaMemoryUsed = kDataBuffers + kDataBufferCount * kBufferStride - kDmaMemory;
static_assert(kProbeWord < kBuffers &&
              kDmaMemoryUsed <= kDmaMemoryBytes - 0x4000u); /* the end is Bluetooth's */

inline constexpr uint32_t kInterrupts0 = 0xFu; /* receive rings 0 to 3 */
inline constexpr uint32_t kInterrupts1 = bit(0) | bit(4) | bit(6) | bit(8) | bit(21) | bit(26) | bit(27) |
                                         bit(29); /* events, sent, damaged, MCU */

template <class Bus> class Rings {
  public:
    explicit Rings(Bus &bus) noexcept : bus_(bus) {}

    /* The driver owns the chip and Linux's DMA has stopped. `interrupts`: let the engines raise their lines. */
    bool start(bool interrupts) noexcept {
        running_ = false;
        if (!disable()) return false;
        /* Linux may have left lines of the range in the caches. They must not be written back later. */
        bus_.discard_cache(kDmaMemory, kDmaMemoryBytes);
        for (unsigned r = 0u; r < kRxRings; ++r)
            prepare_rx(r);
        for (unsigned r = 0u; r < kTxRings; ++r)
            prepare_tx(r);
        bus_.barrier();
        for (unsigned r = 0u; r < kRxRings; ++r)
            place_ring(kRxPlace[r], kDmaRxRing, rx_ring_base(r), kRxPlace[r].entries - 1u);
        for (unsigned r = 0u; r < kTxRings; ++r)
            place_ring(kTxPlace[r], kDmaTxRing, tx_ring_base(r), 0u);
        set_windows();
        change(bus_, kDma0 + kDmaRxPriority, 0xF0u, 0xF0u);
        change(bus_, kDma1 + kDmaRxPriority, 0x2u, 0x2u);
        reset_indices();
        change(bus_, kWrapperAxi, bit(11), bit(11));
        for (const uint32_t dma : kDmaEngines) {
            const uint32_t want = kBurst | kWriteBackDone | kLittleEndian | kChainWindows |
                                  kOmitRxInfoPrefetch | kOmitTxInfo | kClockAlwaysOn |
                                  (dma == kDma1 ? kOmitRxInfo : 0u);
            change(bus_, dma + kDmaControl, want | kAddress36, want);
        }
        bus_.wr(kDma0 + kDmaInterruptEnable, interrupts ? kInterrupts0 : 0u);
        bus_.wr(kDma1 + kDmaInterruptEnable, interrupts ? kInterrupts1 : 0u);
        for (const uint32_t dma : kDmaEngines) {
            change(bus_, dma + kDmaControl, kTxOn | kRxOn, kTxOn | kRxOn);
            MT6893_RADIO_LOG(bus_, "DMA %u: control %#x with our rings\n", dma == kDma0 ? 0u : 1u,
                             bus_.rd(dma + kDmaControl));
        }
        change(bus_, kRingsAlive, bit(1), bit(1));
        running_ = true;
        return true;
    }

    /* No interrupts, no transfers. False: still busy, or out of reach: an access through a closed gate can stop the
     * whole bus. */
    bool stop() noexcept {
        running_ = false;
        if (!read_bus_state(bus_).on()) {
            MT6893_RADIO_LOG(bus_, "DMA out of reach: conn_infra is off or closed\n");
            return false;
        }
        for (const uint32_t dma : kDmaEngines)
            bus_.wr(dma + kDmaInterruptEnable, 0u);
        return disable();
    }
    bool running() const noexcept { return running_; }
    /* The chip has lost its power: no more access. */
    void forget() noexcept { running_ = false; }

    /* Send one buffer of the command ring: a command, or a management frame. False: the ring is full. */
    bool send_command(const void *data, uint32_t bytes) noexcept {
        constexpr unsigned kRing = static_cast<unsigned>(TxRing::Commands);
        if (!running_ || bytes == 0u || bytes > kCommandBytesMax || !tx_room(kRing)) return false;
        const uint32_t entry = tx_next_[kRing];
        const uint32_t buffer = kCommandBuffers + entry * kBufferStride;
        bus_.to_memory(buffer, data, bytes);
        push(kRing, buffer, bytes);
        return true;
    }

    /* Send one data frame: the chip fetches `bytes` of descriptor from `buffer`, which lies in kDataBuffers. */
    bool send_data(uint32_t buffer, uint32_t bytes) noexcept {
        constexpr unsigned kRing = static_cast<unsigned>(TxRing::Data0);
        if (!running_ || !tx_room(kRing)) return false;
        push(kRing, buffer, bytes);
        return true;
    }

    /* Entries of a send ring that the chip has fetched since the last call. */
    uint32_t reap(TxRing which) noexcept {
        const unsigned r = static_cast<unsigned>(which);
        const RingPlace &p = kTxPlace[r];
        const uint32_t chip = bus_.rd(p.dma + kDmaTxRing + p.number * 16u + 12u) & 0xFFFu;
        if (chip >= p.entries) return 0u; /* a dead bus */
        const uint32_t n = (chip + p.entries - tx_first_[r]) % p.entries;
        const uint32_t pending = (tx_next_[r] + p.entries - tx_first_[r]) % p.entries;
        if (n > pending) return 0u;
        tx_first_[r] = chip;
        return n;
    }
    uint32_t tx_pending(TxRing which) const noexcept {
        const unsigned r = static_cast<unsigned>(which);
        return (tx_next_[r] + kTxPlace[r].entries - tx_first_[r]) % kTxPlace[r].entries;
    }

    /* Copies the next received buffer, at most `space` bytes, and gives it back to the chip. Returns its length, 0 if
     * there is none. A buffer that is only a part of something longer is dropped and counted. */
    uint32_t receive(RxRing which, void *to, uint32_t space) noexcept {
        const unsigned r = static_cast<unsigned>(which);
        for (unsigned dropped = 0u; running_ && dropped < 8u; ++dropped) {
            const uint32_t at = rx_ring_base(r) + rx_next_[r] * kDescriptorBytes;
            uint32_t control = 0u;
            bus_.from_memory(&control, at + 4u, 4u);
            if ((control & kDone) == 0u) return 0u;
            bus_.barrier(); /* the flag first, then the data */
            const uint32_t bytes = field(control, 29u, 16u);
            const bool good = (control & kLastSegment) != 0u && !in_pieces_[r] && bytes != 0u &&
                              bytes <= kReceiveBytes && bytes <= space;
            in_pieces_[r] = (control & kLastSegment) == 0u;
            if (good) bus_.from_memory(to, rx_buffer(r, rx_next_[r]), bytes);
            give_rx(r, rx_next_[r]);
            bus_.barrier();
            bus_.wr(kRxPlace[r].dma + kDmaRxRing + kRxPlace[r].number * 16u + 8u, rx_next_[r]);
            rx_next_[r] = (rx_next_[r] + 1u) % kRxPlace[r].entries;
            if (good) return bytes;
            ++rx_dropped_;
        }
        return 0u;
    }
    uint32_t rx_dropped() const noexcept { return rx_dropped_; }

  protected:
    bool tx_room(unsigned r) const noexcept {
        return (tx_next_[r] + 1u) % kTxPlace[r].entries != tx_first_[r];
    }

    void push(unsigned r, uint32_t buffer, uint32_t bytes) noexcept {
        const uint32_t descriptor[4] = {buffer, bytes << 16 | kLastSegment, 0u, 0u};
        bus_.to_memory(tx_ring_base(r) + tx_next_[r] * kDescriptorBytes, descriptor, sizeof(descriptor));
        bus_.barrier(); /* buffer and descriptor before the index */
        tx_next_[r] = (tx_next_[r] + 1u) % kTxPlace[r].entries;
        bus_.wr(kTxPlace[r].dma + kDmaTxRing + kTxPlace[r].number * 16u + 8u, tx_next_[r]);
    }

    Bus &bus_;

  private:
    bool disable() noexcept {
        bool idle = true;
        for (const uint32_t dma : kDmaEngines) {
            change(bus_, dma + kDmaControl,
                   kTxOn | kRxOn | kChainWindows | kOmitRxInfoPrefetch | kOmitRxInfo | kOmitTxInfo, 0u);
            idle = poll(bus_, 100u, 1000u,
                        [&] { return (bus_.rd(dma + kDmaControl) & (kTxBusy | kRxBusy)) == 0u; }) &&
                   idle;
        }
        if (idle)
            reset_indices();
        else
            MT6893_RADIO_LOG(bus_, "the DMA does not stop\n");
        return idle;
    }

    void reset_indices() noexcept {
        for (const uint32_t dma : kDmaEngines) {
            bus_.wr(dma + kDmaResetTx, 0xFFFFFFFFu);
            bus_.wr(dma + kDmaResetRx, 0xFFFFFFFFu);
        }
    }

    void give_rx(unsigned r, uint32_t entry) noexcept {
        const uint32_t descriptor[4] = {rx_buffer(r, entry), kReceiveBytes << 16, 0u, 0u};
        bus_.to_memory(rx_ring_base(r) + entry * kDescriptorBytes, descriptor, sizeof(descriptor));
    }
    void prepare_rx(unsigned r) noexcept {
        for (uint32_t i = 0u; i < kRxPlace[r].entries; ++i)
            give_rx(r, i);
        rx_next_[r] = 0u;
        in_pieces_[r] = false;
    }
    /* Every ring that Linux used gets our memory, also the idle ones: the reset of the chip's index would otherwise
     * make it send what Linux had left in them. */
    void prepare_tx(unsigned r) noexcept {
        const uint32_t empty[4] = {0u, kDone, 0u, 0u};
        for (uint32_t i = 0u; i < kTxPlace[r].entries; ++i)
            bus_.to_memory(tx_ring_base(r) + i * kDescriptorBytes, empty, sizeof(empty));
        tx_next_[r] = tx_first_[r] = 0u;
    }
    void place_ring(const RingPlace &p, uint32_t group, uint32_t base, uint32_t index) noexcept {
        const uint32_t at = p.dma + group + p.number * 16u;
        bus_.wr(at, base);
        bus_.wr(at + 8u, index);
        bus_.wr(at + 4u, p.entries);
    }

    /* How the engines share their descriptor cache: consecutive windows of four. The data rings share the first
     * two windows until own_window() gives one its own. */
    void set_windows() noexcept {
        for (const uint32_t dma : kDmaEngines)
            change(bus_, dma + kDmaControl, kChainWindows, 0u);
        uint32_t window = 0x4u;
        const auto next = [&](uint32_t at, unsigned first, unsigned last) {
            for (unsigned i = first; i <= last; ++i, window += kWindowStep)
                bus_.wr(at + i * 4u, window);
        };
        next(kDma0 + kDmaRxWindow, 0u, 7u);
        next(kDma1 + kDmaRxWindow, 0u, 2u);
        data_window_ = window;
        next(kDma1 + kDmaTxWindow, 0u, 5u);
        for (unsigned i = 0u; i < 3u; ++i) {
            bus_.wr(kDma1 + kDmaTxWindow + i * 8u, data_window_);
            bus_.wr(kDma1 + kDmaTxWindow + i * 8u + 4u, data_window_ + kWindowStep);
        }
        next(kDma1 + kDmaTxWindow, 8u, 13u);
        next(kDma1 + kDmaTxWindow, 16u, 19u);
    }

    static constexpr uint32_t kWindowStep = 0x00400000u;
    uint32_t tx_next_[kTxRings] = {}, tx_first_[kTxRings] = {};
    uint32_t rx_next_[kRxRings] = {};
    bool in_pieces_[kRxRings] = {};
    uint32_t rx_dropped_ = 0u, data_window_ = 0u;
    bool running_ = false;
};

} // namespace malum::mt6893_wifi
