// SPDX-License-Identifier: MIT
//
// Hardware facts from MediaTek's public "MT7981B Platform: Registers" (another chip with nearly the same block), Fuchsia's
// mt8167-i2c-regs.h and mt8167-i2c.cc, and measurements on the device. Control bits 8 and 9, the register 0x90 and the
// two handshake resets are known only from Linux (GPL-2.0): drivers/i2c/busses/i2c-mt65xx.c. Written from a fact sheet
// alone, without the old code or the Linux drivers at hand. No code taken.
//
// One two-wire (I2C) bus of the MT6893: a controller and the DMA channel that
// belongs to it. Freestanding C++20: no library, no allocation, no exceptions,
// nothing to construct at start-up.
//
// The caller opens the clocks, disables the interrupt, sets pins and timing,
// and never lets two calls for one bus overlap.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_twowire {

// Try `true` only if errands after a missing reply fail on the device. It adds
// the two handshake resets, whose effect is not documented, to every recovery.
inline constexpr bool kResetHandshakes = false;

inline constexpr size_t kMostBytes = 32;    // each way, per errand
inline constexpr size_t kLeastMemory = 256; // the memory the caller provides
inline constexpr size_t kCacheLine = 64;

inline constexpr uint32_t kErrandLimitUs = 20'000;
inline constexpr uint32_t kStoreLimitUs = 1'000; // channel idle after "completed"
inline constexpr uint32_t kStopLimitUs = 1'000;  // STOP after an error event
inline constexpr uint32_t kGentleResetLimitUs = 100;
inline constexpr uint32_t kResetHoldUs = 10;
inline constexpr uint32_t kLookEveryUs = 10;

enum class Verdict : uint8_t {
    Done,      // completed; everything received is in `in`
    Malformed, // the errand makes no sense; no register was touched
    NoReply,   // an address or a byte was not acknowledged
    LostBus,   // arbitration lost
    TimedOut,  // no usable end within the limit, or the bus could not be brought to rest
    NotStored, // completed, but the channel did not finish storing; `in` is unchanged
};

// Only `out`: a send. Only `in`: a receive with START and STOP of its own.
// Both: joined by a repeated START. A count of 0 means "not this way".
struct Errand {
    uint32_t chip = 0; // 7 bits; wider, so that a wrong one is refused and not cut off
    const uint8_t *out = nullptr;
    size_t out_count = 0;
    uint8_t *in = nullptr;
    size_t in_count = 0;
    bool may_sleep = false;
};

// Uncached memory that the channel can reach, for this bus alone.
struct Memory {
    volatile uint8_t *bytes = nullptr;
    uint64_t dma_address = 0; // a multiple of 64, below 2^36
    size_t size = 0;          // kLeastMemory or more
};

// Controller: rd16(offset), wr16(offset, value).
// Channel:    rd32(offset), wr32(offset, value).
// Time:       now_us() (64 bits), spin_us(n), sleep_ms(n), barrier().
template <class Controller, class Channel, class Time, bool WithHandshakeResets = kResetHandshakes>
class Bus {
  public:
    constexpr Bus(Controller &controller, Channel &channel, Time &time, Memory memory) noexcept
        : ctl_(controller), dma_(channel), time_(time), memory_(memory) {}

    Bus(const Bus &) = delete;
    Bus &operator=(const Bus &) = delete;

    // Brings both blocks to rest from any state. False: the channel cannot be
    // stopped (or the memory is unsuitable), and no errand will be started.
    bool make_idle() noexcept {
        // Another system may have left a transaction that is still running. It
        // gets the time any transaction gets, because a reset in the middle of
        // a good one would disturb the chips.
        return settle(kErrandLimitUs, false);
    }

    Verdict carry_out(const Errand &errand) noexcept {
        if (!makes_sense(errand)) {
            return Verdict::Malformed;
        }
        events_ = 0;

        // Before the memory is touched: a channel that still runs could store
        // into it, or send the new bytes as part of something old.
        if ((!at_rest_ || channel_busy()) && !make_idle()) {
            return Verdict::TimedOut;
        }

        for (size_t i = 0; i < errand.out_count; ++i) {
            memory_.bytes[kOutPlace + i] = errand.out[i];
        }
        describe(errand);
        start(errand);

        const Verdict verdict = await_end(errand.may_sleep);
        ctl_.wr16(kCtlEventMask, 0);

        if (verdict != Verdict::Done) {
            // After a timeout there is no point in waiting for the STOP too.
            settle(verdict == Verdict::TimedOut ? 0 : kStopLimitUs, true);
            return verdict;
        }

        // "Completed" speaks of the bus. Only the channel knows about memory.
        if (!within(kStoreLimitUs, false, [this] { return !channel_busy(); })) {
            settle(kStopLimitUs, true);
            // A send is complete once the chip has taken it, whatever the channel does.
            return errand.in_count != 0 ? Verdict::NotStored : Verdict::Done;
        }
        time_.barrier();
        for (size_t i = 0; i < errand.in_count; ++i) {
            errand.in[i] = memory_.bytes[kInPlace + i];
        }
        return Verdict::Done;
    }

    // What the event register showed at the end of the last transaction; 0 if
    // the last errand was not started because the bus was not at rest.
    uint16_t last_events() const noexcept { return events_; }

  private:
    // --- Controller, 16 bits ---
    static constexpr uint32_t kCtlChip = 0x04;
    static constexpr uint32_t kCtlEventMask = 0x08;
    static constexpr uint32_t kCtlEvents = 0x0C;
    static constexpr uint32_t kCtlControl = 0x10;
    static constexpr uint32_t kCtlFirstCount = 0x14;
    static constexpr uint32_t kCtlParts = 0x18;
    static constexpr uint32_t kCtlStart = 0x24;
    static constexpr uint32_t kCtlOpenDrain = 0x34;
    static constexpr uint32_t kCtlFifoEmpty = 0x38;
    static constexpr uint32_t kCtlSecondCount = 0x44;
    static constexpr uint32_t kCtlReset = 0x50;

    // High half, START/STOP, low half, high-speed mode, data line, divider,
    // compare point. The layer above sets them; a reset may clear them.
    static constexpr uint32_t kCtlTiming[] = {0x20, 0x28, 0x2C, 0x30, 0x3C, 0x48, 0x90};
    static constexpr size_t kTimingCount = sizeof(kCtlTiming) / sizeof(kCtlTiming[0]);

    static constexpr uint16_t kEvCompleted = 1u << 0;
    static constexpr uint16_t kEvNoAck = (1u << 1) | (1u << 2);
    static constexpr uint16_t kEvLostBus = 1u << 3;
    // Timeout, DMA handshake error, bus error. Not known to exist on this chip.
    // If one shows with "completed", the bytes are not trusted.
    static constexpr uint16_t kEvSuspect = (1u << 5) | (1u << 6) | (1u << 8);
    static constexpr uint16_t kEvAll = 0x01FF;
    static constexpr uint16_t kEvUnmasked = 0x001F; // the only mask tried on the device

    static constexpr uint16_t kCoRepeatedStart = 1u << 1;
    static constexpr uint16_t kCoByDma = 1u << 2;
    static constexpr uint16_t kCoWaitForClock = 1u << 3;
    static constexpr uint16_t kCoTurnAround = 1u << 4;
    static constexpr uint16_t kCoCheckAck = 1u << 5;
    static constexpr uint16_t kCoDmaAck = 1u << 8;
    static constexpr uint16_t kCoDmaAsync = 1u << 9;
    static constexpr uint16_t kControlAlways =
        kCoByDma | kCoWaitForClock | kCoCheckAck | kCoDmaAck | kCoDmaAsync;
    static constexpr uint16_t kControlJoined = kControlAlways | kCoRepeatedStart | kCoTurnAround;

    static constexpr uint16_t kStGo = 1u << 0;
    static constexpr uint16_t kStNextPart = 1u << 14; // used with sends and receives, not joined

    static constexpr uint16_t kOpenDrainBoth = 0x0003;
    static constexpr uint16_t kReCircuits = 1u << 0;
    static constexpr uint16_t kReHandshake = 1u << 5;

    // --- DMA channel, 32 bits ---
    static constexpr uint32_t kDmaFinished = 0x00;
    static constexpr uint32_t kDmaInterrupts = 0x04;
    static constexpr uint32_t kDmaStart = 0x08;
    static constexpr uint32_t kDmaReset = 0x0C;
    static constexpr uint32_t kDmaDirection = 0x18;
    static constexpr uint32_t kDmaOutAddress = 0x1C;
    static constexpr uint32_t kDmaInAddress = 0x20;
    static constexpr uint32_t kDmaOutCount = 0x24;
    static constexpr uint32_t kDmaInCount = 0x28;
    static constexpr uint32_t kDmaOutAddressHigh = 0x54;
    static constexpr uint32_t kDmaInAddressHigh = 0x58;

    static constexpr uint32_t kDmaBusy = 1u << 0;
    static constexpr uint32_t kDmaGentle = 1u << 0;
    static constexpr uint32_t kDmaHard = 1u << 1;
    static constexpr uint32_t kDmaHandshake = 1u << 2;
    static constexpr uint32_t kDirToMemory = 1u << 0;
    static constexpr uint32_t kDirForTwoWire = (1u << 2) | (1u << 4);
    static constexpr uint32_t kDirTurnAround = 1u << 9;

    // Sent and received bytes never share a cache line.
    static constexpr size_t kOutPlace = 0;
    static constexpr size_t kInPlace = kCacheLine;
    static_assert(kMostBytes <= kCacheLine && kInPlace + kMostBytes <= kLeastMemory);

    // A 32-bit clock would wrap after 71 minutes, in the middle of a wait.
    static_assert(sizeof(decltype(static_cast<Time *>(nullptr)->now_us())) == 8);

    static constexpr bool makes_sense(const Errand &e) noexcept {
        return e.chip <= 0x7F && (e.out_count != 0 || e.in_count != 0) && e.out_count <= kMostBytes &&
               e.in_count <= kMostBytes && (e.out_count == 0 || e.out != nullptr) &&
               (e.in_count == 0 || e.in != nullptr);
    }

    constexpr bool memory_fits() const noexcept {
        constexpr uint64_t kReach = uint64_t{1} << 36;
        return memory_.bytes != nullptr && memory_.size >= kLeastMemory &&
               memory_.dma_address % kCacheLine == 0 && memory_.dma_address <= kReach - kLeastMemory;
    }

    bool controller_busy() noexcept { return (ctl_.rd16(kCtlStart) & kStGo) != 0; }
    bool channel_busy() noexcept { return (dma_.rd32(kDmaStart) & kDmaBusy) != 0; }

    // Looks until `look` says true or the limit is over. The clock is read
    // BEFORE each look: a thread that was away for long then still sees what
    // happened meanwhile, and gives up only after a look past the limit.
    template <class Look> bool within(uint32_t limit_us, bool may_sleep, Look look) noexcept {
        const uint64_t begin = time_.now_us();
        for (;;) {
            const uint64_t before_look = time_.now_us();
            if (look()) {
                return true;
            }
            if (before_look - begin >= limit_us) {
                return false;
            }
            if (may_sleep) {
                time_.sleep_ms(1);
            } else {
                time_.spin_us(kLookEveryUs);
            }
        }
    }

    // Everything that the two blocks have to know. Nothing runs yet.
    void describe(const Errand &e) noexcept {
        const bool sends = e.out_count != 0;
        const bool joined = sends && e.in_count != 0;

        ctl_.wr16(kCtlEvents, kEvAll);
        ctl_.wr16(kCtlFifoEmpty, 1); // before the channel starts, or its first bytes are lost
        ctl_.wr16(kCtlChip, static_cast<uint16_t>((e.chip << 1) | (sends ? 0u : 1u)));
        ctl_.wr16(kCtlFirstCount, static_cast<uint16_t>(sends ? e.out_count : e.in_count));
        if (joined) {
            ctl_.wr16(kCtlSecondCount, static_cast<uint16_t>(e.in_count));
        }
        ctl_.wr16(kCtlParts, joined ? 2 : 1);
        ctl_.wr16(kCtlControl, joined ? kControlJoined : kControlAlways);

        // Both halves are written every time, so that an unused one never
        // points to where some other system had its memory.
        const uint64_t out_at = memory_.dma_address + kOutPlace;
        const uint64_t in_at = memory_.dma_address + kInPlace;
        uint32_t direction = kDirForTwoWire;
        if (joined) {
            direction |= kDirTurnAround;
        } else if (!sends) {
            direction |= kDirToMemory;
        }
        dma_.wr32(kDmaFinished, 0);
        dma_.wr32(kDmaDirection, direction);
        dma_.wr32(kDmaOutAddress, static_cast<uint32_t>(out_at));
        dma_.wr32(kDmaOutAddressHigh, static_cast<uint32_t>(out_at >> 32));
        dma_.wr32(kDmaOutCount, static_cast<uint32_t>(e.out_count));
        dma_.wr32(kDmaInAddress, static_cast<uint32_t>(in_at));
        dma_.wr32(kDmaInAddressHigh, static_cast<uint32_t>(in_at >> 32));
        dma_.wr32(kDmaInCount, static_cast<uint32_t>(e.in_count));
    }

    void start(const Errand &e) noexcept {
        const bool joined = e.out_count != 0 && e.in_count != 0;
        ctl_.wr16(kCtlEventMask, kEvUnmasked);
        time_.barrier(); // the bytes to send are in memory before the channel looks
        dma_.wr32(kDmaStart, kDmaBusy);
        ctl_.wr16(kCtlStart, joined ? kStGo : static_cast<uint16_t>(kStGo | kStNextPart));
    }

    Verdict await_end(bool may_sleep) noexcept {
        const bool ended = within(kErrandLimitUs, may_sleep, [this] {
            events_ = ctl_.rd16(kCtlEvents);
            return (events_ & (kEvCompleted | kEvNoAck | kEvLostBus)) != 0;
        });
        if (!ended) {
            return Verdict::TimedOut;
        }
        // Lost first: after that, a missing acknowledge was meant for the
        // other master and says nothing about our chip.
        if ((events_ & kEvLostBus) != 0) {
            return Verdict::LostBus;
        }
        if ((events_ & kEvNoAck) != 0) {
            return Verdict::NoReply;
        }
        return (events_ & kEvSuspect) != 0 ? Verdict::TimedOut : Verdict::Done;
    }

    // Brings both blocks to rest. `after_failure` resets them in any case:
    // their handshake may have stopped halfway even if both look idle.
    // Otherwise they are reset only if something is visibly left over, because
    // a controller reset can disturb the lines.
    bool settle(uint32_t patience_us, bool after_failure) noexcept {
        at_rest_ = false;
        ctl_.wr16(kCtlEventMask, 0);
        dma_.wr32(kDmaInterrupts, 0);

        // After an error event the controller still sends its STOP. A reset now
        // would cut that off.
        const bool ended = within(patience_us, false, [this] { return !controller_busy(); });

        bool stopped = true;
        // A reset bit that is still set stems from a system that was
        // interrupted between setting it and taking it back.
        if (after_failure || !ended || channel_busy() || dma_.rd32(kDmaReset) != 0) {
            reset_controller();
            stopped = stop_channel();
        }

        // Only now: a running channel would fill the FIFO again, and a running
        // controller would raise new events.
        ctl_.wr16(kCtlOpenDrain, kOpenDrainBoth);
        ctl_.wr16(kCtlFifoEmpty, 1);
        ctl_.wr16(kCtlEvents, kEvAll);
        dma_.wr32(kDmaFinished, 0);

        at_rest_ = stopped && memory_fits();
        return at_rest_;
    }

    void reset_controller() noexcept {
        // Whether the reset clears the timing is not known, so carry it over.
        uint16_t timing[kTimingCount];
        for (size_t i = 0; i < kTimingCount; ++i) {
            timing[i] = ctl_.rd16(kCtlTiming[i]);
        }
        ctl_.wr16(kCtlReset, WithHandshakeResets ? kReCircuits | kReHandshake : kReCircuits);
        time_.spin_us(kResetHoldUs);
        ctl_.wr16(kCtlReset, 0);
        for (size_t i = 0; i < kTimingCount; ++i) {
            ctl_.wr16(kCtlTiming[i], timing[i]);
        }
    }

    // True if the channel is idle for certain and cannot touch memory any more.
    bool stop_channel() noexcept {
        dma_.wr32(kDmaReset, kDmaGentle);
        const bool gentle_worked = within(kGentleResetLimitUs, false, [this] {
            return !channel_busy() && (dma_.rd32(kDmaReset) & kDmaGentle) == 0;
        });
        if (!gentle_worked) {
            // It had its time to let a memory access end; now cut it off.
            dma_.wr32(kDmaReset, kDmaHard);
            time_.spin_us(kResetHoldUs);
            dma_.wr32(kDmaReset, 0);
        }
        if constexpr (WithHandshakeResets) {
            dma_.wr32(kDmaReset, kDmaHandshake);
            time_.spin_us(kResetHoldUs);
            dma_.wr32(kDmaReset, 0);
        }
        return !channel_busy();
    }

    Controller &ctl_;
    Channel &dma_;
    Time &time_;
    Memory memory_;
    uint16_t events_ = 0;
    // False until the blocks were brought to rest once, and after a failure
    // that could not be cleaned up. No transaction starts while it is false.
    bool at_rest_ = false;
};

} // namespace malum::mt6893_twowire
