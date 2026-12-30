// SPDX-License-Identifier: MIT
#pragma once
/* How much the Retroid Pocket 4 Pro may take from its USB-C port: decisions only, no hardware, so that
 * tests/mt6893_charge_test.cpp can check them on a Mac.
 *
 * The MT6360 limits the input. The bootloader leaves it at 500 mA, less than macOS needs under load, and the battery drains
 * with a supply plugged in. Up to 1.5 A are allowed here if the source offers them, and with malum_charge=3 up to 2.5 A from one
 * that offers 3 A, as Linux does on this board: there 1.5 A did not carry eight busy cores, and 2.5 A did. The
 * battery's side stays within 1.5 A and 4.35 V, and the second charger stays off.
 *
 * That resistor may promise too much: a hub shows its own, whatever the supply behind it gives. A supply or a cable that cannot hold so
 * much falls to the charger's floor, where the charger takes no more. So the limit climbs until the floor is reached, goes back in
 * small steps until it is just above, and stays there. One more step is tried every ten minutes. The floor is Linux's, 4.4 V; the
 * bootloader's is 4.5.
 *
 * What a source offers is the resistor on its CC pin, but only as long as there is no USB Power Delivery contract: then that
 * resistor only says who may talk. Without mt6893_pd.cpp macOS does not speak Power Delivery and cannot know the contract. So the limit that Linux
 * found under its contract is the most until the supply has been away once.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/power/supply/mt6360_charger.c (0x11 to 0x17, 0x4A), drivers/mfd/mt6360-core.c (the bits of
 * 0xE0, by its list of events), drivers/usb/typec/tcpm/tcpci_mt6360.c with our tree's changes (0x1C = 0x70); the port controller's
 * standard registers are those of the USB Type-C Port Controller Interface specification. The limits are this device's. No code taken. */

#include <stdint.h>

#include "mt6893_safety_proto.hpp" /* the battery's curve */

namespace malum::mt6893_charge {

/* MT6360, charger part, bytes without a checksum */
inline constexpr uint8_t kCharger = 0x34u;
inline constexpr uint8_t kBoostReg = 0x11u; /* bit 0: 5 V out of the port */
inline constexpr uint8_t kSelectReg =
    0x12u; /* bits 3:2 = 2: the input limit is kInputReg's; bit 0: charging on */
inline constexpr uint8_t kInputReg = 0x13u;   /* bits 7:2: 100 mA + 50 mA each; bit 0: a pin limits it, too */
inline constexpr uint8_t kVoltageReg = 0x14u; /* bits 7:1: 3.9 V + 10 mV each */
inline constexpr uint8_t kFloorReg =
    0x16u; /* bits 7:1: 3.9 V + 100 mV each. The input never pulls the supply below */
inline constexpr uint8_t kCurrentReg = 0x17u;     /* bits 7:2: 100 mA + 100 mA each */
inline constexpr uint8_t kWatchdogReg = 0x1Du;    /* bit 7: the chip forgets its settings if nobody writes */
inline constexpr uint8_t kChargeStateReg = 0x4Au; /* bits 7:6 */
inline constexpr uint8_t kEventsReg =
    0xE0u; /* bit 7: supply good, bit 6: at the floor, bit 4: the chip itself is hot */
/* and its USB-C port controller, standard registers */
inline constexpr uint8_t kPort = 0x4Eu;
/* Two bytes, only for the log. They stay until somebody writes them; bit 3 of the first: a hard reset by the supply. */
inline constexpr uint8_t kAlertReg = 0x10u;
inline constexpr uint8_t kRoleReg =
    0x1Au; /* which resistors we show, two bits for each CC pin. Only for the log */
inline constexpr uint8_t kPinsReg = 0x1Du;    /* bit 4: we are the sink; two bits for each CC pin */
inline constexpr uint8_t kPowerReg = 0x1Eu;   /* bit 0 sinking, 2 supply there, 4 sourcing */
inline constexpr uint8_t kListensReg = 0x2Fu; /* bit 0: answers Power Delivery messages */

inline constexpr int32_t input_ma(uint8_t reg) noexcept {
    return 100 + 50 * (reg >> 2);
}
inline constexpr int32_t current_ma(uint8_t reg) noexcept {
    return 100 + 100 * (reg >> 2);
}
inline constexpr int32_t voltage_mv(uint8_t reg) noexcept {
    return 3900 + 10 * (reg >> 1);
}
inline constexpr int32_t floor_mv(uint8_t reg) noexcept {
    return 3900 + 100 * (reg >> 1);
}

/* Linux moves the floor up with a contract for more than 5 V. */
inline constexpr bool by_contract(uint8_t floor) noexcept {
    return floor_mv(floor) > 4600;
}

inline constexpr int32_t kLeastMa = 500;      /* what every supply has to give; the bootloader's value */
inline constexpr int32_t kMostInputMa = 1500; /* whatever is offered or was found */
inline constexpr int32_t kMoreInputMa =
    2500; /* Linux's from a source that offers 3 A, only with malum_charge=3 */
inline constexpr int32_t kFloorMv = 4400;       /* Linux's */
inline constexpr int32_t kNineFloorMv = 7800;   /* with 9 V, Linux's and Android's */
inline constexpr int32_t kMostCurrentMa = 1500; /* Linux's and Android's */
inline constexpr int32_t kMostVoltageMv = 4350;

inline constexpr uint8_t with_input(uint8_t reg, int32_t ma) noexcept {
    return static_cast<uint8_t>(((ma - 100) / 50) << 2 | (reg & 3));
}
inline constexpr uint8_t with_floor(uint8_t reg, int32_t mv) noexcept {
    return static_cast<uint8_t>((mv - 3900) / 100 << 1 | (reg & 1));
}
inline constexpr uint8_t with_current(uint8_t reg, int32_t ma) noexcept {
    return static_cast<uint8_t>(((ma - 100) / 100) << 2 | (reg & 3));
}
/* For the owner of the bus: nothing else in the charger is ever written, whoever asks. */
inline constexpr bool write_allowed(uint8_t reg, uint8_t value) noexcept {
    if (reg == kInputReg)
        return input_ma(value) >= kLeastMa && input_ma(value) <= kMoreInputMa && (value & 1u) == 0u;
    if (reg == kFloorReg) return value == with_floor(1u, kFloorMv) || value == with_floor(1u, kNineFloorMv);
    if (reg == kCurrentReg) return current_ma(value) >= kLeastMa && current_ma(value) <= kMostCurrentMa;
    return false;
}

inline constexpr uint32_t kStepMs = 2000u; /* one step up, then look at the supply */
inline constexpr int32_t kStepMa = 250;
inline constexpr uint32_t kSteadyMs = 10000u; /* a new supply: after its own resets for an unanswered offer */
inline constexpr uint32_t kFloorLooks = 3u;   /* one after the other */
inline constexpr int32_t kSmallStepMa = 100;  /* back from the floor, and when trying again */
inline constexpr uint32_t kTryAgainMs = 600000u;
inline constexpr uint32_t kBlindMs = 5000u;
/* The battery has no sensor. The board was at 52 C at most in Linux, with 2.5 A and every core busy. */
/* Hot: little from the supply too, so the battery drains under load. That ends 2 C lower, as full load alone can keep the board
 * at 54 C; the battery's own current stays at its lowest until kBoardMildMc. */
inline constexpr int32_t kBoardHotMc = 57000, kBoardCoolMc = 55000, kChipHotMc = 95000, kChipCoolMc = 90000;
inline constexpr uint32_t kChipLooks = 5u; /* one after the other: the chip jumps by 30 C within a second */
inline constexpr uint32_t kBackLooks = 5u; /* the same for temperatures that were missing */
/* The charger's own "hot" goes away as soon as it has less to do. */
inline constexpr uint32_t kChargerHotMs = 60000u;
inline constexpr int32_t kBoardWarmMc = 45000, kBoardMildMc = 42000; /* only for the battery's current */

/* What mt6893_pd.cpp has agreed with the supply. Busy: it is about to, and only 500 mA may be taken meanwhile; it sees to that
 * itself. */
enum class Talk : uint32_t { None, Busy, Five, Nine };

struct Look {
    uint32_t now_ms = 0u;
    bool ok = false; /* everything below was read just now */
    uint8_t boost = 0u, select = 0u, input = 0u, voltage = 0u, floor = 0u, current = 0u, watchdog = 0u,
            events = 0u;
    uint8_t pins = 0u, power = 0u, listens = 0u;
    Talk talk = Talk::None;
    int32_t talk_ma = 0;
    bool alone = false;   /* the second charger is known to be off */
    bool heat_ok = false; /* board and chip temperature are known, and fresh */
    int32_t board_mc = 0, chip_mc = 0;
};

enum class Why : uint32_t {
    Up,
    Hold,
    Top,
    Floor,
    Hot,
    New,
    NoOffer,
    NoSupply,
    Drops,
    WeSupply,
    Blind,
    Talks,
    Contract,
    NotOurs
};
inline constexpr const char *name(Why why) noexcept {
    switch (why) {
    case Why::Up:
        return "going up";
    case Why::Hold:
        return "waiting";
    case Why::Top:
        return "all that is offered";
    case Why::Floor:
        return "all that the supply can hold without falling to the floor";
    case Why::Hot:
        return "too hot";
    case Why::New:
        return "a new supply";
    case Why::NoOffer:
        return "the supply offers no more";
    case Why::NoSupply:
        return "no supply";
    case Why::Drops:
        return "the charger loses the supply, but its voltage is there";
    case Why::WeSupply:
        return "the port gives power, nothing is changed";
    case Why::Blind:
        return "a reading is missing";
    case Why::Talks:
        return "the port asks the supply what it has";
    case Why::Contract:
        return "a contract for more than 5 V, only the battery's limit goes down against heat";
    case Why::NotOurs:
        return "settings that this driver does not know, nothing is changed";
    }
    return "?";
}

/* After a start without Linux nobody has told the port controller to look for a connection or to take power. With fixed resistors
 * it then never sets "we are the sink" and "sinking", but it reports the source's resistor and the voltage all the same, and the
 * charger takes the power (seen on the device: pins 02, power 0C, and the battery's current fell). So with our resistor on the
 * port, no toggling, and nobody giving power, we are the sink. */
inline constexpr void as_sink(Look &l, uint8_t role) noexcept {
    const bool fixed =
        role == 0x0Au || role == 0x0Eu || role == 0x0Bu; /* kRoleBoth, kRoleOne, kRoleTwo below */
    if (!fixed || (l.boost & 1u) != 0u || (l.power & 1u << 4) != 0u || (l.pins & 1u << 5) != 0u) return;
    l.pins |= 1u << 4;
    if ((l.power & 1u << 2) != 0u) l.power |= 1u;
}

/* By the resistor, in mA. 0: none, or not one that a source has. */
inline constexpr int32_t offered_ma(uint8_t pins) noexcept {
    if ((pins & 1u << 4) == 0u) return 0;
    const uint32_t one = pins & 3u, two = pins >> 2 & 3u;
    if ((one != 0u) == (two != 0u)) return 0;
    return one + two == 1u ? kLeastMa : one + two == 2u ? 1500 : 3000;
}

struct Decision {
    Why why = Why::Hold;
    /* What the registers should have. 0: leave them alone. */
    int32_t input_ma = 0, current_ma = 0;
    int32_t floor_mv = 0;
};

/* What the temperatures ask for, whatever the supply does. One look a second. */
class Heat {
  public:
    void step(const Look &l) noexcept {
        back_looks_ = l.heat_ok ? back_looks_ + 1u : 0u;
        if (!started_ || (l.heat_ok && !lost_) || back_looks_ >= kBackLooks) seen_ms_ = l.now_ms;
        started_ = true;
        lost_ = l.now_ms - seen_ms_ >= kBlindMs;
        if ((l.events & 1u << 4) != 0u) { /* its own limit */
            charger_ = true;
            charger_ms_ = l.now_ms;
        } else if (l.now_ms - charger_ms_ >= kChargerHotMs) {
            charger_ = false;
        }
        if (!l.heat_ok) return;
        if (l.board_mc >= kBoardHotMc) board_ = true;
        if (l.board_mc < kBoardCoolMc) board_ = false;
        chip_looks_ = (chip_ ? l.chip_mc < kChipCoolMc : l.chip_mc >= kChipHotMc) ? chip_looks_ + 1u : 0u;
        if (chip_looks_ >= kChipLooks) {
            chip_ = !chip_;
            chip_looks_ = 0u;
        }
        if (l.board_mc >= kBoardWarmMc) warm_ = true;
        if (l.board_mc < kBoardMildMc) warm_ = false;
    }
    /* Little from the supply and for the battery. Also without readings: nobody knows then. */
    bool hot() const noexcept { return lost_ || charger_ || board_ || chip_; }
    bool lost() const noexcept { return lost_; }
    /* Little for the battery. */
    bool warm() const noexcept { return warm_; }

  private:
    bool started_ = false, lost_ = false, charger_ = false, board_ = false, chip_ = false, warm_ = false;
    uint32_t seen_ms_ = 0u, chip_looks_ = 0u, back_looks_ = 0u, charger_ms_ = 0u;
};

class Policy {
  public:
    /* `charge_more`: up to kMoreInputMa from the supply, and also the battery's current, up to kMostCurrentMa, but only kLeastMa
     * while the second charger may charge it, too. Otherwise that is only ever lowered. */
    explicit Policy(bool charge_more = false) noexcept
        : charge_more_(charge_more), most_ma_(charge_more ? kMoreInputMa : kMostInputMa),
          ceiling_ma_(most_ma_) {}

    Decision step(const Look &l) noexcept {
        if (!l.ok) {
            /* Whether a write gets through is another question; the last good look decides if one is due. */
            if (!started_ || l.now_ms - seen_ms_ < kBlindMs || !ours_) return {Why::Blind, 0, 0};
            restart(l.now_ms);
            return {Why::Blind, kLeastMa, kLeastMa};
        }
        seen_ms_ = l.now_ms;
        alone_ = l.alone;
        heat_.step(l);
        /* The port controller says whether there is a voltage, the charger whether it can use it. On the device the second went
         * away for a second or more while the first stayed: that is the same supply, with the same contract. */
        const bool there = (l.power & 1u << 2) != 0u, supply = there && (l.events & 1u << 7) != 0u;
        const bool first = !known_;
        started_ = true;
        ours_ = false;
        if ((l.boost & 1u) != 0u || (l.power & 1u << 4) != 0u) {
            restart(l.now_ms);
            known_ = true;
            contract_ = false;
            found_ma_ = 0;
            return {Why::WeSupply, 0, 0};
        }
        if ((l.select >> 2 & 3u) != 2u || (l.input & 1u) != 0u || (l.watchdog & 1u << 7) != 0u ||
            voltage_mv(l.voltage) > kMostVoltageMv || floor_mv(l.floor) < 4400 || input_ma(l.input) > 3000)
            return {Why::NotOurs, 0, 0};
        if (l.talk == Talk::None && by_contract(l.floor)) return {Why::Contract, 0, 0};
        ours_ = true;
        const int32_t now_input = input_ma(l.input), now_current = current_ma(l.current);
        if (first) {
            known_ = true;
            /* Who listens may have a contract, and only its limit is known. */
            contract_ = there && (l.listens & 1u) != 0u && l.talk == Talk::None;
            found_ma_ = there ? at_most(now_input, most_ma_) : 0;
            found_current_ma_ = at_most(now_current, kMostCurrentMa);
            asked_ = at_most(now_input, most_ma_);
            since_ms_ = l.now_ms;
        }
        if (l.talk == Talk::Busy) {
            restart(l.now_ms);
            contract_ = false;
            found_ma_ = 0;
            return {Why::Talks, 0, 0};
        }
        if (there && !supply && (l.power & 1u) != 0u) {
            /* Not so much again from this one. With the least it was not too much: a new plug, which the charger has 0.12 s after
             * the port. */
            if (!dropped_ && asked_ > kLeastMa) ceiling_ma_ = least(asked_ - 2 * kStepMa);
            restart(l.now_ms);
            dropped_ms_ = l.now_ms;
            dropped_ = true;
            return {Why::Drops, kLeastMa, kLeastMa};
        }
        dropped_ = false;
        if (!supply || (l.power & 1u) == 0u) {
            restart(l.now_ms);
            contract_ = false;
            found_ma_ = 0;
            ceiling_ma_ = most_ma_;
            return {Why::NoSupply, kLeastMa, kLeastMa};
        }
        if (ceiling_ma_ < most_ma_ && l.now_ms - dropped_ms_ >= kTryAgainMs) {
            ceiling_ma_ = at_most(ceiling_ma_ + kStepMa, most_ma_);
            dropped_ms_ = l.now_ms;
        }
        const bool agreed = l.talk != Talk::None;
        const int32_t offer = agreed ? l.talk_ma : offered_ma(l.pins);
        if (!contract_ && offer != offer_) {
            offer_ = offer;
            if (!first) { /* it may say less than before */
                since_ms_ = l.now_ms;
                found_ma_ = 0;
                if (asked_ > offer) asked_ = least(offer);
            }
        }
        const int32_t top =
            at_most(contract_ ? found_ma_ : least(at_most(offer > found_ma_ ? offer : found_ma_, most_ma_)),
                    ceiling_ma_);
        if (asked_ > top) asked_ = least(top);

        if (heat_.hot()) {
            asked_ = kLeastMa;
            moved_ms_ = l.now_ms;
            return {l.heat_ok && !heat_.lost() ? Why::Hot : Why::Blind, asked_, kLeastMa};
        }
        if (!l.heat_ok) return {Why::Blind, 0, 0}; /* for a moment: everything stays as it is */
        floor_looks_ = (l.events & 1u << 6) != 0u ? floor_looks_ + 1u : 0u;
        if (floor_looks_ >= kFloorLooks && asked_ > kLeastMa) {
            floor_looks_ = 0u;
            asked_ = least(asked_ - kSmallStepMa);
            found_ms_ = l.now_ms;
            settled_ = weak_ = true;
        }
        if (settled_ && l.now_ms - found_ms_ >= kTryAgainMs) settled_ = false;
        Decision d;
        d.why = settled_ ? Why::Floor : asked_ < top ? Why::Hold : top > kLeastMa ? Why::Top : Why::NoOffer;
        if (l.now_ms - since_ms_ < kSteadyMs && !first_supply_ && !agreed)
            d.why = Why::New;
        else if (!settled_ && floor_looks_ == 0u && asked_ < top && l.now_ms - moved_ms_ >= kStepMs) {
            asked_ = at_most(asked_ + (weak_ ? kSmallStepMa : kStepMa), top);
            moved_ms_ = l.now_ms;
            if (weak_) { /* one, and then the same time again */
                found_ms_ = l.now_ms;
                settled_ = true;
            }
            d.why = Why::Up;
        }
        d.floor_mv = l.talk == Talk::Nine ? kNineFloorMv : kFloorMv;
        d.input_ma = asked_;
        d.current_ma = battery(now_current);
        return d;
    }

    const Heat &heat() const noexcept { return heat_; }

  private:
    static constexpr int32_t at_most(int32_t a, int32_t b) noexcept { return a < b ? a : b; }
    static constexpr int32_t least(int32_t ma) noexcept { return ma < kLeastMa ? kLeastMa : ma; }
    void restart(uint32_t now) noexcept {
        asked_ = kLeastMa;
        since_ms_ = moved_ms_ = now;
        floor_looks_ = 0u;
        settled_ = weak_ = first_supply_ = false;
        offer_ = 0;
    }
    /* More for the battery only while the input can carry it, and not into a warm one. */
    int32_t battery(int32_t now) const noexcept {
        const int32_t most = !charge_more_ ? found_current_ma_ : alone_ ? kMostCurrentMa : kLeastMa;
        if (heat_.warm()) return kLeastMa;
        if (charge_more_ && now < most && asked_ < kMostCurrentMa) return least(at_most(now, most));
        return least(most);
    }

    Heat heat_;
    bool charge_more_, alone_ = false;
    int32_t most_ma_, ceiling_ma_;
    bool started_ = false, known_ = false, ours_ = false, contract_ = false, settled_ = false, weak_ = false;
    bool first_supply_ = true, dropped_ = false; /* there since before the start: nothing to wait for */
    uint32_t seen_ms_ = 0u, since_ms_ = 0u, moved_ms_ = 0u, found_ms_ = 0u, dropped_ms_ = 0u,
             floor_looks_ = 0u;
    int32_t found_ma_ = 0, found_current_ma_ = kLeastMa, asked_ = kLeastMa, offer_ = 0;
};

/* What malum_charge=1 writes, which otherwise only reads: at most kLeastMa for the battery when the board is warm, and from the
 * supply when it is hot. Never more than there was. Afterwards exactly what was there before the first write, however the
 * policy would judge the supply. If that supply may have gone meanwhile, its input limit does not come back. If it surely has,
 * the policy decides about the next one, up to kMostInputMa and what there was: else 500 mA would stay until a restart.
 * With a contract for more than 5 V every mode writes the battery's limit this way, and never the input's. */
class HeatOnly {
  public:
    /* `ours`: the port is, and the policy decides about the input. */
    Decision of(const Heat &heat, const Look &l, const Decision &d, bool ours) noexcept {
        const bool gone = d.why == Why::NoSupply || d.why == Why::WeSupply;
        if (!ours && gone && input_.before != 0) next_ma_ = input_.before;
        /* The last: the charger was silent for so long that it may be another supply. */
        if (ours || gone || (!l.ok && d.input_ma != 0)) input_ = {};
        Decision out = {d.why, ours || next_ma_ != 0 ? d.input_ma : 0, 0, 0};
        if (!ours && out.input_ma > next_ma_) out.input_ma = next_ma_;
        if (!l.ok || gone || d.why == Why::Drops || d.why == Why::NotOurs) return out;
        if (!ours && next_ma_ == 0 && d.why != Why::Contract)
            out.input_ma = input_.step(heat.hot(), input_ma(l.input), kMostInputMa);
        out.current_ma = battery_.step(heat.warm() || heat.hot(), current_ma(l.current), kMostCurrentMa);
        return out;
    }

  private:
    struct Limit {
        int32_t before = 0; /* 0: not lowered */
        /* What to write, 0: nothing. `most`: more is never written, whatever was there. */
        int32_t step(bool low, int32_t now, int32_t most) noexcept {
            if (low) {
                if (now <= kLeastMa) return 0;
                if (before == 0) before = now < most ? now : most;
                return kLeastMa;
            }
            if (now == before) before = 0;
            return before;
        }
    };
    Limit input_, battery_;
    /* The most for the supplies after one that went while its limit was low. 0: none did. */
    int32_t next_ma_ = 0;
};

/* The battery's level: from its voltage at the start, then by counting what goes in and out. macOS may shut down for a low
 * battery, so nothing gets here by a bad reading: without a good one the last values stay, and a low level needs the
 * voltage and the count to agree. The real protection is mt6893_safety.cpp's, by the voltage. */
class Gauge {
  public:
    static constexpr int32_t kFullUah = 5000000, kStartReadings = 5;
    static constexpr int32_t kLow = 10, kNotLow = 20, kFull = 97; /* percent */
    static constexpr bool plausible(int32_t mv, int32_t ma) noexcept {
        return mv >= 3000 && mv <= 4500 && ma >= -6000 && ma <= 6000;
    }
    bool known() const noexcept { return readings_ >= kStartReadings; }
    uint32_t percent() const noexcept { return shown_; }
    /* The last good reading. */
    int32_t mv() const noexcept { return mv_; }
    int32_t ma() const noexcept { return ma_; }
    /* `uah`: the power chip's counter since the start, positive for in. */
    uint32_t step(uint32_t now_ms, int32_t mv, int32_t ma, int32_t uah, bool supply, bool full) noexcept {
        if (!plausible(mv, ma)) return shown_;
        const auto guess = static_cast<int32_t>(mt6893_safety::battery_percent(mv, ma));
        mv_ = mv;
        ma_ = ma;
        if (!known()) {
            /* The one in the middle, sorted while they come. */
            int32_t at = readings_++;
            for (; at > 0 && first_[at - 1] > guess; --at)
                first_[at] = first_[at - 1];
            first_[at] = guess;
            shown_ = static_cast<uint32_t>(first_[readings_ / 2]);
            level_uah_ = static_cast<int64_t>(shown_) * (kFullUah / 100);
            uah_ = uah;
            counted_ms_ = now_ms;
            return shown_;
        }
        /* 8 A, and the counter's own steps: more did not flow. */
        const int64_t moved = static_cast<int64_t>(uah) - uah_,
                      most = static_cast<int64_t>(now_ms - counted_ms_) * 20 / 9 + 5000;
        if (moved >= -most && moved <= most) level_uah_ += moved;
        uah_ = uah;
        counted_ms_ = now_ms;
        /* The charger also says full after a short loss of the supply. The voltage knows better. */
        if (full && guess >= kFull) level_uah_ = kFullUah;
        /* Nearly empty by its voltage: believe that, a fifth of a percent with every second. The other way round, too. */
        if (ma < 0 && guess < 5 && level_uah_ > (guess + 1) * (kFullUah / 100)) level_uah_ -= kFullUah / 500;
        if (guess >= kNotLow && level_uah_ < kLow * (kFullUah / 100)) level_uah_ = kLow * (kFullUah / 100);
        level_uah_ = level_uah_ < 0 ? 0 : level_uah_ > kFullUah ? kFullUah : level_uah_;
        auto level = static_cast<uint32_t>(level_uah_ / (kFullUah / 100));
        if (level > 99u && supply && !full) level = 99u;
        /* One percent at a time. */
        if (level != shown_ && now_ms - shown_ms_ >= 5000u) {
            shown_ = level > shown_ ? shown_ + 1u : shown_ - 1u;
            shown_ms_ = now_ms;
        }
        return shown_;
    }
    /* Until empty or full. -1: not known, or not worth saying. */
    static constexpr int32_t minutes(uint32_t percent, int32_t ma) noexcept {
        if (ma > -50 && ma < 50) return -1;
        const auto left = static_cast<int32_t>(ma < 0 ? percent : 100u - percent) * (kFullUah / 100000);
        const int32_t minutes = left * 60 / (ma < 0 ? -ma : ma);
        return minutes > 5999 ? -1 : minutes;
    }

  private:
    int32_t first_[kStartReadings] = {}, readings_ = 0, uah_ = 0, mv_ = 0, ma_ = 0;
    int64_t level_uah_ = 0;
    uint32_t shown_ = 0u, shown_ms_ = 0u, counted_ms_ = 0u;
};

/* A new plug. Linux leaves the port as the last one needed it: our resistor, by which a source finds us, only on the pin that
 * was in use, and on the other perhaps 5 V for the cable's chip. A plug the other way up then gets no answer and gives no voltage.
 * Once nothing is plugged in, this shows the resistor on both pins. We also stop acknowledging Power Delivery messages: a source
 * that gets no acknowledgment gives plain 5 V, but one that is acknowledged and not answered resets the port. */
inline constexpr uint8_t kControlReg =
    0x1Cu; /* bit 0: 5 V for the cable's chip. The rest as Linux has it, 0x70 */
inline constexpr uint8_t kControlPlain = 0x70u, kRoleBoth = 0x0Au, kRoleOne = 0x0Eu, kRoleTwo = 0x0Bu;

/* For the owner of the bus: all that is ever written to the port controller. */
inline constexpr bool port_write_allowed(uint8_t reg, uint8_t value) noexcept {
    return (reg == kListensReg && value == 0u) || (reg == kControlReg && value == kControlPlain) ||
           (reg == kRoleReg && value == kRoleBoth);
}

class Port {
  public:
    static constexpr uint32_t kGoneMs = 2000u;
    struct Write {
        uint8_t reg = 0u, value = 0u; /* reg 0: none */
    };
    /* Nothing is plugged in, and the port is one that Linux has set up. To be asked with fresh readings before every write. */
    static constexpr bool empty(const Look &l, uint8_t role, uint8_t control) noexcept {
        return l.ok && (l.boost & 1u) == 0u && (l.power & (1u << 4 | 1u << 2)) == 0u && l.pins == 0x10u &&
               (role == kRoleOne || role == kRoleTwo || role == kRoleBoth) &&
               (control & ~1u) == kControlPlain;
    }
    /* The next write, one after the other. The cable's 5 V goes before the resistor comes to that pin. */
    static constexpr Write next(const Look &l, uint8_t role, uint8_t control) noexcept {
        if (l.listens != 0u) return {kListensReg, 0u};
        if (control != kControlPlain) return {kControlReg, kControlPlain};
        if (role != kRoleBoth) return {kRoleReg, kRoleBoth};
        return {};
    }
    /* True once it has been empty for kGoneMs, for as long as it is. */
    bool gone(uint32_t now_ms, bool is_empty) noexcept {
        if (!is_empty || !was_empty_) since_ms_ = now_ms;
        was_empty_ = is_empty;
        return is_empty && now_ms - since_ms_ >= kGoneMs;
    }

  private:
    bool was_empty_ = false;
    uint32_t since_ms_ = 0u;
};

/* What macOS hears of the supply: a plug and a bolt in the menu bar, which must not blink. */
class Shown {
  public:
    static constexpr uint32_t kHoldMs = 3000u, kFullMs = 10000u;
    /* `there`: the port has a voltage and takes it. `done`: the charger says full, with a supply that it can use. */
    void step(uint32_t now_ms, bool there, bool done, int32_t ma) noexcept {
        if (!started_) {
            started_ = true;
            supply_ = there;
            average_ = ma * 16;
        }
        if (there == supply_) since_ms_ = now_ms;
        if (now_ms - since_ms_ >= kHoldMs) {
            supply_ = there;
            since_ms_ = now_ms;
            average_ = ma * 16;
        }
        if (!done) full_ms_ = now_ms;
        average_ += ma - average_ / 16; /* over about 16 looks */
        full_ = supply_ && (now_ms - full_ms_ >= kFullMs || (full_ && average_ > -50 * 16));
        charging_ = supply_ && !full_ && average_ > (charging_ ? 0 : 50 * 16);
    }
    bool supply() const noexcept { return supply_; }
    bool full() const noexcept { return full_; }
    bool charging() const noexcept { return charging_; }
    int32_t ma() const noexcept { return average_ / 16; }

  private:
    bool started_ = false, supply_ = false, full_ = false, charging_ = false;
    uint32_t since_ms_ = 0u, full_ms_ = 0u;
    int32_t average_ = 0;
};

} // namespace malum::mt6893_charge
