// SPDX-License-Identifier: MIT
#pragma once
/* 5 V out of the Retroid Pocket 4 Pro's USB-C port, for a device without a supply of its own (mt6893_port_power.cpp). Decisions
 * only, no hardware, so that tests/mt6893_port_power_test.cpp can check them on a Mac.
 *
 * The one rule: never 5 V while a cable gives power. A source gives a voltage as soon as it finds our resistor, a USB-A cable
 * always. So the port first has to be without one for two seconds while we show that resistor on both CC pins. Only then we
 * show the resistor of a source, for a moment once a second. A device answers with its own on exactly one pin. The voltage is
 * looked at again right before the switch, with the bus held. While we give 5 V only the device's resistor tells whether it is
 * still there, so without it they go off at once, and everything starts from the beginning.
 *
 * If all of macOS stops, in a panic or a hang, nobody switches them off. So the charger's own watchdog runs while they are on, as in
 * stock Android (en_otg_wdt in its device tree). NOT KNOWN: after how long it ends, whether it then switches the 5 V off, and whether
 * writing its register again restarts it. If that does not, the 5 V go off by themselves, which counts as a failure.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/power/supply/mt6360_charger.c (0x11, 0x15, 0x1A), drivers/usb/typec/tcpm/tcpci_mt6360.c
 * with our tree's changes (0x8F = 0x7A, 0x1C = 0x70). The port controller's standard registers are those of the USB Type-C Port
 * Controller Interface specification. The watchdog's two values are from the first bootloader's log. No code taken. */

#include <stdint.h>

#include "mt6893_charge_policy.hpp"

namespace malum::mt6893_port_power {

using mt6893_charge::kBoostReg;
using mt6893_charge::kRoleBoth;
using mt6893_charge::kRoleReg;

inline constexpr uint8_t kBoostVoltsReg = 0x15u; /* bits 7:2: 4.425 V + 25 mV each */
/* Bits 3:0: the current that it gives, 0.5 A with 0 and 3 A with 15. A device behind kRoleSource may take 0.5 A. */
inline constexpr uint8_t kBoostLimitReg = 0x1Au, kBoostLimitMask = 0x0Fu;
/* The charger's watchdog off and on: the two values that the first bootloader writes at every start (mt6360_enable_wdt in its log). */
inline constexpr uint8_t kWatchdogReg = mt6893_charge::kWatchdogReg, kWatchdogOff = 0x52u,
                         kWatchdogOn = 0xD2u;
inline constexpr uint8_t kFaultReg = 0x1Fu;   /* of the port controller; bits stay until they are written */
inline constexpr uint8_t kRoleSource = 0x05u; /* a source's resistor on both pins, 0.5 A */
inline constexpr uint8_t kFaults = 1u << 2 | 1u << 3; /* too much voltage, too much current */
/* The first bootloader leaves the port controller in its shipping mode, which sees a voltage but not what is plugged in, and with
 * a load on the port (0x8F = 0x52, 0x1C = 0x68, and no state of the pins). Linux's driver ends both at its start. */
inline constexpr uint8_t kModeReg = 0x8Fu, kModeAsleep = 0x52u, kModeAwake = 0x7Au, kControlAsleep = 0x68u;

inline constexpr int32_t boost_mv(uint8_t reg) noexcept {
    return 4425 + 25 * (reg >> 2);
}
/* For the owner of the bus: all that this driver writes besides what mt6893_charge::port_write_allowed() has. */
inline constexpr bool boost_write_allowed(uint8_t reg, uint8_t value) noexcept {
    return (reg == kBoostReg && value == 0u) || (reg == kBoostLimitReg && (value & kBoostLimitMask) == 0u) ||
           (reg == kWatchdogReg && (value == kWatchdogOff || value == kWatchdogOn));
}
/* Switching them on is not on that list. The owner of the bus lets it through only if both chips have said in the same session
 * that the port has no voltage, each time anew. */
class Empty {
  public:
    void read(uint8_t chip, uint8_t reg, uint8_t value) noexcept {
        if (chip == mt6893_charge::kPort && reg == mt6893_charge::kPowerReg)
            port_ = (value & (1u << 2 | 1u << 3)) == 1u << 3; /* it watches, and sees none */
        if (chip == mt6893_charge::kCharger && reg == mt6893_charge::kEventsReg)
            charger_ = (value & 1u << 7) == 0u;
    }
    bool take(uint8_t reg, uint8_t value) noexcept {
        const bool both = port_ && charger_;
        port_ = charger_ = false;
        return both && reg == kBoostReg && value == 1u;
    }

  private:
    bool port_ = false, charger_ = false;
};
inline constexpr bool role_write_allowed(uint8_t reg, uint8_t value) noexcept {
    return (reg == kRoleReg && value == kRoleSource) || (reg == kModeReg && value == kModeAwake);
}

struct Look {
    bool ok = false;
    uint8_t limit = 0u;
    uint8_t boost = 0u, volts = 0u, watchdog = 0u, events = 0u;                       /* the charger */
    uint8_t role = 0u, control = 0u, pins = 0u, power = 0u, fault = 0u, listens = 0u; /* the port */
    bool battery = false; /* has enough for this */
    bool talks = false;   /* mt6893_pd.cpp has a supply there, which may be without a voltage for a moment */
    uint32_t now_ms = 0u;
};

enum class Boost : uint8_t { Leave, On, Off };
/* What to do now, in this order: the boost, then one register of the port. And when to look again. */
struct Step {
    Boost boost = Boost::Leave;
    bool kick = false; /* the watchdog starts again */
    mt6893_charge::Port::Write port = {};
    uint32_t next_ms = 500u;
    const char *news = nullptr; /* for the log */
};

inline constexpr uint32_t kEmptyMs = 2000u, kAskEveryMs = 1000u, kFirstAnswerMs = 60u, kAnswerMs = 50u;
inline constexpr uint32_t kAnswers = 3u, kOnMs = 100u, kGoneLooks = 2u, kBlindLooks = 3u, kUpMs = 500u;
inline constexpr uint32_t kKickMs = 5000u;
/* Failures: one after the other, and in all. Only a minute without one, or another plug, begins the first count anew. */
inline constexpr uint32_t kAgainMs = 10000u, kMostFailures = 5u, kMostInAll = 10u, kWellMs = 60000u;
inline constexpr uint32_t kTooSoonMs = 2000u,
                          kMostTimes = 100u; /* a device that goes that soon counts as a failure */

/* Any sign of a voltage on the port, by either chip. */
inline constexpr bool powered(const Look &l) noexcept {
    return (l.power & 1u << 2) != 0u || (l.events & 1u << 7) != 0u;
}
/* A device's resistor on one pin, and none on the other, or a cable chip's. On both: something for debugging. */
inline constexpr bool device(uint8_t pins) noexcept {
    const uint32_t one = pins & 3u, two = pins >> 2 & 3u;
    return (pins & 0x30u) == 0u && ((one == 2u && two < 2u) || (two == 2u && one < 2u));
}
/* Why there must not be 5 V now, or null. */
inline constexpr const char *forbidden(const Look &l) noexcept {
    if (powered(l)) return "the port has a voltage";
    if (l.talks) return "a supply is plugged in, and the port talks to it";
    if ((l.boost & 1u) != 0u) return "somebody else gives 5 V";
    if (l.boost != 0u) return "charger register 0x11 HAS UNKNOWN BITS, the first number here; it has to be 0";
    if ((l.power & 1u << 3) == 0u || (l.power & (1u << 4 | 1u << 6)) != 0u)
        return "the port controller does not watch the voltage";
    if ((l.fault & kFaults) != 0u) return "the port controller reports too much voltage or current";
    if (l.watchdog != kWatchdogOff) return "the charger's watchdog is not as the bootloader leaves it";
    if (boost_mv(l.volts) < 4900 || boost_mv(l.volts) > 5300) return "the boost is not set to 5 V";
    if ((l.control & ~1u) != mt6893_charge::kControlPlain) return "the port controller has unknown settings";
    if (!l.battery) return "the battery is low, or not known";
    return nullptr;
}

/* After a start without Linux it first wakes the port controller, whatever malum_usb_5v says: the charger's driver needs it too, for
 * what a supply offers. The 5 V only with malum_usb_5v=1: nobody has tried them on the device yet. */
void start() noexcept;
/* 5 V off if this driver has switched them on, and the port shows a sink's resistor again. Waits at most `wait_ms` for the bus.
 * `quiet`: without a log line, for whoever must not wait for the console. */
bool quiesce(uint32_t wait_ms, bool quiet = false) noexcept;
/* For another thread, often: quiesce(), if they are on and this driver's thread has not looked after them for kSilentMs. */
inline constexpr uint32_t kSilentMs = 3000u;
void check_alive(uint32_t wait_ms) noexcept;

class Source {
  public:
    /* With every look, and the bus held until the step is done. `refused()` if it could not be. */
    Step step(const Look &l) noexcept {
        if (!l.ok) return blind();
        blind_ = 0u;
        switch (state_) {
        case State::Waits:
            return waits(l);
        case State::Asks:
            return asks(l);
        case State::On:
            return on(l);
        case State::Stops:
            return stops(l);
        case State::GivenUp:
            break;
        }
        return {};
    }
    /* What was to be written did not arrive, or did not stay. */
    void refused() noexcept {
        failed();
        state_ = state_ == State::On || state_ == State::Stops ? State::Stops : State::Waits;
        known_ = false;
        hold_ms_ = kAgainMs;
    }
    /* We have switched it on, or may have. */
    bool ours() const noexcept { return state_ == State::On || state_ == State::Stops; }
    bool given_up() const noexcept { return state_ == State::GivenUp; }

  private:
    enum class State : uint8_t { Waits, Asks, On, Stops, GivenUp };

    Step blind() noexcept {
        known_ = false; /* nobody knows what was plugged in meanwhile */
        ++blind_;
        if (state_ == State::On && blind_ >= kBlindLooks) return stop("the chips do not answer", true);
        if (state_ == State::Stops) return {Boost::Off, false, {}, kOnMs, nullptr};
        if (state_ == State::Asks) return back(kOnMs);
        return {Boost::Leave, false, {}, state_ == State::On ? kOnMs : 500u, nullptr};
    }
    Step waits(const Look &l) noexcept {
        const bool ours = l.role == kRoleSource; /* left over from asking */
        if (!ours && (failures_ >= kMostFailures || in_all_ >= kMostInAll || times_ >= kMostTimes)) {
            state_ = State::GivenUp;
            return {Boost::Leave, false, {}, 500u, "given up"};
        }
        const char *why = forbidden(l);
        if (!why && !ours && l.role != mt6893_charge::kRoleOne && l.role != mt6893_charge::kRoleTwo &&
            l.role != kRoleBoth)
            why = "the port shows unknown resistors";
        if (!why && !ours && (l.pins & 0xFu) != 0u) why = "a source is plugged in";
        if (why || !known_) {
            known_ = true;
            since_ms_ = l.now_ms;
            const char *news = why != why_ ? why : nullptr;
            why_ = why;
            if (ours) return {Boost::Leave, false, {kRoleReg, kRoleBoth}, 100u, news};
            return {Boost::Leave, false, {}, why ? 500u : 100u, news};
        }
        if (l.now_ms - since_ms_ < kEmptyMs + hold_ms_) return {Boost::Leave, false, {}, 100u, nullptr};
        mt6893_charge::Look port;
        port.listens = l.listens;
        const mt6893_charge::Port::Write next = mt6893_charge::Port::next(port, l.role, l.control);
        if (next.reg != 0u) {
            known_ = false; /* two seconds with this, too */
            return {Boost::Leave, false, next, 100u, nullptr};
        }
        /* Empty. "We are the sink" is missing if nobody has told the controller to look for a connection: after a start without Linux
         * it shows 00 with nothing plugged in, seen on the device (as_sink() has the same). That it is awake and watches the
         * voltage is known by now: forbidden() has looked. */
        if (l.pins != 0x10u && !(l.pins == 0u && l.role == kRoleBoth)) {
            why_ = "the port controller does not look at its pins";
            known_ = false;
            return {Boost::Leave, false, {}, 500u, why_};
        }
        hold_ms_ = 0u;
        answers_ = 0u;
        state_ = State::Asks;
        return {Boost::Leave, false, {kRoleReg, kRoleSource}, kFirstAnswerMs, nullptr};
    }
    Step asks(const Look &l) noexcept {
        if (forbidden(l)) {
            known_ = false;
            return back(100u);
        }
        if (l.role != kRoleSource || !device(l.pins)) {
            failures_ = 0u; /* nothing there: whatever failed is unplugged */
            since_ms_ = l.now_ms - kEmptyMs + kAskEveryMs;
            return back(100u);
        }
        if (++answers_ < kAnswers) return {Boost::Leave, false, {}, kAnswerMs, nullptr};
        state_ = State::On;
        since_ms_ = kicked_ms_ = l.now_ms;
        gone_ = 0u;
        ++times_;
        return {Boost::On, false, {}, kOnMs, "a device is plugged in: 5 V on"};
    }
    Step on(const Look &l) noexcept {
        const uint32_t for_ms = l.now_ms - since_ms_;
        const bool up = for_ms >= kUpMs;
        if ((l.boost & 1u) == 0u) return stop("the charger has switched them off", true);
        if ((l.watchdog & 1u << 7) == 0u) return stop("the charger's watchdog has stopped", true);
        if ((l.fault & kFaults) != 0u) return stop("too much voltage or current at the port", true);
        if (!l.battery) return stop("the battery is low", false);
        const bool there = l.role == kRoleSource && device(l.pins);
        if (there && (powered(l) || !up)) {
            gone_ = 0u;
            if (for_ms >= kWellMs) failures_ = 0u;
            Step s;
            s.next_ms = kOnMs;
            s.kick = l.now_ms - kicked_ms_ >= kKickMs;
            if (s.kick) kicked_ms_ = l.now_ms;
            return s;
        }
        if (++gone_ < kGoneLooks) return {Boost::Leave, false, {}, kOnMs / 2u, nullptr};
        if (there) return stop("they do not arrive at the port", true);
        if (for_ms < kTooSoonMs) return stop("the device is gone already", true);
        failures_ = 0u;
        return stop("the device is gone", false);
    }
    /* Until the charger says that it is off. */
    Step stops(const Look &l) noexcept {
        if ((l.boost & 1u) != 0u || (l.watchdog & 1u << 7) != 0u)
            return {Boost::Off, false, {}, kOnMs, nullptr};
        state_ = State::Waits;
        known_ = false;
        return {Boost::Off, false, {kRoleReg, kRoleBoth}, 100u, nullptr};
    }

    void failed() noexcept {
        ++failures_;
        ++in_all_;
    }
    Step stop(const char *why, bool counts) noexcept {
        if (counts) {
            failed();
            hold_ms_ = kAgainMs;
        }
        state_ = State::Stops;
        return {Boost::Off, false, {}, 10u, why};
    }
    Step back(uint32_t next_ms) noexcept {
        state_ = State::Waits;
        return {Boost::Leave, false, {kRoleReg, kRoleBoth}, next_ms, nullptr};
    }

    State state_ = State::Waits;
    bool known_ = false; /* since_ms_ counts */
    uint32_t since_ms_ = 0u, hold_ms_ = 0u, kicked_ms_ = 0u;
    uint32_t answers_ = 0u, gone_ = 0u, blind_ = 0u, failures_ = 0u, in_all_ = 0u, times_ = 0u;
    const char *why_ = nullptr;
};

} // namespace malum::mt6893_port_power
