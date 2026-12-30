// SPDX-License-Identifier: MIT
//
// Tests for mt6893_sensor_start.hpp on a model of the controller, the link and the
// analog part. The model ends the test on every access that the sheet does
// not allow. All gains and counts are invented.

#include "mt6893_sensor_start.hpp"
#include "mt6893_start_check.h"

using namespace malum::mt6893_sensor_start;

namespace {

constexpr uint64_t never = ~uint64_t{0};
constexpr uint64_t us = 1000;

struct Quirks {
    uint64_t command_time = 3 * us;
    int stuck_command = -1;     // this command does not end by itself
    int stuck_count = -1;       // nor this count
    bool stuck_traffic = false; // the link stays busy
    uint32_t traffic_bits = 0x481;
    bool no_number = false; // no answer to the question
    uint64_t number_delay = 0;
    uint64_t count_rise = 1 * us; // when bit 25 comes up
    uint64_t count_time = 60 * us;
    uint32_t answer_junk = 0;  // bits above 23
    int bad_scale = -1;        // this scale loses a bit
    int scale_lost_later = -1; // this one does so when measuring starts
    bool start_ignored = false;
    bool stop_ignored = false;
    bool clock_dead = false;
    long away_at_spin = -1;     // the thread is away for 50 ms there
    long away_after_stuck = -1; // the same, counted from the stuck thing
};

struct Model {
    Quirks q;
    Noise noise;
    uint64_t t = 0;
    long accesses = 0, spins = 0;
    uint32_t sensors = 0;

    // Controller.
    bool clock = false;
    uint32_t measure = 0, unit = 0, pauses = 0, interrupts = 0, filter = 0;
    uint32_t map = 0, rule = 0, scale[4] = {}, answer = 0;
    bool number = false;
    uint64_t number_at = never;
    uint64_t busy_until = 0, measure_since = 0;

    // Command register.
    uint32_t word = 0;
    bool running = false;
    bool ended_seen = false;
    uint64_t written_at = 0, ends_at = 0;
    int commands = 0;

    // Analog part.
    uint32_t analog[256] = {};
    bool was_reset = false, asked = false, answer_seen = false;
    int restart_step = 0; // 0xF5, 0xFC, 0xF5 make 3
    uint64_t steady_from = 0;
    bool counting = false, fall_seen = false;
    uint64_t count_from = 0, count_until = 0;
    uint32_t counted = 0;
    int counts = 0;

    // What the sensors really do.
    uint32_t true_count[4] = {2711, 2803, 2764, 2698};
    uint32_t beats[4] = {11900, 12310, 11650, 12045};

    // The one thing that never ends by itself.
    bool stuck = false;
    long spins_at_stuck = 0;
    uint64_t stuck_since = 0;

    void power_on_state() {
        for (auto &r : analog)
            r = 0xEE;
    }

    void nonsense() {
        measure = noise.next() | 5;
        unit = noise.next();
        pauses = noise.next();
        interrupts = noise.next();
        filter = noise.next();
        map = noise.next();
        rule = noise.next();
        for (auto &s : scale)
            s = noise.next();
        answer = noise.next();
        number = true;
        for (auto &r : analog)
            r = noise.next() & 0xFF;
        busy_until = never; // until it is told to stop
        word = noise.next();
        running = true; // an older command is under way
        ends_at = 45 * us;
    }

    static bool in_table(uint32_t reg, uint32_t value) {
        switch (reg) {
        case 0x03:
            return value == 0x00 || value == 0x02;
        case 0x04:
            return value == 0x20;
        case 0x05:
            return value == 0x00;
        case 0x06:
            return value == 0x78 || value == 0xB8;
        case 0x07:
            return value == 0xA6;
        case 0x08:
            return value == 0xF5 || value == 0xFC || value == 0xF1;
        case 0x09:
            return value == 0x8D;
        case 0x0A:
            return value == 0xC4;
        case 0x0C:
            return value == 0x7C;
        case 0x0D:
            return value <= 3 || value == 0x10;
        case 0x0E:
            return value == 0x00;
        default:
            return false;
        }
    }

    // Registers whose wrong value changes how fast a sensor swings.
    uint32_t disturbance() const {
        static constexpr uint8_t want[][2] = {{0x03, 0x00}, {0x04, 0x20}, {0x05, 0x00}, {0x07, 0xA6},
                                              {0x09, 0x8D}, {0x0A, 0xC4}, {0x0C, 0x7C}, {0x0E, 0x00}};
        uint32_t sum = 0;
        for (auto &w : want)
            if (analog[w[0]] != w[1]) sum += 90 + 11u * w[0];
        return sum;
    }

    void settle() {
        if (running && t >= ends_at) {
            running = false;
            if (commands > 0) take_effect();
        }
        if (counting && t >= count_until) {
            counting = false;
            analog[0] = counted;
        }
        if (number_at != never && t >= number_at) {
            number = true;
            number_at = never;
        }
    }

    void take_effect() {
        if (word == 0x8103FFFF) {
            for (auto &r : analog)
                r = 0xEE;
            was_reset = true;
            number = false;
            restart_step = 0;
            return;
        }
        if (word == 0x8502FC55) {
            asked = true;
            if (q.no_number) {
                begin_stuck();
            } else {
                number_at = ends_at + q.number_delay;
                if (t >= number_at) {
                    number = true;
                    number_at = never;
                }
            }
            return;
        }
        const uint32_t reg = word >> 8 & 0xFF, value = word & 0xFF;
        if (!(word & 1u << 16)) {
            answer = (analog[reg] & 0xFFFFFF) | q.answer_junk;
            return;
        }
        analog[reg] = value;
        if (reg == 0x08) {
            if (value == 0xF5 && restart_step == 2) {
                restart_step = 3;
                steady_from = ends_at + 20 * us;
            } else if (value == 0xF5) {
                restart_step = 1;
            } else if (value == 0xFC && restart_step == 1) {
                restart_step = 2;
            } else {
                restart_step = 0;
            }
        }
        if (reg == 0x03 && value == 0x02) {
            counting = true;
            fall_seen = false;
            restart_step = 0; // each count wants its own restart
            count_from = ends_at;
            counted = true_count[analog[0x0D] & 3];
            if (counts++ == q.stuck_count) {
                count_until = never;
                begin_stuck();
            } else {
                count_until = ends_at + q.count_time;
            }
        }
    }

    void begin_stuck() {
        stuck = true;
        spins_at_stuck = spins;
        stuck_since = t;
    }

    // The stuck thing ends while the thread is away.
    void release() {
        stuck = false;
        if (running && ends_at == never) ends_at = t;
        if (counting && count_until == never) count_until = t;
        if (q.no_number && asked) number_at = t;
        if (busy_until == never) busy_until = t;
        q.stuck_traffic = false;
    }

    void pass(uint64_t ns) {
        // In small steps, so that an end is noticed at its own time.
        t += ns;
        settle();
    }

    uint64_t now_us() { return t / us; }

    void spin_us(uint32_t n) {
        if (++spins > 2000000) wrong("waits without end");
        pass(n * us);
        const bool away = spins == q.away_at_spin ||
                          (stuck && q.away_after_stuck > 0 && spins - spins_at_stuck == q.away_after_stuck);
        if (away) {
            if (stuck && q.away_after_stuck > 0) {
                t += 20000 * us;
                release();
                settle();
                t += 30000 * us;
            } else {
                t += 50000 * us;
            }
            settle();
        }
    }

    void access(uint32_t offset) {
        if (++accesses > 5000000) wrong("reads without end");
        pass(100);
        if (offset != 0xE4 && !clock) wrong("a register was used while the clock stands");
    }

    uint32_t rd32(uint32_t offset) {
        access(offset);
        switch (offset) {
        case 0x00:
            return measure;
        case 0x04:
            return unit;
        case 0x08:
            return pauses;
        case 0x0C:
            return interrupts;
        case 0x38:
            return filter;
        case 0x3C:
            // Bits that the sheet does not name are nonsense all the time.
            return (t < busy_until || q.stuck_traffic ? q.traffic_bits : 0) | 0xFFFFF000;
        case 0x40:
            return map;
        case 0x48:
            return rule;
        case 0x4C:
            if (asked && !running && number) answer_seen = true;
            return (number ? 0x80u : 0) | 0x35;
        case 0x50: {
            const bool pending = running;
            if (commands > 0 && t < written_at + 5 * us) wrong("looked at a command before 5 us");
            if (!pending) ended_seen = true;
            const bool up = counting && t >= count_from + q.count_rise;
            if (!pending && !up && !counting && t >= count_from + 30 * us) fall_seen = true;
            return (word & ~(3u << 24)) | (pending ? 1u << 24 : 0) | (up ? 1u << 25 : 0);
        }
        case 0x54:
        case 0x58:
        case 0x5C:
        case 0x60:
            return scale[(offset - 0x54) / 4];
        case 0xB0:
            if (running || !ended_seen || (word & 1u << 16))
                wrong("the answer was read before the reading command was over");
            return answer;
        case 0xE4:
            return clock ? 1 : 0;
        default:
            wrong("read of a register that is not ours to read");
        }
    }

    void bits(uint32_t value, uint32_t allowed) {
        if (value & ~allowed) wrong("a bit was written that the sheet does not name");
        if (measure & 0xF) wrong("a setting was written while sensors are measured");
    }

    void wr32(uint32_t offset, uint32_t value) {
        access(offset);
        switch (offset) {
        case 0x00:
            if (value & ~0x20Fu) wrong("a bit was written that the sheet does not name");
            if (value & 0xF) check_start(value);
            if (q.stop_ignored && !(value & 0xF)) return;
            if (q.start_ignored && (value & 0xF)) value = 0x200;
            if ((measure & 0xF) && !(value & 0xF) && busy_until == never) busy_until = t + 40 * us;
            measure = value;
            measure_since = t;
            if ((value & 0xF) && q.scale_lost_later >= 0) scale[q.scale_lost_later] ^= 0x10;
            return;
        case 0x04:
            bits(value, 0x3FF0E3FF);
            unit = value;
            return;
        case 0x08:
            bits(value, 0x03FF03FF);
            pauses = value;
            return;
        case 0x0C:
            if (value) wrong("an interrupt was switched on");
            interrupts = 0;
            return;
        case 0x38:
            bits(value, 0xFFF);
            filter = value;
            return;
        case 0x40:
            bits(value, 0xFFFFFFFF);
            map = value;
            return;
        case 0x48:
            bits(value, 0xFFFFFFFF);
            rule = value;
            return;
        case 0x50:
            send(value);
            return;
        case 0x54:
        case 0x58:
        case 0x5C:
        case 0x60: {
            const int n = static_cast<int>((offset - 0x54) / 4);
            bits(value, 0x1FFFFF);
            scale[n] = n == q.bad_scale ? value ^ 0x400 : value;
            return;
        }
        case 0xE4:
            if (value != 1) wrong("a bit was written that the sheet does not name");
            clock = !q.clock_dead;
            return;
        default:
            wrong("write to a register that is not ours to write");
        }
    }

    void send(uint32_t value) {
        if (measure & 0xF) wrong("a command while sensors are measured");
        if (t < busy_until || q.stuck_traffic) wrong("a command on a busy link");
        if (running || !ended_seen) wrong("a command before the one before was over");
        if (counting) wrong("a command while a count runs");
        if (value == 0x8103FFFF) {
            answer_seen = asked = false;
        } else if (value == 0x8502FC55) {
            if (!was_reset) wrong("the number was asked for without a reset");
        } else if ((value & 0xFFFF0000) == 0x81030000) {
            const uint32_t reg = value >> 8 & 0xFF, data = value & 0xFF;
            if (!in_table(reg, data)) wrong("an analog register or value that the sheet lacks");
            if (!was_reset || !answer_seen) wrong("an analog value before reset and answer");
            if (reg == 0x03 && data == 0x02) check_count();
        } else if (value == 0x81020000) {
            if (!fall_seen) wrong("the count was read before bit 25 had fallen for sure");
        } else {
            wrong("a command that the sheet lacks");
        }
        word = value;
        running = true;
        ended_seen = false;
        written_at = t;
        ends_at = t + q.command_time;
        if (commands++ == q.stuck_command) {
            ends_at = never;
            begin_stuck();
        }
    }

    void check_count() {
        static constexpr uint8_t want[][2] = {{0x03, 0x00}, {0x04, 0x20}, {0x05, 0x00}, {0x06, 0x78},
                                              {0x07, 0xA6}, {0x08, 0xF5}, {0x09, 0x8D}, {0x0A, 0xC4},
                                              {0x0C, 0x7C}, {0x0E, 0x00}};
        for (auto &w : want)
            if (analog[w[0]] != w[1]) wrong("a count with a wrong analog register");
        if (analog[0x0D] >= sensors) wrong("a count for a sensor that is not there");
        if (restart_step != 3) wrong("a count without a restart of its own");
        if (t < steady_from) wrong("a count before the oscillator was steady");
    }

    void check_start(uint32_t value) {
        if ((value & 0xF) != (1u << sensors) - 1) wrong("measuring starts for the wrong sensors");
        if (!(value & 0x200)) wrong("the sensors are not read one at a time");
        if (running || !ended_seen || counting || t < busy_until)
            wrong("measuring starts while the link is in use");
        if (interrupts || (unit >> 13 & 0xF)) wrong("measuring starts with interrupts");
    }

    // What the layer above would see. Calculated from the registers alone.
    bool layer_above(uint32_t n, uint32_t &reading) {
        settle();
        if (!(measure >> n & 1) || !(measure & 0x200)) return false;
        const uint64_t unit_ns = uint64_t{unit & 0x3FF} * 256 * 1000 / 26;
        const uint64_t first =
            unit_ns * ((unit >> 20 & 0x3FF) + 4 * (pauses >> 16 & 0x3FF) + (n + 1) * (pauses & 0x3FF));
        if (t < measure_since + first) return false;

        // The analog side takes the controller's choice only with 0x10.
        uint32_t chosen = map >> (8 * n) & 0xFF;
        if (analog[0x0D] != 0x10) chosen = 0x10 | (analog[0x0D] & 3);
        uint32_t speed = (chosen & 0xFC) == 0x10 ? beats[chosen & 3] : 0;
        speed += disturbance();
        if (analog[0x06] != 0xB8) speed = speed * 2 / 3;
        if (analog[0x08] != 0xF1) speed -= speed / 50; // never switched off, so it is warm

        const uint32_t samples[4] = {speed - 300, speed, speed + 2, speed + 500};
        uint32_t value;
        switch (filter >> (3 * n) & 7) {
        case 2:
            value = (samples[1] + samples[2]) / 2;
            break;
        case 1:
            value = (samples[0] + samples[1]) / 2;
            break;
        default:
            value = samples[3];
            break;
        }
        const uint32_t shift = rule == 0x300 ? 14 : 13;
        reading = static_cast<uint32_t>(uint64_t{value} * scale[n] >> shift) & 0xFFFF;
        return true;
    }
};

const uint32_t invented_gains[4] = {34111, 35987, 33570, 36642};
constexpr uint32_t invented_factory = 2750;

enum class Start { fresh, measuring, nonsense };

void prepare(Model &m, uint32_t sensors, Start start) {
    m.sensors = sensors;
    m.power_on_state();
    if (start == Start::measuring) {
        m.clock = true;
        m.measure = 0x20F;
        m.unit = 0x00300030;
        m.pauses = 0x00050005;
        m.filter = 0x249;
        m.map = 0x10111213;
        m.rule = 0x200;
        for (auto &s : m.scale)
            s = 7000;
        m.number = true;
        m.busy_until = never;
    } else if (start == Start::nonsense) {
        m.nonsense();
    }
}

// `use_factory` has a bit for each sensor that must get the factory's count.
void expect_ready(Model &m, uint32_t sensors, uint32_t use_factory = 0,
                  const uint32_t *gains = invented_gains) {
    const Result r = start_measuring(m, sensors, gains, invented_factory);
    if (!r.ready) wrong(r.failure);
    check(r.failure && !*r.failure, "a text although it is ready");
    check(r.factory_counts == static_cast<uint32_t>(__builtin_popcount(use_factory)),
          "wrong number of factory counts");
    m.t += 4000 * us;
    for (uint32_t n = 0; n < 4; ++n) {
        uint32_t reading = 0;
        const bool there = m.layer_above(n, reading);
        check(there == (n < sensors), "a reading is missing, or one too many");
        if (n >= sensors) {
            check(m.scale[n] == 0, "an unused scale is not 0");
            continue;
        }
        const uint64_t count = use_factory >> n & 1 ? invented_factory : m.true_count[n];
        const uint64_t scale = count * gains[n] / 16384;
        check(reading == (m.beats[n] + 1) * scale / 16384, "a reading is wrong");
    }
}

uint64_t expect_failure(Model &m, uint32_t sensors, const uint32_t *gains = invented_gains) {
    const uint64_t from = m.t;
    const Result r = start_measuring(m, sensors, gains, invented_factory);
    check(!r.ready, "ready although something failed");
    check(r.failure && *r.failure, "no text for a failure");
    check((m.measure & 0xF) == 0 || m.q.stop_ignored || m.q.clock_dead,
          "sensors are still measured after a failure");
    check(m.t - from < 10000 * us, "a failure took too long");
    return m.t - from;
}

constexpr Start all_starts[] = {Start::fresh, Start::measuring, Start::nonsense};

void good_cases() {
    for (uint32_t sensors = 1; sensors <= 4; ++sensors)
        for (Start start : all_starts) {
            current_case = start == Start::fresh       ? "fresh"
                           : start == Start::measuring ? "was measuring"
                                                       : "nonsense";
            Model m;
            prepare(m, sensors, start);
            expect_ready(m, sensors);
            current_case = "a second call";
            expect_ready(m, sensors);
        }

    current_case = "nonsense, many times";
    for (uint32_t seed = 1; seed < 300; ++seed) {
        Model m;
        m.noise.state = seed * 7919;
        prepare(m, 1 + seed % 4, Start::nonsense);
        expect_ready(m, 1 + seed % 4);
    }

    current_case = "bit 25 comes late";
    for (uint64_t rise : {0, 5, 10, 25}) {
        Model m;
        m.q.count_rise = rise * us;
        prepare(m, 4, Start::fresh);
        expect_ready(m, 4);
    }

    current_case = "slow but in time";
    for (uint64_t time : {1, 5, 50, 190}) {
        Model m;
        m.q.command_time = time * us;
        m.q.number_delay = time * us;
        m.q.count_time = (35 + time) * us;
        prepare(m, 4, Start::fresh);
        expect_ready(m, 4);
    }

    current_case = "junk above the answer";
    Model m;
    m.q.answer_junk = 0xA5000000;
    prepare(m, 4, Start::fresh);
    expect_ready(m, 4);
}

void count_cases() {
    // 2750 is the factory's count: 7 % up is 2943, 7 % down is 2557, 6 % are
    // 2915 and 2594.
    static constexpr struct {
        uint32_t count;
        bool factory;
    } table[] = {{0, true}, {2943, true},  {2557, true},  {0xFFFFFF, true},
                 {1, true}, {2915, false}, {2595, false}, {2750, false}};
    current_case = "odd counts";
    for (auto &row : table)
        for (uint32_t odd = 0; odd < 4; ++odd) {
            Model m;
            m.true_count[odd] = row.count;
            prepare(m, 4, Start::nonsense);
            expect_ready(m, 4, row.factory ? 1u << odd : 0);
        }
    current_case = "all counts odd";
    Model m;
    for (auto &c : m.true_count)
        c = 0;
    prepare(m, 3, Start::fresh);
    expect_ready(m, 3, 7);

    current_case = "choose_count";
    static_assert(choose_count(2750, 2750) == 2750, "usable by the compiler");
    static constexpr struct {
        uint32_t measured, factory, chosen;
    } edges[] = {{1061, 1000, 1061},
                 {1062, 1000, 1000},
                 {1000, 1061, 1000},
                 {1000, 1062, 1062},
                 // 1061.5 is rounded down.
                 {2123, 2000, 2123},
                 {2124, 2000, 2000},
                 {2000, 2123, 2000},
                 {2000, 2124, 2124},
                 {0, 2750, 2750},
                 {2750, 0, 0},
                 {0, 0, 0},
                 // Times 1000 these do not fit into 32 bits.
                 {4294968, 1000, 1000},
                 {1000, 4294968, 4294968},
                 {16777215, 16000000, 16777215}};
    for (auto &e : edges)
        check(choose_count(e.measured, e.factory) == e.chosen, "a wrong choice");
    volatile uint32_t big = 0xFFFFFFFF, one = 1;
    check(choose_count(big, big) == big, "largest numbers");
    check(choose_count(big, one) == 1, "largest and smallest");
    check(choose_count(one, big) == big, "smallest and largest");
    check(choose_count(big - 5, big) == big - 5, "two large numbers");
}

void failing_cases() {
    // How many commands does a good run have?
    Model good;
    prepare(good, 4, Start::fresh);
    expect_ready(good, 4);
    const int commands = good.commands;
    check(commands > 20, "too few commands to be true");

    for (Start start : all_starts) {
        current_case = "no answer to the question";
        {
            Model m;
            m.q.no_number = true;
            prepare(m, 4, start);
            expect_failure(m, 4);
        }
        current_case = "a command never ends";
        for (int c = 0; c < commands; ++c) {
            Model m;
            m.q.stuck_command = c;
            prepare(m, 4, start);
            expect_failure(m, 4);
            check(m.commands == c + 1, "a command after one that did not end");
        }
        current_case = "a count never ends";
        for (int c = 0; c < 4; ++c) {
            Model m;
            m.q.stuck_count = c;
            prepare(m, 4, start);
            expect_failure(m, 4);
        }
        current_case = "the link is never idle";
        for (uint32_t bits : {0x001u, 0x080u, 0x400u, 0x481u}) {
            Model m;
            m.q.stuck_traffic = true;
            m.q.traffic_bits = bits;
            prepare(m, 4, start);
            expect_failure(m, 4);
            check(m.commands == 0, "a command on a busy link");
        }
        current_case = "a scale does not stay";
        for (int n = 0; n < 4; ++n)
            for (uint32_t sensors = 1; sensors <= 4; ++sensors) {
                Model m;
                m.q.bad_scale = n;
                prepare(m, sensors, start);
                expect_failure(m, sensors);
                check(m.measure_since == 0 || !(m.measure & 0xF), "measured");
                Model later;
                later.q.scale_lost_later = n;
                prepare(later, sensors, start);
                expect_failure(later, sensors);
            }
        current_case = "measuring does not start";
        {
            Model m;
            m.q.start_ignored = true;
            prepare(m, 4, start);
            expect_failure(m, 4);
        }
        current_case = "the clock does not run";
        if (start == Start::fresh) {
            Model m;
            m.q.clock_dead = true;
            prepare(m, 4, start);
            expect_failure(m, 4);
        }
    }
    current_case = "measuring does not stop";
    {
        Model m;
        m.q.stop_ignored = true;
        prepare(m, 4, Start::measuring);
        m.busy_until = 0; // the link itself looks free
        expect_failure(m, 4);
        check(m.commands == 0, "a command while sensors are measured");
    }

    // No sensor may ever start with a scale that is known to be wrong.
    current_case = "a bad scale never measures";
    {
        struct Watching : Model {
            void wr32(uint32_t offset, uint32_t value) {
                if (offset == 0 && (value & 0xF)) wrong("measuring was started with a bad scale");
                Model::wr32(offset, value);
            }
        } m;
        m.q.bad_scale = 1;
        prepare(m, 4, Start::fresh);
        check(!start_measuring(m, 4, invented_gains, invented_factory).ready, "ready");
    }

    current_case = "a scale out of range";
    for (uint32_t gain : {1u, 5u, 12800000u, 0xFFFFFFFFu})
        for (uint32_t n = 0; n < 4; ++n) {
            uint32_t gains[4] = {35000, 35000, 35000, 35000};
            gains[n] = gain;
            Model m;
            prepare(m, 4, Start::measuring);
            expect_failure(m, 4, gains);
        }
    current_case = "a large scale that fits";
    {
        // 2750 * 12000000 / 2^14 needs all 21 bits.
        const uint32_t gains[1] = {12000000};
        Model m;
        m.true_count[0] = 2750;
        m.beats[0] = 200;
        prepare(m, 1, Start::fresh);
        expect_ready(m, 1, 0, gains);
    }
}

// Something hangs until the thread is away for 50 ms. Whatever wait it is in,
// the very last one included, it has to look again before it gives up.
void away_from(void (*choose)(Quirks &, int), int which) {
    Model lost;
    choose(lost.q, which);
    prepare(lost, 2, Start::fresh);
    if (lost.q.stuck_traffic) lost.begin_stuck();
    expect_failure(lost, 2);
    const long waits = lost.spins - lost.spins_at_stuck;
    check(waits > 1, "gave up without waiting");
    const uint64_t waited = lost.t - lost.stuck_since;
    check(waited >= 200 * us, "gave up before the limit");
    check(waited <= 500 * us, "gave up long after the limit");
    for (long n = 1; n <= waits; ++n) {
        Model m;
        choose(m.q, which);
        m.q.away_after_stuck = n;
        prepare(m, 2, Start::fresh);
        if (m.q.stuck_traffic) m.begin_stuck();
        expect_ready(m, 2);
    }
}

void away_cases() {
    current_case = "away at any wait";
    Model good;
    prepare(good, 4, Start::fresh);
    expect_ready(good, 4);
    for (long n = 1; n <= good.spins; ++n) {
        Model m;
        m.q.away_at_spin = n;
        prepare(m, 4, n % 2 ? Start::fresh : Start::measuring);
        expect_ready(m, 4);
    }

    current_case = "away while a command hangs";
    Model two;
    prepare(two, 2, Start::fresh);
    expect_ready(two, 2);
    for (int c = 0; c < two.commands; ++c)
        away_from([](Quirks &q, int n) { q.stuck_command = n; }, c);
    current_case = "away while a count hangs";
    for (int c = 0; c < 2; ++c)
        away_from([](Quirks &q, int n) { q.stuck_count = n; }, c);
    current_case = "away while the link is busy";
    away_from([](Quirks &q, int) { q.stuck_traffic = true; }, 0);
    current_case = "away while the number is missing";
    away_from([](Quirks &q, int) { q.no_number = true; }, 0);
}

void bad_arguments() {
    current_case = "bad arguments";
    auto refused = [](uint32_t sensors, const uint32_t *gains, uint32_t factory) {
        Model m;
        const Result r = start_measuring(m, sensors, gains, factory);
        check(!r.ready && r.failure && *r.failure, "bad arguments were taken");
        check(m.accesses == 0 && m.spins == 0, "an access in spite of bad arguments");
    };
    refused(0, invented_gains, invented_factory);
    const uint32_t many[8] = {35000, 35000, 35000, 35000, 35000, 35000, 35000, 35000};
    for (uint32_t sensors = 5; sensors <= 8; ++sensors)
        refused(sensors, many, invented_factory);
    refused(4, invented_gains, 0);
    refused(4, nullptr, invented_factory);
    for (uint32_t n = 0; n < 4; ++n) {
        uint32_t gains[4] = {35000, 35000, 35000, 35000};
        gains[n] = 0;
        refused(4, gains, invented_factory);
    }
}

} // namespace

int main() {
    good_cases();
    count_cases();
    failing_cases();
    away_cases();
    bad_arguments();
    printf("heat: all right, %ld checks\n", checks_done);
}
