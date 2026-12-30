// SPDX-License-Identifier: MIT
#pragma once
/* What to do about the temperatures and the battery of the Retroid Pocket 4 Pro: decisions only, no hardware, so that
 * tests/mt6893_safety_test.cpp can check them on a Mac.
 *
 * The rule behind all of it: a sensor that does not answer, or whose calibration is in doubt, counts as hot. */

#include "mt6893_fan_start.h"
#include "mt6893_safety_proto.hpp"

namespace malum::mt6893_safety {

enum class Stop : uint32_t {
    None,
    SocHot,     /* a sensor in the chip reached the limit */
    SocLostHot, /* the chip's sensors went silent while it was hot */
    BoardHot,
    NoSensor,    /* no temperature at all for kBlindMs */
    BatteryLow,  /* the average */
    BatteryFlat, /* far below: hurry */
    BatteryHigh, /* charged too far */
    NoBattery,   /* no voltage for kBatteryBlindMs */
};

inline constexpr const char *stop_name(Stop stop) noexcept {
    switch (stop) {
    case Stop::None:
        return "nothing";
    case Stop::SocHot:
        return "the chip is too hot";
    case Stop::SocLostHot:
        return "the chip was hot and its sensors stopped";
    case Stop::BoardHot:
        return "the board is too hot";
    case Stop::NoSensor:
        return "no temperature sensor works";
    case Stop::BatteryLow:
        return "the battery is low";
    case Stop::BatteryFlat:
        return "the battery is nearly flat";
    case Stop::BatteryHigh:
        return "the battery is charged too far";
    case Stop::NoBattery:
        return "the battery voltage cannot be read";
    }
    return "?";
}

/* How long an orderly stop may take before the power is cut anyway. */
inline constexpr uint32_t grace_ms(Stop stop) noexcept {
    switch (stop) {
    case Stop::SocHot:
    case Stop::SocLostHot:
    case Stop::BatteryFlat:
        return 15000u;
    case Stop::BoardHot:
    case Stop::BatteryLow:
        return 45000u;
    default:
        return 60000u;
    }
}

struct Limits {
    /* Linux on this device powers off at 110 C, but it also slows the cores down from 82 C on. macOS does not. */
    int32_t soc_off_mc = 105000;
    /* Linux and Android stop at 3.40 V. 50 mV more pay for a stop that takes longer. */
    int32_t low_mv = 3450;
};
inline constexpr Limits limits_from(int32_t soc_c, int32_t low_mv) noexcept { /* 0: not given */
    Limits l;
    if (soc_c != 0) l.soc_off_mc = (soc_c < 70 ? 70 : soc_c > 110 ? 110 : soc_c) * 1000;
    if (low_mv != 0) l.low_mv = low_mv < 3350 ? 3350 : low_mv > 3800 ? 3800 : low_mv;
    return l;
}

inline constexpr int32_t kSocFastMc = 90000; /* look more often from here on */
/* While the clocks are up: eight busy cores pass 82 C within a second. */
inline constexpr uint32_t kFastMs = 100u;
/* No time left for an orderly stop: the file systems matter less than the chip. Above any limit from limits_from(), below
 * the 117 C at which Android's firmware resets. */
inline constexpr int32_t kCutMc = 112000;
inline constexpr int32_t kNearLimitMc = 100000; /* look as often as with the clocks up */
inline constexpr uint32_t kCutSilentMs = 1000u;
inline constexpr int32_t kSocLostHotMc = 95000;   /* Linux's "hot" */
inline constexpr int32_t kBoardOffMc = 70000;     /* 52 C is the most it had in Linux under full load */
inline constexpr int32_t kBoardOnlyOffMc = 60000; /* without the chip's own sensors */
inline constexpr uint32_t kSensorLostMs = 3000u;
inline constexpr uint32_t kSensorBackSamples = 10u;
inline constexpr uint32_t kBlindMs = 120000u;
inline constexpr uint32_t kBatteryBlindMs = 300000u;
inline constexpr int32_t kFlatMv = 3300;
inline constexpr int32_t kHighMv = 4420;       /* the main charger ends at 4350 */
inline constexpr int32_t kHighSecondMv = 4360; /* with the second charger on, which may go on to 4400 */
inline constexpr int32_t kChargingMa = 50;
inline constexpr uint32_t kBatterySamples = 10u;
inline constexpr uint32_t kBatteryEveryMs = 900u;

/* Fan duty, 0 to 255. The board's curve is the one that Linux uses on this board for long work. */
inline constexpr uint32_t kDutyFull = FAN_FULL;
inline constexpr uint32_t kDutyQuiet = FAN_QUIET;
inline constexpr uint32_t kDutyDownStep = 25u;
inline constexpr uint32_t kDutyDownMs = 5000u;
inline constexpr uint32_t ramp(int32_t mc, int32_t quiet_mc, int32_t full_mc) noexcept {
    if (mc <= quiet_mc) return kDutyQuiet;
    if (mc >= full_mc) return kDutyFull;
    return kDutyQuiet + static_cast<uint32_t>(static_cast<int64_t>(mc - quiet_mc) * (kDutyFull - kDutyQuiet) /
                                              (full_mc - quiet_mc));
}
inline constexpr uint32_t board_duty(int32_t mc) noexcept {
    return ramp(mc, 42000, 46000);
}
inline constexpr uint32_t soc_duty(int32_t mc) noexcept {
    return ramp(mc, 65000, 85000);
}

/* With the clocks up. The chip passes 80 C within a second whatever the fan does, and the clocks' driver answers that. What
 * the fan decides is how warm the board gets over minutes, so its speed follows the board, without jumps that one can hear.
 * kBusyDuty costs next to no work at full load, heat-soaked; malum_fan_busy=PERCENT replaces it. Measured in Linux at 65 %,
 * against the whole fan: 1.9 % less from all cores and 0.3 % from the big ones, with the GPU busy too 2.7 % and 3.1 %, and a
 * board that is 1.5 to 2.2 C warmer, 51.0 C at most. At 40 % all cores lost 9 to 11 %. */
inline constexpr uint32_t kBusyDuty = 178u; /* 70 % */
inline constexpr int32_t kBusyFromMc = 40000, kBusyMc = 44000, kBusyToMc = 51500;
/* Above what full load reaches with kBusyDuty, about 51 C, and 4 C before the charger takes less from the supply. The battery
 * has no sensor, only the board near it: with malum_charge it gets 500 mA at most from 45 C on (mt6893_charge_policy.hpp).
 * Nothing ever stops the charging. */
inline constexpr int32_t kFanFullBoardMc = 53000;
inline constexpr int32_t kFanFullSocMc = 85000; /* the clocks go back to the start rows */
inline constexpr uint32_t kFanFullMs = 30000u;  /* at least that long */
/* The board has to be that much cooler before the fan slows down. */
inline constexpr int32_t kBusyBackMc = 2000;
inline constexpr uint32_t kBusyStep = 13u, kBusyStepMs = 5000u;
/* The board's sensor alone would do if it could not fail. A chip that stays this warm for a minute or so gets the whole fan
 * too, in the same small steps: the clocks' driver goes down from 80 C on, so with a fan that is fast enough the mean is lower. */
inline constexpr int32_t kChipLongMc = 82000, kChipLongBackMc = 79000;
inline constexpr int64_t kChipLongMs = 60000;
/* And a board under load never reads the same to the thousandth of a degree for this long. */
inline constexpr uint32_t kBoardFrozenMs = 300000u;
inline constexpr uint32_t duty_of(uint32_t percent) noexcept { /* never less than what surely turns the fan */
    return percent >= 100u                           ? kDutyFull
           : percent * kDutyFull / 100u < kDutyQuiet ? kDutyQuiet
                                                     : percent * kDutyFull / 100u;
}
inline constexpr uint32_t between(int32_t mc, int32_t from_mc, int32_t to_mc, uint32_t from,
                                  uint32_t to) noexcept {
    return from + static_cast<uint32_t>(static_cast<int64_t>(mc - from_mc) * (to - from) / (to_mc - from_mc));
}
inline constexpr uint32_t busy_duty(int32_t mc, uint32_t busy) noexcept {
    if (mc <= kBusyFromMc) return kDutyQuiet;
    if (mc < kBusyMc) return between(mc, kBusyFromMc, kBusyMc, kDutyQuiet, busy);
    if (mc <= kBusyToMc) return busy;
    return mc < kFanFullBoardMc ? between(mc, kBusyToMc, kFanFullBoardMc, busy, kDutyFull) : kDutyFull;
}

struct Sample {
    uint32_t now_ms = 0u;
    bool soc_ok = false;    /* all CPU sensors answered */
    bool soc_exact = false; /* and their calibration is known. If not, soc_mc is the most that it can be. */
    int32_t soc_mc = 0;     /* the hottest */
    bool board_ok = false;
    int32_t board_mc = 0;
    bool mv_ok = false;
    int32_t mv = 0;
    bool ma_ok = false;
    int32_t ma = 0; /* positive: charging */
    bool second_charger_on = false;
    bool still_fast = false; /* the cores run faster than the fan can cool, whatever was asked for */
    bool clocks_up = false;
    bool given_up = false; /* the clocks' driver has: with still_fast nothing slows the cores down any more */
    uint32_t test_duty = 0u; /* a measuring program sets the fan; 0: none does */
};

struct Decision {
    uint32_t duty = kDutyFull;
    uint32_t next_ms = 1000u; /* when to look again */
    Stop stop = Stop::None;   /* stays, once set */
    int32_t average_mv = 0;   /* 0: not known yet */
    bool cut = false;         /* the power, now; stays, once set */
    bool fan_forced = true;   /* full because of a sensor, not of a temperature */
};

/* One sensor over time. */
class Watched {
  public:
    void step(bool ok, int32_t mc, uint32_t now) noexcept {
        if (!started_) {
            started_ = true;
            seen_ms_ = now;
        }
        if (ok) {
            value_ = mc;
            seen_ms_ = now;
            if (good_ < kSensorBackSamples) ++good_;
        } else if (silent_ms(now) >= kSensorLostMs) {
            good_ = 0u;
            unbroken_ = false;
        }
    }
    /* Worth believing: some good readings in a row, and none missing for longer than a moment. */
    bool trusted() const noexcept { return good_ >= kSensorBackSamples; }
    /* For the first readings: good so far, but not many yet. */
    bool good_so_far() const noexcept { return unbroken_ && good_ != 0u; }
    bool lost(uint32_t now) const noexcept { return silent_ms(now) >= kSensorLostMs; }
    uint32_t silent_ms(uint32_t now) const noexcept { return now - seen_ms_; }
    int32_t value() const noexcept { return value_; }

  private:
    int32_t value_ = kUnknownMc;
    uint32_t seen_ms_ = 0u, good_ = 0u;
    bool started_ = false, unbroken_ = true;
};

class Policy {
  public:
    /* `duty`: what the fan starts with, fan_start_duty(). If less than full, Linux's readings vouch for the first ones here:
     * the fan does not wait at full speed until there are kSensorBackSamples of them. */
    explicit Policy(const Limits &limits = {}, uint32_t duty = kDutyFull, uint32_t busy = kBusyDuty) noexcept
        : limits_(limits), vouched_(duty < kDutyFull), duty_(duty), busy_(busy) {}

    Decision step(const Sample &s) noexcept {
        Decision d;
        soc_.step(s.soc_ok, s.soc_mc, s.now_ms);
        board_.step(s.board_ok, s.board_mc, s.now_ms);
        watch_long(s);
        const Stop heat = check_heat(s);
        const Stop battery = check_battery(s, d);
        if (stop_ == Stop::None) stop_ = heat != Stop::None ? heat : battery;
        d.stop = stop_;
        /* Never for a single reading. Without readings: the chip was too hot just now, or nothing slows it down. The clocks'
         * driver leaves the fast rows within half a second of the last good reading, if the firmware obeys. */
        count(boiling_, s.soc_ok, s.soc_mc >= kCutMc);
        const bool silent = soc_.silent_ms(s.now_ms) >= kCutSilentMs;
        cut_ = cut_ || boiling_ >= 2u || (silent && (stop_ == Stop::SocHot || s.still_fast));
        if (cut_ && stop_ == Stop::None) d.stop = stop_ = Stop::SocLostHot;
        d.cut = cut_;
        set_fan(s, d);
        const bool hurry =
            stop_ != Stop::None || hot_ != 0u || (soc_.value() != kUnknownMc && soc_.value() >= kSocFastMc);
        const bool near = soc_.value() != kUnknownMc && soc_.value() >= kNearLimitMc;
        d.next_ms = s.clocks_up || s.still_fast || near ? kFastMs : hurry ? 250u : 1000u;
        return d;
    }

  private:
    /* Counters only go back to 0 on a good reading below the limit, not on a missing one. */
    static void count(uint32_t &n, bool ok, bool over) noexcept {
        if (ok) n = over ? n + 1u : 0u;
    }

    Stop check_heat(const Sample &s) noexcept {
        const uint32_t now = s.now_ms;
        const bool soc_lost = soc_.lost(now), board_lost = board_.lost(now);
        count(hot_, s.soc_ok, s.soc_mc >= limits_.soc_off_mc);
        count(board_hot_, s.board_ok, s.board_mc >= (soc_lost ? kBoardOnlyOffMc : kBoardOffMc));
        if (hot_ >= 2u) return Stop::SocHot;
        if (board_hot_ >= 3u) return Stop::BoardHot;
        if (soc_lost && soc_.value() != kUnknownMc && soc_.value() >= kSocLostHotMc) return Stop::SocLostHot;
        if (soc_lost && board_lost && soc_.silent_ms(now) >= kBlindMs && board_.silent_ms(now) >= kBlindMs)
            return Stop::NoSensor;
        return Stop::None;
    }

    Stop check_battery(const Sample &s, Decision &d) noexcept {
        if (!battery_started_) {
            battery_started_ = true;
            battery_seen_ms_ = s.now_ms;
        }
        if (s.mv_ok && (filled_ == 0u || s.now_ms - battery_seen_ms_ >= kBatteryEveryMs)) {
            /* After a gap the old values say nothing about now. */
            if (s.now_ms - battery_seen_ms_ > kBatterySamples * 1000u) filled_ = next_ = 0u;
            battery_seen_ms_ = s.now_ms;
            mv_[next_] = s.mv;
            ma_[next_] = s.ma_ok ? s.ma : 0;
            next_ = (next_ + 1u) % kBatterySamples;
            if (filled_ < kBatterySamples) ++filled_;
            count(flat_, true, s.mv < kFlatMv);
        }
        if (s.now_ms - battery_seen_ms_ >= kBatteryBlindMs) return Stop::NoBattery;
        if (flat_ >= 3u) return Stop::BatteryFlat;
        if (filled_ < kBatterySamples) return Stop::None;
        int32_t mv = 0, ma = 0;
        for (uint32_t i = 0u; i < kBatterySamples; ++i) {
            mv += mv_[i];
            ma += ma_[i];
        }
        mv /= static_cast<int32_t>(kBatterySamples);
        ma /= static_cast<int32_t>(kBatterySamples);
        d.average_mv = mv;
        if (mv < limits_.low_mv && ma < kChargingMa) return Stop::BatteryLow;
        if (mv >= (s.second_charger_on ? kHighSecondMv : kHighMv)) return Stop::BatteryHigh;
        return Stop::None;
    }

    /* What only shows over minutes: the chip's mean, and a board sensor that repeats itself. */
    void watch_long(const Sample &s) noexcept {
        if (s.board_ok && (s.board_mc != frozen_mc_ || !s.clocks_up)) {
            frozen_mc_ = s.board_mc;
            frozen_ms_ = s.now_ms;
        }
        frozen_ = s.clocks_up && s.now_ms - frozen_ms_ >= kBoardFrozenMs;
        if (!s.soc_ok) return;
        const int64_t now = static_cast<int64_t>(s.soc_mc) * 1000;
        const int64_t dt = s.now_ms - mean_ms_ < 1000u ? s.now_ms - mean_ms_ : 1000;
        mean_ = mean_ == 0 ? now : mean_ + (now - mean_) * dt / kChipLongMs;
        mean_ms_ = s.now_ms;
        if (mean_ >= static_cast<int64_t>(kChipLongMc) * 1000) warm_long_ = true;
        if (mean_ < static_cast<int64_t>(kChipLongBackMc) * 1000) warm_long_ = false;
    }

    /* With the clocks up and all sensors good. False: the whole fan. */
    bool set_busy_fan(const Sample &s) noexcept {
        if (s.given_up && s.still_fast) return false;
        if (soc_.value() >= kFanFullSocMc || board_.value() >= kFanFullBoardMc) {
            near_ = true;
            near_ms_ = s.now_ms;
        } else if (near_ && s.now_ms - near_ms_ >= kFanFullMs) {
            near_ = false;
        }
        if (near_ || frozen_) return false;
        if (s.test_duty != 0u && !warm_long_) {
            duty_ = s.test_duty < kDutyQuiet ? kDutyQuiet : s.test_duty > kDutyFull ? kDutyFull : s.test_duty;
            duty_ms_ = s.now_ms;
            return true;
        }
        if (busy_ >= kDutyFull) return false;
        if (s.now_ms - duty_ms_ < kBusyStepMs) return true;
        const uint32_t up = warm_long_ ? kDutyFull : busy_duty(board_.value(), busy_),
                       down = warm_long_ ? kDutyFull : busy_duty(board_.value() + kBusyBackMc, busy_);
        if (up > duty_)
            duty_ = up - duty_ > kBusyStep ? duty_ + kBusyStep : up;
        else if (down < duty_)
            duty_ = duty_ - down > kBusyStep ? duty_ - kBusyStep : down;
        else
            return true;
        duty_ms_ = s.now_ms;
        return true;
    }

    /* Up at once, down slowly. */
    void set_fan(const Sample &s, Decision &d) noexcept {
        if (s.soc_ok) exact_ = s.soc_exact;
        d.fan_forced = !trusted(soc_) || !trusted(board_) || !exact_;
        if (!d.fan_forced && s.clocks_up && stop_ == Stop::None && set_busy_fan(s)) {
            d.duty = duty_;
            return;
        }
        uint32_t want = kDutyFull;
        if (!d.fan_forced && !s.clocks_up && stop_ == Stop::None) {
            const uint32_t soc = soc_duty(soc_.value()), board = board_duty(board_.value());
            want = soc > board ? soc : board;
        }
        if (want >= duty_) {
            duty_ = want;
            duty_ms_ = s.now_ms;
        } else if (s.now_ms - duty_ms_ >= kDutyDownMs) {
            duty_ = duty_ - want > kDutyDownStep ? duty_ - kDutyDownStep : want;
            duty_ms_ = s.now_ms;
        }
        d.duty = duty_;
    }

    bool trusted(const Watched &w) const noexcept { return w.trusted() || (vouched_ && w.good_so_far()); }

    Limits limits_;
    bool vouched_;
    Watched soc_, board_;
    Stop stop_ = Stop::None;
    uint32_t hot_ = 0u, board_hot_ = 0u, flat_ = 0u, boiling_ = 0u;
    bool cut_ = false;
    int32_t mv_[kBatterySamples] = {}, ma_[kBatterySamples] = {};
    uint32_t filled_ = 0u, next_ = 0u, battery_seen_ms_ = 0u;
    bool battery_started_ = false, exact_ = false;
    uint32_t duty_, duty_ms_ = 0u, busy_;
    bool near_ = false; /* a limit, a moment ago */
    uint32_t near_ms_ = 0u;
    int32_t frozen_mc_ = kUnknownMc;
    uint32_t frozen_ms_ = 0u, mean_ms_ = 0u;
    int64_t mean_ = 0; /* of the chip, in millionths of a degree */
    bool frozen_ = false, warm_long_ = false;
};

} // namespace malum::mt6893_safety
