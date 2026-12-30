// SPDX-License-Identifier: MIT
#pragma once
/* USB Power Delivery for the Retroid Pocket 4 Pro as a sink (mt6893_pd.cpp): messages and decisions only, no hardware, so that
 * tests/mt6893_pd_test.cpp can check them on a Mac. From the public specification, revision 2.0, chapters 6 and 8: that is what
 * we announce, and every later source has to speak it.
 *
 * It asks for a fixed 9 V, 2 A at most, or stays with the source's 5 V. Never anything else: a dock offers 20 V in the same
 * list. While nothing is agreed, and during every change, the charger takes 500 mA with its floor at 4.4 V. 9 V count only
 * once the charger itself has held a floor of 7.8 V. Whatever goes wrong ends in our pins opened for a second: for the source that is
 * the same as an unplugged cable, and it begins again with 5 V. Not with a hard reset at first: tried with a hub that
 * also supplies the power, the hub took its voltage away after one and then waited as a sink, for ever. It gives
 * power again once it has seen a source's resistor for a moment, which works without any voltage from us. So that is done, too,
 * if the voltage stays away after a reset.
 *
 * We never give power, so a power role swap is refused. We are the USB host, so a data role swap is accepted if it makes us
 * the host, and refused otherwise.
 *
 * Hardware facts of the chip from Linux (GPL-2.0): drivers/usb/typec/tcpm/tcpci_mt6360.c (0x82, 0x86, 0xCE, 0xCF),
 * drivers/power/supply/mt6360_charger.c (0x61). The port controller's standard registers are those of the USB Type-C Port Controller
 * Interface specification. No code taken. */

#include <stdint.h>

#include "mt6893_charge_policy.hpp"

namespace malum::mt6893_pd {

/* The port controller, standard registers */
inline constexpr uint8_t kAlertReg = 0x10u, kPlugReg = 0x19u, kFaultControlReg = 0x1Bu, kHeaderReg = 0x2Eu,
                         kListenReg = 0x2Fu, kReceivedReg = 0x30u, kObjectsReg = 0x34u, kTransmitReg = 0x50u,
                         kSendCountReg = 0x51u, kSendHeaderReg = 0x52u, kSendObjectsReg = 0x54u;
inline constexpr uint16_t kReceived = 1u << 2, kResetSeen = 1u << 3, kSendFailed = 1u << 4,
                          kSendDropped = 1u << 5, kSent = 1u << 6, kOverflow = 1u << 10;
inline constexpr uint16_t kAlerts = kReceived | kResetSeen | kSendFailed | kSendDropped | kSent | kOverflow;
inline constexpr uint8_t kListen = 0x21u;                          /* messages, and hard resets */
inline constexpr uint8_t kSendMessage = 0x30u, kSendReset = 0x05u; /* three retries, as revision 2.0 has it */
/* Our roles in the acknowledgments that the chip sends by itself: sink, revision 2.0, and USB device or host. */
inline constexpr uint8_t kAsDevice = 0x02u, kAsHost = 0x0Au;
/* It watches the port for too much voltage and current, by limits for 5 V. Linux's driver runs with this off. */
inline constexpr uint8_t kFaultsOff = 0x06u, kFaultsOn = 0x00u;
/* The receiver's settings as Linux has them on this device. */
struct Setting {
    uint8_t reg, value;
    bool stays; /* the chip changes the low bits of 0xCE by itself while messages come in */
};
inline constexpr Setting kReceiver[] = {
    {0x82u, 0x82u, true}, {0x86u, 0x36u, true}, {0xCEu, 0xE8u, false}, {0xCFu, 0x8Fu, true}};
/* Our resistors, besides a sink's: none, and a source's. */
inline constexpr uint8_t kPinsOpen = 0x0Fu, kPinsSource = 0x05u;
/* The charger switches its input off above this. Bits 6:5: 5.5, 6.5, 11 or 14.5 V. */
inline constexpr uint8_t kTooMuchReg = 0x61u, kTooMuchMask = 0x60u, kTooMuch11V = 0x40u, kTooMuch6V5 = 0x20u;

enum Control : uint32_t {
    Accept = 3u,
    Reject = 4u,
    PsRdy = 6u,
    GetSourceCap = 7u,
    GetSinkCap = 8u,
    DrSwap = 9u,
    PrSwap = 10u,
    VconnSwap = 11u,
    Wait = 12u,
    SoftReset = 13u
};
enum Data : uint32_t { SourceCap = 1u, Request = 2u, SinkCap = 4u };

struct Message {
    uint16_t header = 0u;
    uint32_t object[7] = {};
};
inline constexpr uint32_t count(uint16_t header) noexcept {
    return header >> 12 & 7u;
}
inline constexpr uint32_t type(uint16_t header) noexcept {
    return header & 0x1Fu;
}
inline constexpr uint32_t id(uint16_t header) noexcept {
    return header >> 9 & 7u;
}
inline constexpr uint16_t make_header(uint32_t type, uint32_t objects, uint32_t id, bool host) noexcept {
    return static_cast<uint16_t>(type | (host ? 1u << 5 : 0u) | 1u << 6 | id << 9 | objects << 12);
}

inline constexpr int32_t kNineMv = 9000, kNineMostMa = 2000, kFiveMostMa = 3000;
inline constexpr int32_t kNineLeastMa = 1200; /* less is no more than 5 V would give */
struct Offer {
    uint32_t position = 0u; /* 0: none */
    int32_t mv = 0, ma = 0;
};
/* The list begins with 5 V. Of the rest only a fixed supply of exactly 9 V counts. */
inline constexpr Offer choose(const Message &list, bool nine) noexcept {
    Offer best;
    for (uint32_t i = 0u; i < count(list.header); ++i) {
        const uint32_t o = list.object[i];
        const auto mv = static_cast<int32_t>((o >> 10 & 0x3FFu) * 50u),
                   ma = static_cast<int32_t>((o & 0x3FFu) * 10u);
        if (i == 0u) {
            if (o >> 30 != 0u || mv != 5000 || ma == 0) return {};
            best = {1u, mv, ma < kFiveMostMa ? ma : kFiveMostMa};
        } else if (nine && o >> 30 == 0u && mv == kNineMv && ma >= kNineLeastMa) {
            return {i + 1u, mv, ma < kNineMostMa ? ma : kNineMostMa};
        }
    }
    return best;
}
/* We talk over USB, and take the same when USB sleeps. */
inline constexpr uint32_t request(const Offer &o) noexcept {
    const auto tens = static_cast<uint32_t>(o.ma / 10);
    return o.position << 28 | 1u << 25 | 1u << 24 | tens << 10 | tens;
}
inline constexpr uint32_t kSinkFive =
    1u << 28 | 1u << 26 | 1u << 25 | 100u << 10 | 300u; /* more is useful; USB; may be host */
inline constexpr uint32_t kSinkNine = 180u << 10 | 200u;

/* For the owner of the bus: all that this driver writes besides the charger's limits. A request is looked at once more here. */
inline constexpr bool charger_write_allowed(uint8_t reg, uint8_t value) noexcept {
    return reg == kTooMuchReg &&
           ((value & kTooMuchMask) == kTooMuch11V || (value & kTooMuchMask) == kTooMuch6V5);
}
inline constexpr bool port_write_allowed(const uint8_t *data, uint32_t length) noexcept {
    const uint8_t reg = data[0];
    if (length == 2u) {
        const uint8_t value = data[1];
        for (const Setting &s : kReceiver)
            if (reg == s.reg) return value == s.value;
        return (reg == kPlugReg && value <= 1u) ||
               (reg == mt6893_charge::kRoleReg &&
                (value == kPinsOpen || value == kPinsSource || value == mt6893_charge::kRoleBoth)) ||
               (reg == kFaultControlReg && (value == kFaultsOff || value == kFaultsOn)) ||
               (reg == kHeaderReg && (value == kAsDevice || value == kAsHost)) ||
               (reg == kListenReg && (value == kListen || value == 0u)) ||
               (reg == kTransmitReg && (value == kSendMessage || value == kSendReset)) ||
               (reg == kSendCountReg && value >= 2u && value <= 10u);
    }
    if (length == 3u && reg == kAlertReg) return ((data[1] | data[2] << 8) & ~kAlerts) == 0;
    if (length == 3u && reg == kSendHeaderReg) { /* never a source's messages, nor as one */
        const auto header = static_cast<uint16_t>(data[1] | data[2] << 8);
        const uint32_t t = type(header), n = count(header);
        return (header & 0x81C0u) == 0x40u && (header & 1u << 8) == 0u &&
               ((n == 0u && (t == Accept || t == Reject)) || (n == 1u && t == Request) ||
                (n == 2u && t == SinkCap));
    }
    if (reg != kSendObjectsReg || (length != 5u && length != 9u)) return false;
    const auto object = [data](uint32_t at) {
        return data[at] | static_cast<uint32_t>(data[at + 1u]) << 8 |
               static_cast<uint32_t>(data[at + 2u]) << 16 | static_cast<uint32_t>(data[at + 3u]) << 24;
    };
    if (length == 9u) return object(1u) == kSinkFive && object(5u) == kSinkNine;
    const uint32_t o = object(1u), most = o >> 28 == 1u ? kFiveMostMa / 10 : kNineMostMa / 10;
    return o >> 28 >= 1u && o >> 28 <= 7u && (o >> 24 & 15u) == 3u && (o >> 20 & 15u) == 0u &&
           (o & 0x3FFu) != 0u && (o & 0x3FFu) <= most && (o >> 10 & 0x3FFu) == (o & 0x3FFu);
}

struct Look {
    uint32_t now_ms = 0u;
    bool ok = false;
    bool voltage = false; /* on the port */
    uint32_t pin = 0u;    /* 1 or 2: where a source shows its resistor. 0: nowhere, or on both */
    bool ours = false;    /* our own resistors are a sink's or what pins() says, and nobody gives 5 V */
    uint16_t alerts = 0u;
    bool message = false; /* `received` has one */
    Message received;
    bool held = false; /* the charger has a supply, and that is above the floor */
};

enum class Send : uint8_t { Nothing, Message, Reset };
/* In this order. `low`: 500 mA and a floor of 4.4 V. */
struct Step {
    bool low = false, begin = false, roles = false, raise = false, end = false;
    uint8_t pins = 0u; /* our resistors from now on; 0: as they are */
    Send send = Send::Nothing;
    Message message;
    uint32_t next_ms = 10u;
    const char *news = nullptr;
};

inline constexpr uint32_t kSettleMs = 300u, kGoneLooks = 3u, kPinGoneMs = 500u;
inline constexpr uint32_t kListMs = 700u,
                          kListAfterResetMs = 2500u; /* a source repeats its list every 100 to 200 ms */
inline constexpr uint32_t kAnswerMs = 60u, kChangeMs = 550u, kWaitMs = 120u;
inline constexpr uint32_t kHeldAfterMs = 100u, kHeldLooks = 3u, kHeldMs = 1000u;
inline constexpr uint32_t
    kOpenMs = 1000u, /* the hub took the voltage away after 0.17 s, and gave it again 0.16 s after the end */
    kOffMs = 1500u,
    kKickAfterMs =
        2500u, /* after a source's hard reset the voltage goes within 0.7 s, and is back 1.3 s later */
    kKickMs = 300u, kBackMs = 12000u;
inline constexpr uint32_t kMostOpens = 2u, kMostTries = 5u;
inline constexpr uint32_t kMostResets = 3u, kMostWaits = 5u, kWellMs = 60000u, kBlindMs = 200u;

class Sink {
  public:
    using Talk = mt6893_charge::Talk;
    /* `fresh`: whatever is plugged in now has no contract that somebody else made. */
    void begin(bool fresh) noexcept { fresh_ = fresh; }

    Step step(const Look &l) noexcept {
        Step s = decide(l);
        if (s.next_ms == 10u && state_ != State::Ready)
            s.next_ms = state_ == State::Off || state_ == State::Ended ? 100u : 3u;
        return s;
    }
    /* From now on only 5 V. True once that is so, or nothing was agreed. */
    Step go_down(uint32_t now) noexcept {
        no_nine_ = true;
        if (state_ == State::Ready && agreed_.mv == kNineMv) return ask(now, nullptr);
        return {};
    }
    bool is_down() const noexcept {
        const bool may_get_nine =
            (state_ == State::Asked || state_ == State::Changes) && wanted_.mv == kNineMv;
        return state_ == State::Off || (!nine_ && !may_get_nine) || (state_ == State::Resets && went_);
    }
    /* Something did not arrive at the chips: 9 V are not safe with them. */
    Step refused(uint32_t now) noexcept {
        if (state_ == State::Off || state_ == State::Ended) return {};
        if (state_ == State::List && !nine_) { /* nothing is agreed: 5 V, as without this driver */
            if (++tries_ >= kMostTries) return end("the port cannot be set up: 5 V without a contract");
            state_ = State::Off;
            since_ms_ = now;
            Step s;
            s.end = true;
            s.news = "once more";
            return s;
        }
        no_nine_ = true;
        return reset(now, "a chip does not keep what is written");
    }
    Step give_up(uint32_t now) noexcept { return reset(now, "ending it"); }

    /* For the charger's driver, and the 5 V must stay off unless it is None and nothing is plugged in. */
    Talk talk() const noexcept {
        if (state_ == State::Ready) return agreed_.mv == kNineMv ? Talk::Nine : Talk::Five;
        if (state_ == State::Off || (state_ == State::Ended && !unknown_)) return Talk::None;
        return Talk::Busy;
    }
    int32_t ma() const noexcept { return state_ == State::Ready ? agreed_.ma : 0; }
    bool active() const noexcept { return state_ != State::Off; }
    bool host() const noexcept { return host_; }
    uint8_t pins() const noexcept { return pins_; }
    bool wants_held() const noexcept {
        return state_ == State::Checks || (state_ == State::Ready && agreed_.mv == kNineMv);
    }

  private:
    enum class State : uint8_t { Off, List, Asked, Changes, Again, Checks, Ready, Resets, Ended };

    Step decide(const Look &l) noexcept {
        const uint32_t now = l.now_ms;
        if (!l.ok) return {};
        blind_ = blind_ || now - seen_ms_ >= kBlindMs;
        seen_ms_ = now;
        if (!l.voltage) fresh_ = true;
        if (state_ == State::Off) return off(l);
        if (!l.ours) return detach("the port is used otherwise");
        gone_ = l.voltage ? 0u : gone_ + 1u;
        if (l.pin != 0u) pin_ms_ = now;
        if (state_ != State::Resets && (gone_ >= kGoneLooks || now - pin_ms_ >= kPinGoneMs))
            return detach("the supply is gone");
        if (state_ == State::Ended) return {};

        if ((l.alerts & kResetSeen) != 0u && state_ != State::Resets)
            return wait_for_reset(now, "a hard reset by the supply");
        if (sending_ && (l.alerts & (kSent | kSendFailed)) != 0u) {
            id_ = (id_ + 1u) & 7u;
            sending_ = false;
            const bool swap = swaps_ && (l.alerts & kSent) != 0u;
            swaps_ = false;
            if (swap) {
                host_ = true;
                Step s;
                s.roles = true;
                s.news = "we are the USB host for the supply, too";
                if (!l.message) return s;
                const Step more = receive(l);
                s.low = more.low;
                s.send = more.send;
                s.message = more.message;
                return s;
            }
        } else if (sending_ && (l.alerts & kSendDropped) != 0u) {
            sending_ = swaps_ = false; /* something came in between, and that counts */
        }
        if (l.message && state_ != State::Resets) return receive(l);
        if (blind_ && state_ == State::Ready && agreed_.mv == kNineMv) { /* perhaps another one by now */
            Step s = check(now);
            s.low = true;
            return s;
        }
        return timers(l);
    }
    Step check(uint32_t now) noexcept {
        held_ = 0u;
        blind_ = false;
        to(State::Checks, now, kHeldMs);
        Step s;
        s.raise = true;
        return s;
    }
    Step off(const Look &l) noexcept {
        if (!l.voltage || l.pin == 0u || !l.ours || !fresh_) {
            since_ms_ = l.now_ms;
            if (!l.voltage) tries_ = 0u;
            return {};
        }
        if (l.now_ms - since_ms_ < kSettleMs) return {};
        resets_ = waits_ = gone_ = 0u;
        pin_ms_ = l.now_ms;
        no_nine_ = nine_ = unknown_ = false;
        forget();
        return listen(l.now_ms, kListMs, "a supply: listening");
    }
    Step listen(uint32_t now, uint32_t for_ms, const char *news) noexcept {
        to(State::List, now, for_ms);
        Step s;
        s.low = s.begin = s.roles = true;
        s.news = news;
        return s;
    }
    Step timers(const Look &l) noexcept {
        const uint32_t now = l.now_ms, spent = now - since_ms_;
        const bool late = spent >= limit_ms_;
        switch (state_) {
        case State::List:
            if (late) return reset(now, "no list of voltages");
            break;
        case State::Asked:
            if (late) return reset(now, "no answer");
            break;
        case State::Changes:
            if (late) return reset(now, "the voltage is not ready in time");
            break;
        case State::Again:
            if (late) return ask(now, nullptr);
            break;
        case State::Checks:
            if (spent < kHeldAfterMs) break;
            held_ = l.held ? held_ + 1u : 0u;
            if (held_ >= kHeldLooks) {
                to(State::Ready, now, 0u);
                held_ms_ = now;
                Step s;
                s.news = "agreed: 9 V";
                return s;
            }
            if (late) {
                no_nine_ = true;
                return reset(now, "the charger does not see 9 V");
            }
            break;
        case State::Resets:
            if (!l.voltage) went_ = true;
            if (pins_ == kPinsOpen) return spent >= kOpenMs ? set_pins(mt6893_charge::kRoleBoth) : Step{};
            if (pins_ == kPinsSource) {
                if (!l.voltage && now - kicked_ms_ < kKickMs) return {};
                kicked_ms_ = now;
                return set_pins(mt6893_charge::kRoleBoth);
            }
            if (l.voltage && went_) {
                nine_ = false;
                if (resets_ > kMostResets) return end("no Power Delivery with this supply");
                return listen(now, kListAfterResetMs, nullptr);
            }
            if (l.voltage && spent >= kOffMs) { /* it does not know a hard reset */
                /* Or its reset was over before we looked again. */
                if (resets_ <= kMostResets) {
                    if (!nine_) return listen(now, kListMs, nullptr);
                    const bool before = no_nine_;
                    const Step s = reset(now, "the voltage did not go away");
                    no_nine_ = before;
                    return s;
                }
                return end(nine_ ? "THE SUPPLY DOES NOT GO BACK TO 5 V: 500 mA until it is unplugged"
                                 : "no Power Delivery with this supply");
            }
            if (!l.voltage && spent >= kBackMs) return detach("the supply does not come back");
            if (!l.voltage && now - kicked_ms_ >= kKickAfterMs) {
                kicked_ms_ = now;
                return set_pins(kPinsSource);
            }
            break;
        case State::Ready:
            if (spent >= kWellMs) resets_ = 0u;
            /* The charger's driver goes down to 500 mA against its floor. If that does not help, there are no 9 V. */
            if (agreed_.mv != kNineMv || l.held) held_ms_ = now;
            if (now - held_ms_ >= kWellMs) {
                no_nine_ = true;
                return reset(now, "the charger sees no 9 V any more");
            }
            break;
        default:
            break;
        }
        return {};
    }
    Step receive(const Look &l) noexcept {
        const Message &m = l.received;
        const uint32_t now = l.now_ms, n = count(m.header), t = type(m.header);
        if ((m.header & 1u << 8) == 0u) return timers(l); /* only from a source */
        const bool soft = n == 0u && t == SoftReset;
        if (!soft && last_ == id(m.header)) return timers(l); /* it missed our acknowledgment */
        last_ = id(m.header);
        if (n != 0u) {
            if (t == SourceCap) {
                list_ = m;
                const bool host = (m.header & 1u << 5) == 0u; /* it is the device */
                const bool changed = host != host_;
                host_ = host;
                Step s = ask(now, nullptr);
                s.roles = s.roles || changed;
                return s;
            }
            return timers(
                l); /* tests and vendors' messages, which revision 2.0 lets us ignore; or not for a sink */
        }
        switch (t) {
        case Accept:
            if (state_ != State::Asked) break;
            nine_ = nine_ || wanted_.mv == kNineMv;
            to(State::Changes, now, kChangeMs);
            return {};
        case PsRdy: {
            if (state_ != State::Changes) break;
            agreed_ = wanted_;
            waits_ = 0u;
            if (agreed_.mv == kNineMv) return check(now);
            Step s;
            nine_ = false;
            to(State::Ready, now, 0u);
            s.news = "agreed: 5 V";
            return s;
        }
        case Reject:
        case Wait:
            if (state_ != State::Asked) break;
            if (++waits_ > kMostWaits) return reset(now, "it refuses everything");
            if (t == Reject) no_nine_ = true;
            to(State::Again, now, kWaitMs);
            return {};
        case SoftReset: {
            forget(); /* the next one may begin with 0, too */
            Step s = send(now, Accept, 0u);
            s.low = true;
            to(State::List, now, kListMs);
            return s;
        }
        case GetSinkCap: {
            Step s = send(now, SinkCap, 2u);
            s.message.object[0] = kSinkFive;
            s.message.object[1] = kSinkNine;
            return s;
        }
        case DrSwap:
            if (host_) return send(now, Reject, 0u);
            swaps_ = true;
            return send(now, Accept, 0u);
        case GetSourceCap:
        case PrSwap:
        case VconnSwap:
            return send(now, Reject, 0u);
        default:
            break;
        }
        return timers(l);
    }
    Step ask(uint32_t now, const char *news) noexcept {
        wanted_ = choose(list_, !no_nine_);
        if (wanted_.position == 0u) return reset(now, "a list without 5 V");
        Step s = send(now, Request, 1u);
        s.low = true;
        s.message.object[0] = request(wanted_);
        s.news = news;
        to(State::Asked, now, kAnswerMs);
        return s;
    }
    Step send(uint32_t, uint32_t t, uint32_t objects) noexcept {
        Step s;
        s.send = Send::Message;
        s.message.header = make_header(t, objects, id_, host_);
        sending_ = true;
        return s;
    }
    Step reset(uint32_t now, const char *why) noexcept {
        const bool deaf = resets_ >= kMostOpens; /* or it does not look at our pins */
        Step s = wait_for_reset(now, why);
        s.pins = pins_ = kPinsOpen;
        if (deaf) s.send = Send::Reset;
        return s;
    }
    Step wait_for_reset(uint32_t now, const char *why) noexcept {
        forget();
        /* A second one soon after 9 V were asked for: not again with this supply. */
        if (++resets_ >= 2u && nine_) no_nine_ = true;
        went_ = false;
        kicked_ms_ = now;
        to(State::Resets, now, 0u);
        Step s = sink_pins();
        s.low = true;
        s.news = why;
        return s;
    }
    Step end(const char *why) noexcept {
        unknown_ = nine_;
        state_ = State::Ended;
        Step s = sink_pins();
        s.low = true;
        s.end = !unknown_;
        s.news = why;
        return s;
    }
    Step detach(const char *why) noexcept {
        state_ = State::Off;
        /* Until the voltage has been away. If it is, this look may be the last one before the next plug. */
        fresh_ = gone_ >= kGoneLooks;
        nine_ = false;
        Step s = sink_pins();
        s.low = s.end = true;
        s.news = why;
        return s;
    }
    Step set_pins(uint8_t pins) noexcept {
        Step s;
        s.pins = pins_ = pins;
        return s;
    }
    Step sink_pins() noexcept {
        return pins_ == mt6893_charge::kRoleBoth ? Step{} : set_pins(mt6893_charge::kRoleBoth);
    }
    void forget() noexcept {
        id_ = 0u;
        last_ = kNoId;
        sending_ = swaps_ = host_ = false;
    }
    void to(State state, uint32_t now, uint32_t limit_ms) noexcept {
        state_ = state;
        since_ms_ = now;
        limit_ms_ = limit_ms;
    }

    static constexpr uint32_t kNoId = 8u;
    State state_ = State::Off;
    bool fresh_ = false, sending_ = false, swaps_ = false, host_ = false, went_ = false;
    bool no_nine_ = false; /* not with this supply */
    bool nine_ = false;    /* it may give 9 V */
    bool blind_ = false;   /* what was plugged in may have changed unseen */
    bool unknown_ = false; /* and nobody can end that */
    uint32_t since_ms_ = 0u, limit_ms_ = 0u, pin_ms_ = 0u, seen_ms_ = 0u, held_ms_ = 0u, id_ = 0u,
             last_ = kNoId;
    uint8_t pins_ = mt6893_charge::kRoleBoth;
    uint32_t kicked_ms_ = 0u, tries_ = 0u, resets_ = 0u, waits_ = 0u, gone_ = 0u, held_ = 0u;
    Message list_;
    Offer wanted_, agreed_;
};

} // namespace malum::mt6893_pd
