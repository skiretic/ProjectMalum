// SPDX-License-Identifier: MIT
//
// MT6893 temperature sensors: lets one controller reset the chip by itself
// when a sensor gets too hot. The last net below the software's own limits.
//
// Freestanding C++20. No global state, no allocation, no library.
//
// The caller passes an object with
//   uint32_t rd32(uint32_t offset)                    this controller
//   void     wr32(uint32_t offset, uint32_t value)
//   uint32_t reset_rd(uint32_t offset)                the reset unit
//   void     reset_wr(uint32_t offset, uint32_t value)
//   uint64_t now_us()
//   void     sleep_ms(uint32_t)
// The clock gate of the block is open. Nobody else reads or changes this
// controller during a call.
//
// A false alarm resets the device at once, so any doubt ends in "not armed".
// Two things can not go wrong because of how this is built:
// - A threshold for a listening reset unit is a type that only the check of
//   the limits can make: 115 to 119 C.
// - A sensor to compare is a type that only the check of 20 readings can make.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_heat_stop {

// The two registers of the reset unit as they were read.
struct ResetUnit {
    uint32_t request;   // 0x30: may the temperature controller reset
    uint32_t interrupt; // 0x34: an interrupt in place of the reset
};

struct Result {
    // arm: it is armed. rehearse: everything answered as it should.
    bool good;
    // The first reason if not. Never null; empty when good.
    const char *failure;
    // What was found before anything was changed. Only true if `looked`.
    ResetUnit found;
    bool looked;
    // After a failure: nothing was changed, or all of it was taken back. If
    // false, see disarm().
    bool clean;
};

namespace detail {

inline constexpr uint32_t max_sensors = 4;

// Controller.
inline constexpr uint32_t reg_measure = 0x00;
inline constexpr uint32_t reg_interrupts = 0x0C;
inline constexpr uint32_t reg_stages = 0x10;
inline constexpr uint32_t reg_scale = 0x54;   // four of them, 4 apart
inline constexpr uint32_t reg_reading = 0x90; // the same
inline constexpr uint32_t reg_compare = 0xC0;
inline constexpr uint32_t reg_stage_1 = 0xC4;
inline constexpr uint32_t reg_stage_2 = 0xC8;
inline constexpr uint32_t reg_stage_3 = 0xCC;
inline constexpr uint32_t reg_clock = 0xE4;

inline constexpr uint32_t stage_3_bit = 1u << 31; // in 0x0C and in 0x10
inline constexpr uint32_t reading_bits = 0xFFFF;
inline constexpr uint32_t reading_valid = 1u << 16;
inline constexpr uint32_t offset_bits = 0xFFFF;
inline constexpr uint32_t shield = 0x3FFF;

// Compare one chosen sensor. The other choices would take in sensors that
// are not there, and those read as the hottest value of all.
constexpr uint32_t compare_one(uint32_t sensor) {
    return 2u << 16 | sensor << 18;
}

// Reset unit.
inline constexpr uint32_t unit_request = 0x30;
inline constexpr uint32_t unit_interrupt = 0x34;
inline constexpr uint32_t unit_request_key = 0x33u << 24;
inline constexpr uint32_t unit_interrupt_key = 0x44u << 24;
inline constexpr uint32_t unit_key_bits = 0xFFu << 24;
inline constexpr uint32_t unit_heat = 1u << 18;

// Limits. Temperatures in thousandths of a degree.
inline constexpr int32_t limit_least = 115000;
inline constexpr int32_t limit_most = 119000;
inline constexpr uint32_t g_least = 1;
inline constexpr uint32_t g_most = 61;
inline constexpr uint32_t scale_least = 3300;
inline constexpr uint32_t scale_most = 9200;
inline constexpr int64_t cool_least = 0;
inline constexpr int64_t cool_most = 90000;
inline constexpr int64_t step_most = 10000;
inline constexpr int64_t rehearsal_distance = 10000;

inline constexpr uint32_t readings_needed = 20;
inline constexpr uint32_t readings_apart_ms = 50;
inline constexpr uint32_t compare_ms = 3; // at least 2 are needed
inline constexpr uint32_t rehearsal_ms = 20;

// reading = (g * 500 + 252500 - temperature) * 16384 / 252500
inline constexpr int64_t span = 252500;
inline constexpr int64_t reading_one = 16384;

constexpr bool g_is_allowed(uint32_t g) {
    return g >= g_least && g <= g_most;
}

constexpr uint32_t reading_at(uint32_t g, int64_t temperature) {
    const int64_t above = int64_t{g} * 500 + span - temperature;
    return above > 0 ? static_cast<uint32_t>(above * reading_one / span) : 0;
}

// The temperature of a reading, times 16384 so that nothing is rounded.
constexpr int64_t exact_temperature(uint32_t g, uint32_t reading) {
    return (int64_t{g} * 500 + span) * reading_one - int64_t{reading} * span;
}

// A threshold that may meet a listening reset unit.
class StopThreshold {
  public:
    static constexpr StopThreshold make(uint32_t g, int32_t limit) {
        const bool good = g_is_allowed(g) && limit >= limit_least && limit <= limit_most;
        return StopThreshold(good ? reading_at(g, limit) : 0);
    }
    constexpr uint32_t value() const { return bits; }
    constexpr bool allowed() const { return bits != 0; }

  private:
    constexpr explicit StopThreshold(uint32_t value) : bits(value) {}
    uint32_t bits;
};

template <class Hardware> class Controller;

// A sensor that has passed all checks of its readings.
class TrustedSensor {
  public:
    constexpr bool trusted() const { return is_trusted; }
    constexpr uint32_t number() const { return sensor; }
    constexpr uint32_t reading() const { return last; }

  private:
    template <class Hardware> friend class Controller;
    bool is_trusted = false;
    uint32_t sensor = 0;
    uint32_t last = 0;
    uint32_t scale_then = 0;
};

template <class Hardware> class Controller {
  public:
    explicit Controller(Hardware &hardware) : hw(hardware) {}

    const char *reason() const { return failure; }

    // Remembers the first failure only.
    bool fail(const char *text) {
        if (!*failure) failure = text;
        return false;
    }

    // ---- Looking only ----

    bool clock_runs() { return hw.rd32(reg_clock) & 1; }

    // All checks of a sensor. Writes nothing.
    TrustedSensor trust(uint32_t sensor, uint32_t g) {
        TrustedSensor result;
        if (!clock_runs()) {
            fail("the controller's clock does not run");
            return result;
        }
        // Bits in 0x0C and 0x10 say nothing here: some are set on a device on
        // which nothing is armed.
        if (hw.rd32(reg_compare) || hw.rd32(reg_stage_1) || hw.rd32(reg_stage_2) || hw.rd32(reg_stage_3)) {
            fail("a comparison is set already");
            return result;
        }
        result.sensor = sensor;
        result.scale_then = hw.rd32(reg_scale + 4 * sensor);
        if (!is_measured(result)) return result;

        bool moved = false;
        for (uint32_t n = 0; n < readings_needed; ++n) {
            if (n && !pause(readings_apart_ms)) {
                fail("the time does not pass");
                return result;
            }
            const uint32_t raw = hw.rd32(reg_reading + 4 * sensor);
            const uint32_t now = raw & reading_bits;
            if (!(raw & reading_valid) || now == 0) {
                fail("a reading is missing");
                return result;
            }
            const int64_t exact = exact_temperature(g, now);
            if (exact < cool_least * reading_one || exact > cool_most * reading_one) {
                fail("a reading is not between 0 and 90 degrees");
                return result;
            }
            if (n) {
                const int64_t step = exact - exact_temperature(g, result.last);
                if (step >= step_most * reading_one || step <= -step_most * reading_one) {
                    fail("the readings jump");
                    return result;
                }
                moved = moved || step != 0;
            }
            result.last = now;
        }
        if (!moved) {
            fail("the readings never change");
            return result;
        }
        // About a second has gone by.
        result.is_trusted = is_measured(result);
        return result;
    }

    ResetUnit look_at_unit() { return {hw.reset_rd(unit_request), hw.reset_rd(unit_interrupt)}; }

    bool unit_listens() {
        const ResetUnit unit = look_at_unit();
        return (unit.request & unit_heat) && !(unit.interrupt & unit_heat);
    }

    bool unit_is_deaf() { return !(hw.reset_rd(unit_request) & unit_heat); }

    bool interrupt_is_on() { return (hw.rd32(reg_interrupts) & stage_3_bit) != 0; }

    // ---- Changing ----

    // Everything up to the armed state. On false the caller has to disarm.
    bool arm(const TrustedSensor &sensor, const StopThreshold &threshold) {
        if (!sensor.trusted() || !threshold.allowed()) return fail("not checked");
        const uint32_t compare = compare_one(sensor.number());

        if (!raise_shield() || !set_interrupt(false)) return false;
        // The choice first: as long as the threshold is 0 nothing compares.
        hw.wr32(reg_compare, compare | shield);
        hw.wr32(reg_stage_3, threshold.value());
        if (!holds(compare | shield, threshold.value()) || !silent_behind_shield()) return false;

        // The reset unit only now, when the controller is known to be silent.
        // The interrupt goes off first, so that a unit that listens never
        // sends one.
        change_unit(unit_interrupt, unit_interrupt_key, false);
        change_unit(unit_request, unit_request_key, true);
        if (!unit_listens()) return fail("the reset unit does not stay as it was set");

        // Once more all that has to hold when the shield falls.
        if (!holds(compare | shield, threshold.value()) || !is_measured(sensor)) return false;
        if (interrupt_is_on()) return fail("the interrupt does not stay off");
        if (stage_3_reached()) return fail("too hot behind the shield");
        hw.wr32(reg_compare, compare);

        if (!holds(compare, threshold.value())) return false;
        return unit_listens() || fail("the reset unit does not stay as it was set");
    }

    // The reset unit stops listening. True only if it reads so afterwards.
    bool deafen_unit() {
        change_unit(unit_request, unit_request_key, false);
        return unit_is_deaf();
    }

    // Compares with a threshold of any height, but only while the reset unit
    // does not listen. `answered` tells if stage 3 was reached.
    bool compare_once(const TrustedSensor &sensor, uint32_t threshold, bool &answered) {
        if (!sensor.trusted()) return fail("not checked");
        const uint32_t compare = compare_one(sensor.number());
        if (!raise_shield() || !set_interrupt(true)) return false;
        if (!unit_is_deaf()) return fail("the reset unit listens again");
        hw.wr32(reg_compare, compare | shield);
        hw.wr32(reg_stage_3, threshold);
        if (!holds(compare | shield, threshold) || !silent_behind_shield() || !is_measured(sensor))
            return false;
        if (!unit_is_deaf()) return fail("the reset unit listens again");

        // Stage 3 was seen at 0 just now, so from here on a 1 is a change.
        hw.wr32(reg_compare, compare);
        answered = false;
        for (uint32_t ms = 0; ms < rehearsal_ms && !answered; ++ms) {
            if (!pause(1)) return fail("the time does not pass");
            answered = stage_3_reached();
        }
        return holds(compare, threshold);
    }

    // Back to no comparison, from any state. See disarm() below.
    bool disarm(const ResetUnit *found) {
        // Without its clock the controller can not be reached. It is switched
        // on, as the setup that follows does anyway.
        if (!clock_runs()) {
            hw.wr32(reg_clock, 1);
            if (!clock_runs()) {
                deafen_unit();
                return false;
            }
        }

        // Only the offset changes in the first write. The choice stays until
        // the threshold is gone.
        hw.wr32(reg_compare, (hw.rd32(reg_compare) & ~offset_bits) | shield);
        hw.wr32(reg_stage_3, 0);
        hw.wr32(reg_stage_1, 0);
        hw.wr32(reg_stage_2, 0);
        hw.wr32(reg_compare, shield);

        // The comparison runs without a threshold now. Stage 3 is cleared
        // after that, so that nothing old can reach a unit that listens again.
        // The interrupt goes off only after the look at it: whether the sign
        // can still be seen without the interrupt isn't known.
        pause(compare_ms);
        hw.wr32(reg_stages, stage_3_bit);
        const bool sign_left = stage_3_reached();
        set_interrupt(false);

        // A threshold that stays must not meet a listening unit, whatever was
        // found. If the unit can not be made deaf either, the shield stays.
        if (hw.rd32(reg_stage_3) != 0) {
            if (deafen_unit()) hw.wr32(reg_compare, 0);
            return false;
        }
        hw.wr32(reg_compare, 0);
        if (hw.rd32(reg_compare) || hw.rd32(reg_stage_1) || hw.rd32(reg_stage_2) || hw.rd32(reg_stage_3)) {
            deafen_unit();
            return false;
        }
        return give_back(found, sign_left);
    }

  private:
    Hardware &hw;
    const char *failure = "";

    // Clock, measuring and scale are what the trust was built on.
    bool is_measured(const TrustedSensor &sensor) {
        if (!clock_runs()) return fail("the controller's clock does not run");
        if (!(hw.rd32(reg_measure) >> sensor.sensor & 1)) return fail("the sensor is not measured");
        const uint32_t scale = hw.rd32(reg_scale + 4 * sensor.sensor);
        if (scale < scale_least || scale > scale_most) return fail("the scale of the sensor is out of range");
        if (scale != sensor.scale_then) return fail("the scale of the sensor has changed");
        return true;
    }

    bool stage_3_reached() { return (hw.rd32(reg_stages) & stage_3_bit) != 0; }

    // At least this long by the clock, also if a sleep ends early. False if
    // the clock stands.
    bool pause(uint32_t ms) {
        const uint64_t from = hw.now_us();
        for (uint32_t tries = 0; tries < 10; ++tries) {
            hw.sleep_ms(ms);
            if (hw.now_us() - from >= uint64_t{ms} * 1000) return true;
        }
        return false;
    }

    bool raise_shield() {
        hw.wr32(reg_compare, (hw.rd32(reg_compare) & ~offset_bits) | shield);
        return (hw.rd32(reg_compare) & offset_bits) == shield || fail("the shield does not stay up");
    }

    bool holds(uint32_t compare, uint32_t threshold) {
        if (hw.rd32(reg_compare) != compare) return fail("the choice of the sensor does not stay");
        if (hw.rd32(reg_stage_3) != threshold) return fail("the threshold does not stay");
        return true;
    }

    // Only bit 31. The others may be set by somebody else and stay.
    bool set_interrupt(bool on) {
        const uint32_t old = hw.rd32(reg_interrupts);
        const uint32_t wanted = on ? old | stage_3_bit : old & ~stage_3_bit;
        if (wanted != old) hw.wr32(reg_interrupts, wanted);
        return interrupt_is_on() == on || fail("the interrupt does not stay as it was set");
    }

    // Lets the comparison run with its new values and the shield up. An old
    // bit proves nothing, so it is cleared first, and only a new one counts.
    // One that can not be cleared would hide a change: not armed then.
    bool silent_behind_shield() {
        hw.wr32(reg_stages, stage_3_bit);
        if (stage_3_reached()) return fail("the sign of stage 3 can not be cleared");
        if (!pause(compare_ms)) return fail("the time does not pass");
        return !stage_3_reached() || fail("too hot behind the shield");
    }

    // Changes our one bit of a register of the reset unit, if it has to.
    void change_unit(uint32_t offset, uint32_t key, bool on) {
        const uint32_t old = hw.reset_rd(offset);
        if (((old & unit_heat) != 0) == on) return;
        hw.reset_wr(offset, (old & ~(unit_key_bits | unit_heat)) | (on ? unit_heat : 0) | key);
    }

    bool give_back(const ResetUnit *found, bool sign_left) {
        if (!found) return true;
        const bool request = found->request & unit_heat;
        const bool interrupt = found->interrupt & unit_heat;
        // A unit that is deaf must not begin to listen to a sign of stage 3
        // that can not be cleared. If it listens already, nothing came of it,
        // and such a sign proves nothing.
        if (request && unit_is_deaf() && sign_left) return false;
        // One that shall not listen stops first; one that shall begins last.
        if (!request) change_unit(unit_request, unit_request_key, false);
        change_unit(unit_interrupt, unit_interrupt_key, interrupt);
        if (request) change_unit(unit_request, unit_request_key, true);
        const ResetUnit now = look_at_unit();
        return ((now.request & unit_heat) != 0) == request && ((now.interrupt & unit_heat) != 0) == interrupt;
    }
};

} // namespace detail

// The threshold for a limit in thousandths of a degree, or 0 if the limit is
// not within 115 to 119 C or `g` not within 1 to 61.
constexpr uint32_t threshold_for(uint32_t g, int32_t limit) {
    return detail::StopThreshold::make(g, limit).value();
}

// Takes any comparison away, whoever set it: no threshold, no choice, no
// offset. `found`: what our bit in each register of the reset unit goes back
// to, or null to leave the unit alone.
//
// False: not all of it stayed. If the controller itself could not be cleaned,
// the reset unit was told not to listen to any temperature controller,
// whatever `found` says; if that failed too, the shield is still up. Do not
// believe a reading of this controller then.
template <class Hardware> bool disarm(Hardware &hardware, const ResetUnit *found) {
    return detail::Controller<Hardware>(hardware).disarm(found);
}

// Arms one sensor of this controller, which has to be disarmed. `agreed`: the
// sensors agree with the one on the board. Takes a little over a second.
// If a check fails before the first change, nothing is written.
// Before the first call all seven controllers have to be disarmed: from then
// on the reset unit listens to each of them.
template <class Hardware>
Result arm(Hardware &hardware, uint32_t sensor, uint32_t g, int32_t limit, bool agreed) {
    using namespace detail;
    if (sensor >= max_sensors) return {false, "no such sensor", {}, false, true};
    const StopThreshold threshold = StopThreshold::make(g, limit);
    if (!threshold.allowed())
        return {false, "the limit or the chip's number is out of range", {}, false, true};
    if (!agreed) return {false, "the sensors do not agree with the board's", {}, false, true};

    Controller<Hardware> controller(hardware);
    const ResetUnit found = controller.look_at_unit();
    const TrustedSensor trusted = controller.trust(sensor, g);
    if (!trusted.trusted()) return {false, controller.reason(), found, true, true};
    if (controller.arm(trusted, threshold)) return {true, "", found, true, true};
    const bool clean = controller.disarm(&found);
    return {false, controller.reason(), found, true, clean};
}

// Is this sensor still compared with this threshold, and would a reset
// follow? Reads only.
template <class Hardware> bool still_armed(Hardware &hardware, uint32_t sensor, uint32_t threshold) {
    using namespace detail;
    if (sensor >= max_sensors || threshold == 0) return false;
    Controller<Hardware> controller(hardware);
    return controller.clock_runs() && (hardware.rd32(reg_measure) >> sensor & 1) &&
           hardware.rd32(reg_compare) == compare_one(sensor) && hardware.rd32(reg_stage_3) == threshold &&
           controller.unit_listens();
}

// Shows on a cool device that comparison, choice and formula work, while the
// reset unit does not listen. Only on request, never at each start.
template <class Hardware> Result rehearse(Hardware &hardware, uint32_t sensor, uint32_t g) {
    using namespace detail;
    if (sensor >= max_sensors) return {false, "no such sensor", {}, false, true};
    if (!g_is_allowed(g)) return {false, "the chip's number is out of range", {}, false, true};

    Controller<Hardware> controller(hardware);
    const ResetUnit found = controller.look_at_unit();
    const TrustedSensor trusted = controller.trust(sensor, g);
    if (!trusted.trusted()) return {false, controller.reason(), found, true, true};

    // The controller was not touched yet, so if the unit goes on listening
    // there is nothing to take back.
    if (!controller.deafen_unit())
        return {false, "the reset unit can not be told not to listen", found, true, true};

    const int64_t now = exact_temperature(g, trusted.reading()) / reading_one;
    bool answered = false;
    bool good = controller.compare_once(trusted, reading_at(g, now + rehearsal_distance), answered);
    if (good && answered) good = controller.fail("it answers although the sensor is below the threshold");
    if (good) {
        good = controller.compare_once(trusted, reading_at(g, now - rehearsal_distance), answered);
        if (good && !answered)
            good = controller.fail("it does not answer although the sensor is above the threshold");
    }
    // Gives the reset unit back last, and only if all is silent.
    const bool clean = controller.disarm(&found);
    if (good && !clean) good = controller.fail("not all could be taken back");
    if (good && controller.interrupt_is_on()) good = controller.fail("the interrupt does not stay off");
    return {good, good ? "" : controller.reason(), found, true, clean};
}

} // namespace malum::mt6893_heat_stop
