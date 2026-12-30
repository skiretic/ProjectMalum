// SPDX-License-Identifier: MIT
//
// MT6893 temperature sensors: takes one controller from any state to
// measuring, or leaves it stopped and says why.
//
// Freestanding C++20. No global state, no allocation, no library.
//
// The caller has opened the clock gate of the block. It passes an object with
//   uint32_t rd32(uint32_t offset)
//   void     wr32(uint32_t offset, uint32_t value)
//   uint64_t now_us()           part of the interface, not needed here
//   void     spin_us(uint32_t)  waits at least that long
//
// The rule behind everything here: a missing sensor is safe (the fan runs at
// full speed), a sensor that reads too cool is not. So measuring is switched
// on in one place only, after every check, and any doubt ends in "not ready".

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_sensor_start {

struct Result {
    bool ready;
    // How many sensors got the factory's count in place of the measured one.
    uint32_t factory_counts;
    // The first thing that failed. Never null; empty when ready.
    const char *failure;
};

// The count to use for the scale. A measured count is believed if it is
// within 6.1 % of the factory's.
constexpr uint32_t choose_count(uint32_t measured, uint32_t factory) {
    if (measured == 0 || factory == 0) return factory;
    const uint64_t larger = measured > factory ? measured : factory;
    const uint64_t smaller = measured > factory ? factory : measured;
    return larger * 1000 / smaller > 1061 ? factory : measured;
}

namespace detail {

inline constexpr uint32_t max_sensors = 4;

// Registers of the controller.
inline constexpr uint32_t reg_measure = 0x00;
inline constexpr uint32_t reg_time_unit = 0x04;
inline constexpr uint32_t reg_pauses = 0x08;
inline constexpr uint32_t reg_interrupts = 0x0C;
inline constexpr uint32_t reg_filter = 0x38;
inline constexpr uint32_t reg_traffic = 0x3C;
inline constexpr uint32_t reg_sensor_map = 0x40;
inline constexpr uint32_t reg_rule = 0x48;
inline constexpr uint32_t reg_number = 0x4C;
inline constexpr uint32_t reg_command = 0x50;
inline constexpr uint32_t reg_scale = 0x54; // four of them, 4 apart
inline constexpr uint32_t reg_answer = 0xB0;
inline constexpr uint32_t reg_clock = 0xE4;

inline constexpr uint32_t measure_sensors = 0xF;
inline constexpr uint32_t measure_one_at_a_time = 1u << 9;
inline constexpr uint32_t traffic_any = 1u << 0 | 1u << 7 | 1u << 10;
inline constexpr uint32_t number_arrived = 1u << 7;
inline constexpr uint32_t command_running = 1u << 24;
inline constexpr uint32_t count_running = 1u << 25;
inline constexpr uint32_t answer_bits = 0xFFFFFF;
inline constexpr uint32_t scale_limit = 1u << 21;

// Values for measuring. Time unit: 12 steps of 256 / 26 MHz, about 118 us.
// All pauses are one unit, and the kind of the hot interrupt is 0.
inline constexpr uint32_t time_unit_value = 1u << 20 | 12u;
inline constexpr uint32_t pauses_value = 1u << 16 | 1u;
inline constexpr uint32_t filter_value = 2u << 9 | 2u << 6 | 2u << 3 | 2u;
inline constexpr uint32_t sensor_map_value = 0x13121110;
inline constexpr uint32_t rule_value = 0x300;

// Commands to the analog part. Bit 30 stays 0 on this chip.
inline constexpr uint32_t command_reset = 0x8103FFFF;
inline constexpr uint32_t command_ask_number = 0x8502FC55;
constexpr uint32_t command_write(uint8_t reg, uint8_t value) {
    return 0x81030000u | uint32_t{reg} << 8 | value;
}
constexpr uint32_t command_read(uint8_t reg) {
    return 0x81020000u | uint32_t{reg} << 8;
}

// Registers of the analog part that have a changing value.
inline constexpr uint8_t analog_count = 0x00;
inline constexpr uint8_t analog_start = 0x03;
inline constexpr uint8_t analog_mode = 0x06;
inline constexpr uint8_t analog_power = 0x08;
inline constexpr uint8_t analog_choice = 0x0D;

inline constexpr uint8_t start_rest = 0x00;
inline constexpr uint8_t start_count = 0x02;
inline constexpr uint8_t mode_by_hand = 0x78;
inline constexpr uint8_t mode_by_controller = 0xB8;
inline constexpr uint8_t power_on = 0xF5;
inline constexpr uint8_t power_restart = 0xFC;
inline constexpr uint8_t power_off = 0xF1;
inline constexpr uint8_t choice_by_controller = 0x10;

struct AnalogValue {
    uint8_t reg;
    uint8_t value;
};

// What the analog part needs once, after its reset. The order is by address;
// no other reason for it is known.
inline constexpr AnalogValue analog_basics[] = {
    {analog_start, start_rest},
    {0x04, 0x20},
    {0x05, 0x00},
    {analog_mode, mode_by_hand},
    {0x07, 0xA6},
    {0x09, 0x8D},
    {0x0A, 0xC4},
    {0x0C, 0x7C},
    {0x0E, 0x00},
};

// Times in microseconds.
inline constexpr uint32_t command_least = 5;
inline constexpr uint32_t settle_least = 20;
inline constexpr uint32_t count_least = 30;
inline constexpr uint32_t wait_limit = 200;

template <class Hardware> class Starter {
  public:
    explicit Starter(Hardware &hardware) : hw(hardware) {}

    Result run(uint32_t sensors, const uint32_t *gains, uint32_t factory_count) {
        // Without its clock no other register may be touched, not even to
        // stop the sensors. So this failure leaves at once.
        hw.wr32(reg_clock, 1);
        if (!(hw.rd32(reg_clock) & 1)) return {false, 0, "the controller's clock does not run"};

        uint32_t factory_counts = 0;
        if (set_up(sensors, gains, factory_count, factory_counts)) return {true, factory_counts, ""};
        hw.wr32(reg_measure, 0);
        return {false, factory_counts, failure};
    }

  private:
    Hardware &hw;
    const char *failure = "";

    // Remembers the first failure only.
    bool fail(const char *text) {
        if (!*failure) failure = text;
        return false;
    }

    // Looks until it is true. The limit is counted in microseconds that were
    // really waited, so a thread that was away for long can not use it up,
    // and there is one more look after the last wait.
    template <class Look> bool wait_until(Look look) {
        for (uint32_t waited = 0; waited < wait_limit; ++waited) {
            if (look()) return true;
            hw.spin_us(1);
        }
        return look();
    }

    // Every command goes through here, so that none can be sent on a busy
    // link or on top of an older one.
    bool command(uint32_t word) {
        if (!wait_until([&] { return !(hw.rd32(reg_traffic) & traffic_any); }))
            return fail("the link does not become idle");
        if (!wait_until([&] { return !(hw.rd32(reg_command) & command_running); }))
            return fail("an older command does not end");
        hw.wr32(reg_command, word);
        hw.spin_us(command_least);
        if (!wait_until([&] { return !(hw.rd32(reg_command) & command_running); }))
            return fail("a command does not end");
        return true;
    }

    bool analog(uint8_t reg, uint8_t value) { return command(command_write(reg, value)); }

    bool wake_analog_part() {
        if (!command(command_reset) || !command(command_ask_number)) return false;
        // The sheet gives no time between the end of the question and the
        // answer, so it gets the same limit as a command.
        if (!wait_until([&] { return (hw.rd32(reg_number) & number_arrived) != 0; }))
            return fail("the analog part does not answer");
        for (const AnalogValue &basic : analog_basics)
            if (!analog(basic.reg, basic.value)) return false;
        return true;
    }

    bool measure_count(uint32_t sensor, uint32_t &count) {
        // The sensor is chosen before the restart, so that the time to become
        // steady covers the choice as well.
        if (!analog(analog_choice, static_cast<uint8_t>(sensor)) || !analog(analog_power, power_on) ||
            !analog(analog_power, power_restart) || !analog(analog_power, power_on))
            return false;
        hw.spin_us(settle_least);

        if (!analog(analog_start, start_count)) return false;
        hw.spin_us(count_least);
        if (!wait_until([&] { return !(hw.rd32(reg_command) & count_running); }))
            return fail("a count does not end");

        if (!command(command_read(analog_count))) return false;
        count = hw.rd32(reg_answer) & answer_bits;

        // Back to rest after the count was read, so that the next start is a
        // change again, and nothing can disturb the number before.
        return analog(analog_start, start_rest);
    }

    bool scales_stay(const uint32_t (&scales)[max_sensors]) {
        for (uint32_t n = 0; n < max_sensors; ++n)
            if (hw.rd32(reg_scale + 4 * n) != scales[n]) return fail("a scale does not stay");
        return true;
    }

    bool set_up(uint32_t sensors, const uint32_t *gains, uint32_t factory_count, uint32_t &factory_counts) {
        // Stop first: commands and measuring share the link. Interrupts go
        // off right after it, so that none comes from old values.
        hw.wr32(reg_measure, 0);
        hw.wr32(reg_interrupts, 0);
        if (hw.rd32(reg_measure) & measure_sensors) return fail("the controller does not stop measuring");

        if (!wake_analog_part()) return false;

        // Unused sensors keep a scale of 0.
        uint32_t scales[max_sensors] = {};
        for (uint32_t n = 0; n < sensors; ++n) {
            uint32_t measured = 0;
            if (!measure_count(n, measured)) return false;
            const uint32_t count = choose_count(measured, factory_count);
            if (count != measured) ++factory_counts;
            const uint64_t scale = uint64_t{count} * gains[n] >> 14;
            if (scale == 0 || scale >= scale_limit) return fail("a scale is out of range");
            scales[n] = static_cast<uint32_t>(scale);
        }

        // Hand the analog part to the controller. The sensor part goes off
        // first, so that mode and choice change while nothing swings; the
        // sheet asks for no order here.
        if (!analog(analog_power, power_off) || !analog(analog_mode, mode_by_controller) ||
            !analog(analog_choice, choice_by_controller))
            return false;

        // By address; no other reason for the order is known.
        hw.wr32(reg_time_unit, time_unit_value);
        hw.wr32(reg_pauses, pauses_value);
        hw.wr32(reg_filter, filter_value);
        hw.wr32(reg_sensor_map, sensor_map_value);
        hw.wr32(reg_rule, rule_value);
        for (uint32_t n = 0; n < max_sensors; ++n)
            hw.wr32(reg_scale + 4 * n, scales[n]);

        // Checked before the start, because a result made with a wrong scale
        // would be marked as valid, and once more after it.
        if (!scales_stay(scales)) return false;
        const uint32_t wanted = (1u << sensors) - 1;
        hw.wr32(reg_measure, measure_one_at_a_time | wanted);
        if ((hw.rd32(reg_measure) & measure_sensors) != wanted) return fail("measuring does not start");
        return scales_stay(scales);
    }
};

} // namespace detail

// Sets up one controller. `gains` has `sensors` numbers, 1 to 4. With bad
// arguments no register is touched. After any failure no sensor is measured.
// There is no second attempt inside.
template <class Hardware>
Result start_measuring(Hardware &hardware, uint32_t sensors, const uint32_t *gains, uint32_t factory_count) {
    if (sensors == 0 || sensors > detail::max_sensors) return {false, 0, "bad number of sensors"};
    if (gains == nullptr) return {false, 0, "no gains"};
    for (uint32_t n = 0; n < sensors; ++n)
        if (gains[n] == 0) return {false, 0, "a gain is 0"};
    if (factory_count == 0) return {false, 0, "the factory's count is 0"};
    return detail::Starter<Hardware>(hardware).run(sensors, gains, factory_count);
}

} // namespace malum::mt6893_sensor_start
