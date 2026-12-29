#pragma once
/* 5 V out of the Retroid Pocket 4 Pro's USB-C port, for a device without a supply of its own (mt6893_port_power.cpp). Decisions
 * only, no hardware, so that tests/mt6893_port_power_test.cpp can check them on a Mac.
 *
 * The one rule: never 5 V while a cable gives power. A source gives a voltage as soon as it finds our resistor, a USB-A cable
 * always. So the port first has to be without one for two seconds while we show that resistor on both CC pins. Only then we
 * show the resistor of a source, for a moment once a second. A device answers with its own on exactly one pin. The voltage is
 * looked at again right before the switch, with the bus held. While we give 5 V only the device's resistor tells whether it is
 * still there, so without it they go off at once, and everything starts from the beginning. */

#include <stdint.h>

#include "mt6893_charge_policy.hpp"

namespace malum::mt6893_port_power {

using mt6893_charge::kBoostReg;
using mt6893_charge::kRoleBoth;
using mt6893_charge::kRoleReg;

inline constexpr uint8_t kBoostVoltsReg = 0x15u; /* bits 7:2: 4.425 V + 25 mV each */
inline constexpr uint8_t kBoostLimitReg = 0x1Au; /* only for the log */
inline constexpr uint8_t kFaultReg = 0x1Fu;   /* of the port controller; bits stay until they are written */
inline constexpr uint8_t kRoleSource = 0x05u; /* a source's resistor on both pins, 0.5 A */
inline constexpr uint8_t kFaults = 1u << 2 | 1u << 3; /* too much voltage, too much current */

inline constexpr int32_t boost_mv(uint8_t reg) noexcept {
    return 4425 + 25 * (reg >> 2);
}
/* For the owner of the bus: all that this driver writes besides what mt6893_charge::port_write_allowed() has. */
inline constexpr bool boost_write_allowed(uint8_t reg, uint8_t value) noexcept {
    return reg == kBoostReg && value <= 1u;
}
inline constexpr bool role_write_allowed(uint8_t reg, uint8_t value) noexcept {
    return reg == kRoleReg && value == kRoleSource;
}

struct Look {
    bool ok = false;
    uint8_t boost = 0u, volts = 0u, watchdog = 0u, events = 0u;                       /* the charger */
    uint8_t role = 0u, control = 0u, pins = 0u, power = 0u, fault = 0u, listens = 0u; /* the port */
    bool battery = false; /* has enough for this */
    uint32_t now_ms = 0u;
};

enum class Boost : uint8_t { Leave, On, Off };
/* What to do now, in this order: the boost, then one register of the port. And when to look again. */
struct Step {
    Boost boost = Boost::Leave;
    mt6893_charge::Port::Write port = {};
    uint32_t next_ms = 500u;
    const char *news = nullptr; /* for the log */
};

inline constexpr uint32_t kEmptyMs = 2000u, kAskEveryMs = 1000u, kFirstAnswerMs = 60u, kAnswerMs = 50u;
inline constexpr uint32_t kAnswers = 3u, kOnMs = 100u, kGoneLooks = 2u, kBlindLooks = 3u, kUpMs = 500u;
inline constexpr uint32_t kAgainMs = 10000u, kMostFailures = 5u;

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
    if (l.boost != 0u) return "the charger's boost register is not as expected";
    if ((l.power & 1u << 3) == 0u || (l.power & (1u << 4 | 1u << 6)) != 0u)
        return "the port controller does not watch the voltage";
    if ((l.watchdog & 1u << 7) != 0u) return "the charger's watchdog runs";
    if (boost_mv(l.volts) < 4900 || boost_mv(l.volts) > 5300) return "the boost is not set to 5 V";
    if ((l.control & ~1u) != mt6893_charge::kControlPlain) return "the port controller has unknown settings";
    if (!l.battery) return "the battery is low, or not known";
    return nullptr;
}

/* Does nothing after Linux, which decides about the 5 V itself, unless malum_usb_5v=1; never with malum_usb_5v=0. */
void start() noexcept;
/* 5 V off if this driver has switched them on. Waits at most `wait_ms` for the bus. */
bool quiesce(uint32_t wait_ms) noexcept;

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
        ++failures_;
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
        if (state_ == State::Stops) return {Boost::Off, {}, kOnMs, nullptr};
        if (state_ == State::Asks) return back(kOnMs);
        return {Boost::Leave, {}, state_ == State::On ? kOnMs : 500u, nullptr};
    }
    Step waits(const Look &l) noexcept {
        const bool ours = l.role == kRoleSource; /* left over from asking */
        if (failures_ >= kMostFailures && !ours) {
            state_ = State::GivenUp;
            return {Boost::Leave, {}, 500u, "given up"};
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
            if (ours) return {Boost::Leave, {kRoleReg, kRoleBoth}, 100u, news};
            return {Boost::Leave, {}, why ? 500u : 100u, news};
        }
        if (l.now_ms - since_ms_ < kEmptyMs + hold_ms_) return {Boost::Leave, {}, 100u, nullptr};
        mt6893_charge::Look port;
        port.listens = l.listens;
        const mt6893_charge::Port::Write next = mt6893_charge::Port::next(port, l.role, l.control);
        if (next.reg != 0u) {
            known_ = false; /* two seconds with this, too */
            return {Boost::Leave, next, 100u, nullptr};
        }
        if (l.pins != 0x10u) {
            why_ = "the port controller does not look at its pins";
            known_ = false;
            return {Boost::Leave, {}, 500u, why_};
        }
        hold_ms_ = 0u;
        answers_ = 0u;
        state_ = State::Asks;
        return {Boost::Leave, {kRoleReg, kRoleSource}, kFirstAnswerMs, nullptr};
    }
    Step asks(const Look &l) noexcept {
        if (forbidden(l)) {
            known_ = false;
            return back(100u);
        }
        if (l.role != kRoleSource || !device(l.pins)) {
            since_ms_ = l.now_ms - kEmptyMs + kAskEveryMs;
            return back(100u);
        }
        if (++answers_ < kAnswers) return {Boost::Leave, {}, kAnswerMs, nullptr};
        state_ = State::On;
        since_ms_ = l.now_ms;
        gone_ = 0u;
        faults_ = l.fault;
        return {Boost::On, {}, kOnMs, "a device is plugged in: 5 V on"};
    }
    Step on(const Look &l) noexcept {
        const bool up = l.now_ms - since_ms_ >= kUpMs;
        if ((l.boost & 1u) == 0u) return stop("the charger has switched them off", true);
        if ((l.fault & ~faults_ & kFaults) != 0u) return stop("a fault at the port", true);
        if (!l.battery) return stop("the battery is low", false);
        const bool there = l.role == kRoleSource && device(l.pins);
        if (there && (powered(l) || !up)) {
            gone_ = 0u;
            if (up) failures_ = 0u;
            return {Boost::Leave, {}, kOnMs, nullptr};
        }
        if (++gone_ < kGoneLooks) return {Boost::Leave, {}, kOnMs / 2u, nullptr};
        return there ? stop("they do not arrive at the port", true) : stop("the device is gone", false);
    }
    /* Until the charger says that it is off. */
    Step stops(const Look &l) noexcept {
        if ((l.boost & 1u) != 0u) return {Boost::Off, {}, kOnMs, nullptr};
        state_ = State::Waits;
        known_ = false;
        return {Boost::Leave, {kRoleReg, kRoleBoth}, 100u, nullptr};
    }

    Step stop(const char *why, bool failed) noexcept {
        if (failed) {
            ++failures_;
            hold_ms_ = kAgainMs;
        }
        state_ = State::Stops;
        return {Boost::Off, {}, 10u, why};
    }
    Step back(uint32_t next_ms) noexcept {
        state_ = State::Waits;
        return {Boost::Leave, {kRoleReg, kRoleBoth}, next_ms, nullptr};
    }

    State state_ = State::Waits;
    bool known_ = false; /* since_ms_ counts */
    uint8_t faults_ = 0u;
    uint32_t since_ms_ = 0u, hold_ms_ = 0u, answers_ = 0u, gone_ = 0u, blind_ = 0u, failures_ = 0u;
    const char *why_ = nullptr;
};

} // namespace malum::mt6893_port_power
