// SPDX-License-Identifier: MIT
#pragma once
/* What Wi-Fi and Bluetooth both do with the subsystem's power (mt6893_radio_power.hpp): give back what their processors
 * needed or left behind, and take the subsystem over from Linux.
 *
 * The caller holds one lock around every function here and in Power, since the radios run in threads of their own. Beyond
 * mt6893_connsys.hpp, Bus has the three pmic_ operations of mt6893_radio_power.hpp, which must refuse whatever radio_write()
 * of mt6893_pmic.hpp refuses. */

#include "mt6893_connsys.hpp"
#include "mt6893_radio_power.hpp"

namespace malum::mt6893_connsys {

using mt6893_radio_power::Awake;
using mt6893_radio_power::Power;
using mt6893_radio_power::Radio;

/* A firmware keeps a lock for far less than this. */
inline constexpr unsigned kGiveBackTries = 5u;
inline constexpr uint32_t kGiveBackPauseMs = 2u;

/* The clocks that a radio's processor needs while it starts. If they cannot be given back because the firmware has their
 * lock, the use still counts and they go on running. So that is remembered here and done at the next chance: at the latest
 * when the radio stops. */
template <class Bus> class StartClocks {
  public:
    StartClocks(Bus &bus, Power<Bus> &power) noexcept : bus_(bus), power_(power) {}

    /* Both need a wake request. */
    bool take() noexcept { return power_.bus_clocks(true); }
    void give_back() noexcept {
        ++owed_;
        if (!settle()) MT6893_RADIO_LOG(bus_, "the start clocks STAY ON for now\n");
    }
    /* False: some are still on. The caller's lock is held throughout a start, so nobody else uses them now. If the subsystem
     * went off meanwhile, no use counts any more, and asking is harmless. */
    bool settle() noexcept {
        for (unsigned i = 0u; owed_ != 0u && i < kGiveBackTries; ++i) {
            if (i != 0u) bus_.ms(kGiveBackPauseMs);
            while (owed_ != 0u && power_.bus_clocks(false))
                --owed_;
        }
        return owed_ == 0u;
    }

  private:
    Bus &bus_;
    Power<Bus> &power_;
    uint32_t owed_ = 0u;
};

/* A firmware that is off can no longer take back its vote for the radio chip's clock. Needs a wake request. */
template <class Bus> void take_back_vote(Bus &bus, Power<Bus> &power, uint32_t vote) noexcept {
    for (unsigned i = 0u; i < kGiveBackTries; ++i) {
        if (i != 0u) bus.ms(kGiveBackPauseMs);
        if (power.clock_vote(vote, false)) return;
    }
    MT6893_RADIO_LOG(bus, "vote %u for the radio chip's clock STAYS\n", static_cast<unsigned>(vote));
}

/* The way from what Linux left running to no power at all. Its DMA must be quiet first: a transfer that is cut in the
 * middle can block the bus. False: something stays on, and the subsystem must not be used. */
template <class Bus> bool switch_off_linux(Bus &bus, Power<Bus> &power) noexcept {
    Subsystem<Bus> chip(bus);
    if (chip.look() && chip.firmware_ready()) {
        if (!chip.wake() || !chip.own()) {
            MT6893_RADIO_LOG(bus, "no answer: switching it off as it is\n");
        } else if (!chip.stop_dma()) {
            MT6893_RADIO_LOG(bus, "the DMA does not stop. Subsystem and rails stay on, as Linux left them\n");
            return false;
        }
    }
    MT6893_RADIO_LOG(bus, "switching off what Linux left\n");
    return power.force_off(); /* switch_on() waits */
}

} // namespace malum::mt6893_connsys
