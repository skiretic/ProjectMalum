// SPDX-License-Identifier: MIT
#pragma once
/* The MT6893's radio subsystem as the driver finds it: is it on, who has it, and how to silence its DMA.
 *
 * Linux has no shutdown path for it, so after kexec the Wi-Fi processor still runs its firmware and the DMA engines may
 * still write received frames into kDmaMemory. That range is outside macOS's RAM, but has to be quiet before we use it.
 *
 * Bus is the access to the hardware: the kext's (mt6893_connsys.cpp) or a model of the chip in the tests. It has
 *   uint32_t rd(uint32_t address); void wr(uint32_t address, uint32_t value);
 *   void us(uint32_t); void ms(uint32_t); uint64_t now_us();   waits; ms() may sleep
 *   void barrier();                                             everything before it has reached the device
 *   void to_memory(uint32_t address, const void *, uint32_t bytes); void from_memory(void *, uint32_t, uint32_t);
 *   void discard_cache(uint32_t address, uint32_t bytes);       nothing of the range is left in a cache
 *   template <class... A> void log(const char *format, A...);
 * Memory addresses are physical and 4-byte aligned; a length is rounded up to 4.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/misc/mediatek/connectivity/conninfra/platform/mt6893/mt6893_pos.c, the
 * vendor's, not in mainline. No code taken. */

#include "mt6893_connsys_regs.hpp"

/* One call for each line: other threads print too. */
#define MT6893_RADIO_LOG(bus, format, ...) (bus).log("[MT6893-CONNSYS] " format __VA_OPT__(, ) __VA_ARGS__)

namespace malum::mt6893_connsys {

struct BusState {
    uint32_t power, rx, tx, clock, rails;
    bool on() const noexcept {
        return (power & bit(1)) != 0u && (rx & bit(2)) == 0u && (tx & bit(13)) == 0u &&
               (clock & bit(0)) != 0u;
    }
};

/* Reads only registers of blocks that are always on. */
template <class Bus> BusState read_bus_state(Bus &bus) noexcept {
    return {bus.rd(kPowerStatus), bus.rd(kBusSleepRx), bus.rd(kBusSleepTx), bus.rd(kHostClock),
            bus.rd(kRailMode)};
}

template <class Bus, class Done> bool poll(Bus &bus, unsigned tries, unsigned every_us, Done done) noexcept {
    for (unsigned i = 0u;; ++i) {
        if (done()) return true;
        if (i + 1u >= tries) return false;
        if (every_us >= 1000u)
            bus.ms(every_us / 1000u);
        else
            bus.us(every_us);
    }
}

template <class Bus> void change(Bus &bus, uint32_t at, uint32_t mask, uint32_t value) noexcept {
    bus.wr(at, (bus.rd(at) & ~mask) | (value & mask));
}

template <class Bus> class Subsystem {
  public:
    explicit Subsystem(Bus &bus) noexcept : bus_(bus) {}

    /* Nothing below may be called unless this returned true, and not after the subsystem was switched off. */
    bool look() noexcept {
        const BusState s = read_bus_state(bus_);
        const bool on = s.on();
        MT6893_RADIO_LOG(bus_, "power %#x bus %#x %#x clock %#x rails %#x: %s\n", s.power, s.rx, s.tx,
                         s.clock, s.rails, on ? "on" : "off or closed");
        if (!on) return false;
        /* Reads only. The firmware may be asleep; these registers answer anyway. */
        const uint32_t ready = bus_.rd(kWifiReady), own = bus_.rd(kWifiOwn);
        MT6893_RADIO_LOG(bus_,
                         "host csr: state %#x sleep %#x mcu %#x, Wi-Fi firmware %s (%#x), owner %s (%#x)\n",
                         bus_.rd(kHostStatus), bus_.rd(kSleepStatus), bus_.rd(kMcuState),
                         (ready & 3u) == 3u ? "runs" : "does not run", ready,
                         (own & bit(2)) != 0u ? "firmware" : "driver", own);
        firmware_ready_ = ready != kDeadRead && (ready & 3u) == 3u;
        return true;
    }
    bool firmware_ready() const noexcept { return firmware_ready_; }

    bool wake() noexcept {
        if (!read_bus_state(bus_).on()) return false;
        bus_.wr(kWakeWifi, bus_.rd(kWakeWifi) | 1u);
        const bool awake = poll(bus_, 10u, 1000u, [&] { return (bus_.rd(kSleepStatus) & bit(5)) == 0u; });
        const uint32_t id = awake ? bus_.rd(kInfraId) : 0u;
        if (id == kInfraIdValue) return true;
        MT6893_RADIO_LOG(bus_, "%s: id %#x\n", awake ? "unknown subsystem" : "does not wake up", id);
        release_wake();
        return false;
    }
    void release_wake() noexcept { bus_.wr(kWakeWifi, bus_.rd(kWakeWifi) & ~1u); }

    /* Until this succeeds the firmware may put the DMA engines to sleep: do not touch them. */
    bool own() noexcept {
        /* Asked again and again: one request, sent while the processor falls asleep, can be lost. */
        for (unsigned request = 1u; request <= kOwnRequests; ++request) {
            bus_.wr(kWifiOwn, 2u);
            if (!poll(bus_, 50u, 1000u, [&] {
                    const uint32_t v = bus_.rd(kWifiOwn);
                    return v != kDeadRead && (v & bit(2)) == 0u;
                }))
                continue;
            if (request != 1u)
                MT6893_RADIO_LOG(bus_, "the firmware gave up the chip after %u requests\n", request);
            return true;
        }
        MT6893_RADIO_LOG(bus_,
                         "the firmware does not give up the chip: owner %#x state %#x sleep %#x mcu %#x\n",
                         bus_.rd(kWifiOwn), bus_.rd(kHostStatus), bus_.rd(kSleepStatus), bus_.rd(kMcuState));
        return false;
    }

    /* Needs own(). Interrupts off, engines stopped. False: an engine is still busy, so its memory is not ours. */
    bool stop_dma() noexcept {
        bool idle = true;
        for (const uint32_t dma : kDmaEngines) {
            const uint32_t before = bus_.rd(dma + kDmaInterruptEnable);
            bus_.wr(dma + kDmaInterruptEnable, 0u);
            const uint32_t after = bus_.rd(dma + kDmaInterruptEnable);
            MT6893_RADIO_LOG(bus_, "DMA %u: interrupts %#x -> %#x\n", dma == kDma0 ? 0u : 1u, before, after);
            if (after != 0u) bus_.wr(dma + kDmaInterruptClear, 0xFFFFFFFFu);
        }
        for (const uint32_t dma : kDmaEngines) {
            const uint32_t before = bus_.rd(dma + kDmaControl);
            change(bus_, dma + kDmaControl, kTxOn | kRxOn, 0u);
            const bool ok = wait_idle(dma);
            MT6893_RADIO_LOG(bus_, "DMA %u: control %#x -> %#x, %s\n", dma == kDma0 ? 0u : 1u, before,
                             bus_.rd(dma + kDmaControl), ok ? "idle" : "STILL BUSY");
            idle = idle && ok;
        }
        return idle;
    }

    bool wait_idle(uint32_t dma) noexcept {
        return poll(bus_, 100u, 1000u,
                    [&] { return (bus_.rd(dma + kDmaControl) & (kTxBusy | kRxBusy)) == 0u; });
    }

  private:
    static constexpr unsigned kOwnRequests = 40u;
    Bus &bus_;
    bool firmware_ready_ = false;
};

} // namespace malum::mt6893_connsys
