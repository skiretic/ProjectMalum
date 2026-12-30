// SPDX-License-Identifier: MIT
//
// Tests for mt6893_heat_stop.hpp. The model compares after every write and
// whenever time passes, so every state between two writes counts. A reset, or
// an interrupt to the firmware, ends the test where none is expected.
// All numbers of the chip and all scales are invented.

#include "mt6893_heat_stop.hpp"
#include "mt6893_start_check.h"

using namespace malum::mt6893_heat_stop;

namespace {

constexpr uint64_t ms = 1000000;
constexpr uint32_t heat = 1u << 18;
constexpr uint32_t top = 1u << 31;
constexpr uint32_t shield = 0x3FFF;
constexpr uint32_t invented_g = 50;

// Exact and apart from the code: the largest whole number not above
// (g * 500 + 252500 - t) * 16384 / 252500.
uint32_t exact_reading(uint32_t g, int64_t t) {
    const int64_t wanted = (int64_t{g} * 500 + 252500 - t) * 16384;
    if (wanted < 0) return 0;
    int64_t low = 0, high = 1 << 20;
    while (high - low > 1) {
        const int64_t middle = (low + high) / 2;
        (middle * 252500 <= wanted ? low : high) = middle;
    }
    return static_cast<uint32_t>(low);
}

struct Quirks {
    // From write number `lose_from` on, `lose_count` writes have no effect.
    long lose_from = -1, lose_count = 0;
    // These bits of one register never change. 0x130 and 0x134 stand for the
    // reset unit's 0x30 and 0x34.
    uint32_t stuck_at = 0xFFFF, stuck_bits = 0;
    // When the shield falls, this register changes by these bits.
    uint32_t spoil_at = 0xFFFF, spoil_bits = 0;
    bool never_answers = false;
    bool always_answers = false;
    bool wrong_way = false; // answers when it is cooler
    bool answers_without_enable = false;
    uint64_t answer_time = 0;
    uint32_t bad_reading_from = 0, bad_reading_count = 0; // counted from 1
    uint32_t bad_reading = 0;
    bool frozen = false;
    uint32_t vanish = 0; // after this reading something is off
    int vanish_kind = 0;
    bool short_sleeps = false; // half of what was asked for
    bool clock_dead = false, time_stands = false;
};

struct Model {
    Quirks q;
    uint64_t t = 0;
    uint32_t g = invented_g;
    uint32_t sensors = 4;

    bool clock = true;
    uint32_t measure = 0x20F;
    uint32_t enable = 0x00000A5A; // somebody else's, as on the device
    uint32_t stages = 0x00000033; // old signs of other stages
    bool old_sign = false;        // an old bit 31 that means nothing
    bool sign = false;            // stage 3, for real
    uint32_t scale[4] = {5800, 6100, 5950, 6233};
    uint32_t compare = 0, stage1 = 0, stage2 = 0, stage3 = 0;
    // Both have a bit of ours and those of others.
    uint32_t request = 0x000400A5, interrupt = 0x0000005A;
    uint32_t request_others = 0, interrupt_others = 0;

    int64_t temperature[4] = {60000, 52000, 48000, 57000};

    bool may_reset = false, expect_none = true;
    int resets = 0;
    long writes = 0, accesses = 0;
    uint32_t reads_of_sensor = 0;
    uint64_t last_reading = 0;
    bool any_threshold = false;

    // What was made sure of since the last change.
    uint64_t set_at = 0, hot_since = 0;
    bool hot = false;
    bool compare_read = false, threshold_read = false, unit_read = false;
    bool sign_cleared = false, sign_read_late = false, enable_read = false;

    void start() {
        request_others = request & 0x00FBFFFF;
        interrupt_others = interrupt & 0x00FBFFFF;
        evaluate();
    }

    uint32_t slot(uint32_t n) const {
        if (n >= sensors || !(measure >> n & 1)) return 0;
        const uint32_t wiggle = q.frozen ? 0 : reads_of_sensor & 1;
        return exact_reading(g, temperature[n]) + wiggle;
    }

    bool listens() const { return request & heat; }

    // Is it too hot by any way to understand the choice?
    bool too_hot() const {
        if (!clock || stage3 == 0) return false;
        const uint32_t off = compare & 0xFFFF, kind = compare >> 16 & 3;
        uint32_t low = 0xFFFFFFFF, high = 0, sum = 0;
        for (uint32_t n = 0; n < 4; ++n) {
            const uint32_t v = slot(n);
            low = v < low ? v : low;
            high = v > high ? v : high;
            sum += v;
        }
        switch (kind) {
        case 0:
            return sum / 4 + off < stage3;
        case 2: {
            const uint32_t v = slot(compare >> 18 & 3) + off;
            if (q.wrong_way && off == 0) return v > stage3;
            return v < stage3;
        }
        default:
            return low + off < stage3 || high + off < stage3;
        }
    }

    void evaluate() {
        bool now_hot = too_hot();
        if (q.always_answers && stage3 && !(compare & 0xFFFF)) now_hot = true;
        if (now_hot && !hot) hot_since = t;
        hot = now_hot;
        if (hot && !q.never_answers && t >= hot_since + q.answer_time) sign = true;
        if (sign && listens()) {
            if (!may_reset) wrong("a false alarm: the chip was reset");
            if (interrupt & heat) wrong("an interrupt to the firmware in place of the reset");
            ++resets;
            // The chip starts anew.
            compare = stage1 = stage2 = stage3 = 0;
            sign = hot = false;
        }
    }

    void access(uint32_t offset) {
        if (++accesses > 1000000) wrong("accesses without end");
        t += 100;
        if (offset != 0xE4 && !clock) wrong("a register was used while the clock stands");
        evaluate();
    }

    uint32_t rd32(uint32_t offset) {
        access(offset);
        switch (offset) {
        case 0x00:
            return measure;
        case 0x0C:
            enable_read = true;
            return enable;
        case 0x10: {
            const bool shown = sign && ((enable & top) || q.answers_without_enable);
            if (sign_cleared && !shown && !old_sign && t >= set_at + 2 * ms) sign_read_late = true;
            return stages | (shown || old_sign ? top : 0);
        }
        case 0x54:
        case 0x58:
        case 0x5C:
        case 0x60:
            return scale[(offset - 0x54) / 4];
        case 0x90:
        case 0x94:
        case 0x98:
        case 0x9C:
            return reading((offset - 0x90) / 4);
        case 0xC0:
            compare_read = true;
            return compare;
        case 0xC4:
            return stage1;
        case 0xC8:
            return stage2;
        case 0xCC:
            threshold_read = true;
            return stage3;
        case 0xE4:
            return clock ? 1 : 0;
        default:
            wrong("read of a register that the sheet lacks");
        }
    }

    uint32_t reading(uint32_t n) {
        if (compare & 0xFFFF) wrong("a temperature was read while the shield is up");
        if (reads_of_sensor && t < last_reading + 50 * ms) wrong("readings less than 50 ms apart");
        last_reading = t;
        ++reads_of_sensor;
        if (q.vanish && reads_of_sensor == q.vanish) {
            if (q.vanish_kind == 0)
                scale[n] += 1;
            else if (q.vanish_kind == 1)
                scale[n] = 0;
        }
        const uint32_t value = slot(n);
        const uint32_t result = value ? value | 1u << 16 : 0;
        if (reads_of_sensor >= q.bad_reading_from &&
            reads_of_sensor < q.bad_reading_from + q.bad_reading_count)
            return q.bad_reading;
        if (q.vanish && reads_of_sensor == q.vanish && q.vanish_kind == 2) measure &= ~(1u << n);
        return result;
    }

    bool lost() {
        const long n = writes++;
        return q.lose_from >= 0 && n >= q.lose_from && n < q.lose_from + q.lose_count;
    }

    void put(uint32_t offset, uint32_t &reg, uint32_t value) {
        const uint32_t keep = offset == q.stuck_at ? q.stuck_bits : 0;
        reg = (reg & keep) | (value & ~keep);
    }

    void wr32(uint32_t offset, uint32_t value) {
        access(offset);
        if (offset == 0xE4) {
            if (value != 1) wrong("the clock was not switched on");
            if (!lost() && !q.clock_dead) clock = true;
            evaluate();
            return;
        }
        switch (offset) {
        case 0x0C:
        case 0x10:
        case 0xC0:
        case 0xC4:
        case 0xC8:
        case 0xCC:
            break;
        default:
            wrong("write to a register that is not ours to write");
        }
        const bool gone = lost();
        switch (offset) {
        case 0x0C:
            if ((value ^ enable) & ~top) wrong("somebody else's interrupt was changed");
            if ((value & top) && listens()) wrong("the interrupt was switched on outside of a rehearsal");
            enable_read = false;
            if (!gone) put(offset, enable, value);
            break;
        case 0x10:
            if (value != top) wrong("a sign that is not ours was cleared");
            sign_read_late = false;
            if (!gone && q.stuck_at != 0x10) sign = old_sign = false;
            // A lost write does no harm if there was nothing to clear.
            sign_cleared = !sign && !old_sign;
            break;
        case 0xC0:
            write_compare(value, gone);
            break;
        case 0xC4:
        case 0xC8:
            if (value) wrong("a threshold for stage 1 or 2");
            if (!gone) put(offset, offset == 0xC4 ? stage1 : stage2, 0);
            break;
        case 0xCC:
            check_threshold(value);
            set_at = t;
            threshold_read = sign_read_late = false;
            if (!gone) put(offset, stage3, value);
            break;
        }
        evaluate();
    }

    void check_threshold(uint32_t value) {
        // Losing writes on purpose also loses the shield; the header can only
        // find that out by reading, which it has to do before a threshold.
        if ((compare & 0xFFFF) != shield && value) wrong("a threshold was set without the shield");
        if ((compare & 0xFFFF) != shield && !value && q.lose_from < 0 && q.stuck_at != 0xC0)
            wrong("the threshold was changed without the shield");
        if (!value) return;
        any_threshold = true;
        if ((compare >> 16 & 3) != 2 && q.lose_from < 0 && q.stuck_at != 0xC0)
            wrong("a threshold before the choice of a sensor");
        if (listens() || !(enable & top)) {
            const uint32_t low = exact_reading(g, 119000), high = exact_reading(g, 115000);
            if (value < low || value > high) wrong("a threshold outside of 115 to 119 degrees");
        }
    }

    void write_compare(uint32_t value, bool gone) {
        const uint32_t off = value & 0xFFFF, old = compare & 0xFFFF;
        if (off != 0 && off != shield) wrong("an offset that is neither shield nor 0");
        // With lost writes the shield may come only together with the choice,
        // or not at all in front of a unit that is deaf.
        const bool together = q.lose_from >= 0 && (off == shield || !listens());
        if (stage3 && old != shield && (value ^ compare) >> 16 && !together)
            wrong("the choice was changed without the shield");
        if (off == 0 && stage3) {
            const bool rehearsal = !listens();
            if (value >> 16 != 0 || !rehearsal) {
                if ((value >> 16 & 3) != 2) wrong("compares more than one sensor");
                if ((value >> 18 & 3) >= sensors || !(measure >> (value >> 18 & 3) & 1))
                    wrong("compares a sensor that is not there");
                if (!compare_read || !threshold_read)
                    wrong("the shield fell before choice and threshold were read back");
                if (t < set_at + 2 * ms) wrong("the shield fell less than 2 ms after the change");
                if (!sign_cleared || !sign_read_late) wrong("the shield fell without a look at stage 3");
                if (!rehearsal) {
                    if (interrupt & heat) wrong("the shield fell while the unit sends an interrupt");
                    if (!unit_read) wrong("the shield fell before the reset unit was read back");
                    if ((enable & top) || !enable_read) wrong("the shield fell while the interrupt is on");
                }
            }
        }
        if ((value ^ compare) >> 16) set_at = t;
        compare_read = false;
        sign_read_late = sign_read_late && !((value ^ compare) >> 16);
        if (gone) return;
        put(0xC0, compare, value);
        if (off == 0 && old == shield && stage3) spoil();
    }

    void spoil() {
        switch (q.spoil_at) {
        case 0xC0:
            compare ^= q.spoil_bits;
            break;
        case 0xCC:
            stage3 ^= q.spoil_bits;
            break;
        case 0x130:
            request ^= q.spoil_bits;
            break;
        case 0x134:
            interrupt ^= q.spoil_bits;
            break;
        default:
            break;
        }
    }

    uint32_t reset_rd(uint32_t offset) {
        t += 100;
        evaluate();
        unit_read = true;
        // What stands in the place of the key when read is not known.
        if (offset == 0x30) return request | 0x5A000000;
        if (offset == 0x34) return interrupt | 0xA5000000;
        wrong("read of a register of the reset unit that the sheet lacks");
    }

    void reset_wr(uint32_t offset, uint32_t value) {
        t += 100;
        if (offset != 0x30 && offset != 0x34) wrong("write to a register of the reset unit that is not ours");
        if (value >> 24 != (offset == 0x30 ? 0x33u : 0x44u)) wrong("a wrong key for the reset unit");
        if ((value & 0x00FBFFFF) != (offset == 0x30 ? request_others : interrupt_others))
            wrong("somebody else's bit in the reset unit was changed");
        unit_read = false;
        if (lost()) return;
        put(offset + 0x100, offset == 0x30 ? request : interrupt, value & 0x00FFFFFF);
        evaluate();
    }

    uint64_t now_us() { return q.time_stands ? 77 : t / 1000; }

    void sleep_ms(uint32_t n) {
        for (uint32_t half = 0; half < (q.short_sleeps ? 1u : 2u) * n; ++half) {
            t += ms / 2;
            evaluate();
        }
        t += 7000;
    }

    bool all_zero() const { return !compare && !stage1 && !stage2 && !stage3 && !(enable & top); }
};

bool text_is(const char *a, const char *b) {
    while (*a && *a == *b)
        ++a, ++b;
    return *a == *b;
}

void expect_armed(Model &m, uint32_t sensor, int32_t limit = 117000) {
    const Result r = arm(m, sensor, m.g, limit, true);
    if (!r.good) wrong(r.failure);
    check(!*r.failure && r.looked && r.clean, "a strange result");
    check(m.compare == (2u << 16 | sensor << 18), "the wrong comparison");
    check(m.stage3 == exact_reading(m.g, limit), "the wrong threshold");
    check((m.request & heat) && !(m.interrupt & heat), "the reset unit does not listen");
    check(still_armed(m, sensor, threshold_for(m.g, limit)), "not armed any more");
}

// Nothing was written, or all was taken back.
void expect_refused(Model &m, const Result &r, bool no_write) {
    check(!r.good && r.failure && *r.failure, "good although something is wrong");
    check(r.clean, "not clean");
    check(m.all_zero(), "something was left set");
    if (no_write) check(m.writes == 0, "a write although a check failed");
}

void sweep(Model &m, uint32_t sensor, int64_t to) {
    m.may_reset = true;
    m.temperature[sensor] = to;
    m.sleep_ms(100);
    m.may_reset = false;
}

void working() {
    for (int32_t limit : {115000, 117000, 119000})
        for (uint32_t g : {1u, 17u, 50u, 61u})
            for (uint32_t sensors = 2; sensors <= 4; ++sensors)
                for (uint32_t sensor = 0; sensor < sensors; ++sensor)
                    for (uint32_t unit = 0; unit < 4; ++unit) {
                        current_case = "armed, then too hot";
                        Model m;
                        m.g = g;
                        m.sensors = sensors;
                        m.measure = 0x200 | ((1u << sensors) - 1);
                        m.temperature[sensor] = 60000;
                        m.request = 0x00B2A5C3 & ~heat;
                        m.interrupt = 0x00F1395C & ~heat;
                        m.request |= unit & 1 ? heat : 0;
                        m.interrupt |= unit & 2 ? heat : 0;
                        const uint32_t request = m.request, interrupt = m.interrupt;
                        m.start();
                        expect_armed(m, sensor, limit);
                        // The others may do what they like.
                        for (uint32_t n = 0; n < sensors; ++n)
                            if (n != sensor) sweep(m, n, 130000);
                        sweep(m, sensor, limit - 500);
                        check(m.resets == 0, "a reset below the limit");
                        check(((m.request ^ request) & ~heat) == 0 &&
                                  ((m.interrupt ^ interrupt) & ~heat) == 0,
                              "somebody else's bit in the reset unit was changed");
                        Model cool = m;
                        sweep(m, sensor, limit + 1000);
                        check(m.resets == 1, "no reset above the limit");

                        current_case = "armed, then disarmed";
                        const ResetUnit found{request | 0x5A000000, interrupt | 0xA5000000};
                        check(disarm(cool, &found), "disarm failed");
                        check(cool.all_zero(), "something was left set");
                        check(cool.request == request && cool.interrupt == interrupt,
                              "the reset unit is not as found");
                        sweep(cool, sensor, 130000);
                        check(cool.resets == 0, "a reset after disarm");
                    }

    current_case = "found in the result";
    Model m;
    m.interrupt |= heat;
    m.start();
    const Result r = arm(m, 1, m.g, 117000, true);
    check(r.good && (r.found.interrupt & heat) && (r.found.request & heat),
          "the result does not hold what was found");

    current_case = "several controllers";
    // The second one shares the reset unit with the first.
    Model second;
    second.request = m.request;
    second.interrupt = m.interrupt;
    second.start();
    const long before = second.writes;
    expect_armed(second, 0);
    check(second.writes > before && second.request == m.request, "changed the unit again");
    check(disarm(second, nullptr) && second.all_zero(), "disarm failed");
    check(second.request == m.request && second.interrupt == m.interrupt,
          "the reset unit was changed although nothing was given back");

    current_case = "old signs and interrupts that mean nothing";
    for (uint32_t old = 0; old < 16; ++old) {
        Model o;
        o.old_sign = old & 1;
        o.enable = old & 2 ? 0x80000A5A : 0x7FFFFFFF;
        o.stages = old & 4 ? 0x7FFFFFFF : 0;
        if (old & 8) o.request &= ~heat;
        const uint32_t others = o.enable & ~top, stages = o.stages;
        o.start();
        expect_armed(o, 2);
        check((o.enable & ~top) == others && o.stages == stages, "others' bits changed");
        Model p;
        p.old_sign = old & 1;
        p.enable = others | (old & 2 ? top : 0);
        p.stages = stages;
        p.start();
        const Result good = rehearse(p, 2, p.g);
        if (!good.good) wrong(good.failure);
        check(p.all_zero() && (p.enable & ~top) == others, "others' bits changed");
    }

    current_case = "short sleeps";
    Model s;
    s.q.short_sleeps = true;
    s.start();
    expect_armed(s, 3);
}

void still_armed_cases() {
    current_case = "still_armed";
    Model good;
    good.start();
    expect_armed(good, 1);
    const uint32_t threshold = threshold_for(good.g, 117000);
    const long writes = good.writes;
    auto broken = [&](void (*change)(Model &)) {
        Model m = good;
        change(m);
        check(!still_armed(m, 1, threshold), "still armed although something changed");
        check(m.writes == writes, "still_armed writes");
    };
    broken([](Model &m) { m.stage3 = 0; });
    broken([](Model &m) { m.stage3 -= 1; });
    broken([](Model &m) { m.compare |= shield; });
    broken([](Model &m) { m.compare ^= 1u << 18; });
    broken([](Model &m) {
        m.compare = 0;
        m.stage3 = 0;
    });
    broken([](Model &m) { m.request &= ~heat; });
    broken([](Model &m) { m.interrupt |= heat; });
    broken([](Model &m) { m.clock = false; });
    // Would fire at once; the model is kept quiet to see the answer.
    broken([](Model &m) {
        m.q.never_answers = true;
        m.measure &= ~2u;
    });
    {
        Model m = good;
        m.stage3 = 0;
        check(!still_armed(m, 1, 0), "armed with a threshold of 0");
    }
    check(!still_armed(good, 0, threshold), "the wrong sensor is armed");
    check(!still_armed(good, 4, threshold), "a sensor that does not exist is armed");
    check(!still_armed(good, 1, 0), "armed without a threshold");
    check(still_armed(good, 1, threshold), "not armed any more");
}

using Change = void (*)(Model &);

void refusals() {
    struct Row {
        const char *name;
        Change change;
    };
    static constexpr Row rows[] = {
        {"clock stands", [](Model &m) { m.clock = false; }},
        {"not measured", [](Model &m) { m.measure = 0x20D; }},
        {"scale 0", [](Model &m) { m.scale[1] = 0; }},
        {"scale too small", [](Model &m) { m.scale[1] = 3299; }},
        {"scale too large", [](Model &m) { m.scale[1] = 9201; }},
        {"frozen", [](Model &m) { m.q.frozen = true; }},
        {"too hot already", [](Model &m) { m.temperature[1] = 90100; }},
        {"too cold to be true", [](Model &m) { m.temperature[1] = -200; }},
        {"far too cold", [](Model &m) { m.temperature[1] = -40000; }},
        {"threshold there",
         [](Model &m) {
             m.stage3 = 9000;
             m.compare = 2u << 16;
         }},
        {"stage 1 there", [](Model &m) { m.stage1 = 1; }},
        {"stage 2 there", [](Model &m) { m.stage2 = 1; }},
        {"choice there", [](Model &m) { m.compare = 1u << 16; }},
        {"shield there", [](Model &m) { m.compare = shield; }},
        {"scale changes meanwhile",
         [](Model &m) {
             m.q.vanish = 15;
             m.q.vanish_kind = 0;
         }},
        {"scale goes meanwhile",
         [](Model &m) {
             m.q.vanish = 15;
             m.q.vanish_kind = 1;
         }},
        {"measuring ends with the last reading",
         [](Model &m) {
             m.q.vanish = 20;
             m.q.vanish_kind = 2;
         }},
        {"time stands", [](Model &m) { m.q.time_stands = true; }},
    };
    for (auto &row : rows)
        for (int rehearsal = 0; rehearsal < 2; ++rehearsal) {
            current_case = row.name;
            Model m;
            row.change(m);
            m.start();
            const Result r = rehearsal ? rehearse(m, 1, m.g) : arm(m, 1, m.g, 117000, true);
            check(!r.good && *r.failure && r.clean, "good although a condition is broken");
            check(m.writes == 0, "a write although a condition is broken");
        }

    current_case = "one bad reading";
    for (uint32_t at = 1; at <= 20; ++at)
        for (uint32_t bad :
             {0u, 1u << 16, 0x00003800u, 1u << 16 | 0x0100, 1u << 16 | 0xFFFF,
              // 11 degrees away from 60, and still below 90
              1u << 16 | exact_reading(invented_g, 71000), 1u << 16 | exact_reading(invented_g, 49000)}) {
            Model m;
            m.temperature[1] = 60000;
            m.q.bad_reading_from = at;
            m.q.bad_reading_count = 1;
            m.q.bad_reading = bad;
            m.start();
            expect_refused(m, arm(m, 1, m.g, 117000, true), true);
        }
    current_case = "on the edge, but good";
    for (int64_t t : {100, 89900}) {
        Model m;
        m.temperature[1] = t;
        m.start();
        expect_armed(m, 1);
    }
    for (uint32_t scale : {3300u, 9200u}) {
        Model m;
        m.scale[1] = scale;
        m.start();
        expect_armed(m, 1);
    }
    {
        // Nine degrees between neighbors are allowed.
        Model m;
        m.temperature[1] = 60000;
        m.q.bad_reading_from = 7;
        m.q.bad_reading_count = 1;
        m.q.bad_reading = 1u << 16 | exact_reading(m.g, 69000);
        m.start();
        expect_armed(m, 1);
    }

    current_case = "bad arguments";
    auto refused = [](uint32_t sensor, uint32_t g, int32_t limit, bool agreed) {
        Model m;
        m.start();
        const Result r = arm(m, sensor, g, limit, agreed);
        check(!r.good && *r.failure && r.clean, "bad arguments were taken");
        check(m.accesses == 0 && m.writes == 0, "an access in spite of bad arguments");
    };
    refused(4, 50, 117000, true);
    refused(0xFFFFFFFF, 50, 117000, true);
    refused(1, 0, 117000, true);
    refused(1, 62, 117000, true);
    refused(1, 50, 110000, true);
    refused(1, 50, 114999, true);
    refused(1, 50, 119001, true);
    refused(1, 50, 117, true);
    refused(1, 50, -117000, true);
    refused(1, 50, 117000, false);
    for (uint32_t bad : {0u, 1u}) {
        Model m;
        m.start();
        const Result r = bad ? rehearse(m, 1, 62) : rehearse(m, 4, 50);
        check(!r.good && *r.failure && m.accesses == 0, "bad arguments were taken");
    }
}

void faults_while_arming() {
    struct Row {
        uint32_t at, bits;
        const char *text;
    };
    static constexpr Row stuck[] = {
        {0xCC, 0xFFFF, "the threshold does not stay"},
        {0xCC, 0x0080, "the threshold does not stay"},
        {0xC0, 2u << 16, "the choice of the sensor does not stay"},
        {0xC0, 1u << 18, "the choice of the sensor does not stay"},
        {0xC0, 0x1000, "the shield does not stay up"},
        {0xC0, 0x3FFF, "the shield does not stay up"},
        {0x130, heat, "the reset unit does not stay as it was set"},
        {0x134, heat, "the reset unit does not stay as it was set"},
        {0x0C, top, "the interrupt does not stay as it was set"},
    };
    for (auto &row : stuck) {
        current_case = "something does not stay";
        Model m;
        m.request &= ~heat;
        m.interrupt |= heat;
        m.enable |= top;
        m.q.stuck_at = row.at;
        m.q.stuck_bits = row.bits;
        const uint32_t request = m.request, interrupt = m.interrupt;
        m.start();
        const Result r = arm(m, 1, m.g, 117000, true);
        check(!r.good && r.clean, "good, or not clean");
        check(text_is(r.failure, row.text), "the wrong reason");
        check(!m.compare && !m.stage3, "something was left set");
        check(m.request == request && m.interrupt == interrupt, "the unit is not as found");
    }

    current_case = "an old sign that can not be cleared";
    for (bool listened : {true, false}) {
        Model m;
        m.old_sign = true;
        m.q.stuck_at = 0x10;
        if (!listened) m.request &= ~heat;
        const uint32_t request = m.request;
        m.start();
        // Not armed, because no change could be seen. But the sign alone
        // proves nothing, so all is clean.
        expect_refused(m, arm(m, 1, m.g, 117000, true), false);
        check(m.request == request, "the unit is not as found");
        const ResetUnit found{m.request, m.interrupt};
        check(disarm(m, &found) && disarm(m, nullptr), "disarm failed for an old sign");
    }

    current_case = "something changes when the shield falls";
    static constexpr Row spoiled[] = {{0xCC, 0x3FFF, ""}, {0xCC, 0x0004, ""}, {0xC0, 1u << 18, ""},
                                      {0xC0, 0x0010, ""}, {0x130, heat, ""},  {0x134, heat, ""}};
    for (auto &row : spoiled) {
        Model m;
        if (row.bits == 0x3FFF)
            m.q.spoil_bits = exact_reading(m.g, 117000); // the threshold is gone
        else
            m.q.spoil_bits = row.bits;
        m.q.spoil_at = row.at;
        const uint32_t request = m.request, interrupt = m.interrupt;
        m.start();
        expect_refused(m, arm(m, 1, m.g, 117000, true), false);
        check(m.request == request && m.interrupt == interrupt, "the unit is not as found");
    }
}

// Every single write is lost once, and from each one on all are lost. No
// order of such faults may reset the chip or leave it half armed.
void lost_writes() {
    for (int rehearsal = 0; rehearsal < 2; ++rehearsal)
        for (uint32_t unit = 0; unit < 4; ++unit)
            for (long count : {1L, 2L, 3L, 1000000L})
                for (long from = 0;; ++from) {
                    current_case = rehearsal ? "lost writes while rehearsing" : "lost writes while arming";
                    Model m;
                    m.request = (m.request & ~heat) | (unit & 1 ? heat : 0);
                    m.interrupt = (m.interrupt & ~heat) | (unit & 2 ? heat : 0);
                    m.enable |= top;
                    m.old_sign = true;
                    m.q.lose_from = from;
                    m.q.lose_count = count;
                    const uint32_t request = m.request, interrupt = m.interrupt;
                    m.start();
                    const Result r = rehearsal ? rehearse(m, 1, m.g) : arm(m, 1, m.g, 117000, true);
                    if (m.writes <= from) {
                        check(r.good, "not good although no write was lost");
                        break;
                    }
                    if (r.good && !rehearsal) {
                        check(still_armed(m, 1, threshold_for(m.g, 117000)), "good but not armed");
                        check(!(m.enable & top), "armed with the interrupt on");
                    } else if (r.clean) {
                        check(!m.compare && !m.stage3, "clean but something is left");
                        check(m.request == request && m.interrupt == interrupt,
                              "clean but the unit is not as found");
                    } else {
                        // Nothing that could reset: no threshold, a deaf unit
                        // or at least the shield.
                        check(!m.stage3 || !m.listens() || (m.compare & 0xFFFF) == shield,
                              "half armed after a failure");
                    }
                    if (!r.good) check(*r.failure, "no reason");
                    // And no heat makes it fire after a failure.
                    if (!r.good) {
                        for (auto &t : m.temperature)
                            t = 114000;
                        m.sleep_ms(50);
                    }
                }
}

void disarming() {
    current_case = "disarm from every state";
    const uint32_t cold_threshold = exact_reading(invented_g, 95000);
    long states = 0;
    for (uint32_t offset : {0u, shield, 0x0123u, 0xFFFFu})
        for (uint32_t choice = 0; choice < 16; ++choice)
            for (uint32_t threshold : {0u, 100u, exact_reading(invented_g, 117000), cold_threshold,
                                       exact_reading(invented_g, 40000), 0x3FFFu})
                for (uint32_t bits = 0; bits < 64; ++bits)
                    for (uint32_t sensors : {2u, 4u}) {
                        Model m;
                        m.sensors = sensors;
                        m.measure = 0x200 | ((1u << sensors) - 1);
                        m.compare = choice << 16 | offset;
                        m.stage3 = threshold;
                        m.stage1 = bits & 1 ? 0x2222 : 0;
                        m.stage2 = bits & 1 ? 0x3333 : 0;
                        if (bits & 2) m.enable |= top;
                        m.request = (m.request & ~heat) | (bits & 4 ? heat : 0);
                        m.interrupt = (m.interrupt & ~heat) | (bits & 8 ? heat : 0);
                        m.old_sign = bits & 16;
                        // The clock stands, as after power-on. A state that
                        // would fire with it can not be saved by anybody.
                        const bool fires = m.too_hot() && m.listens();
                        if (fires) continue;
                        if (bits & 32) m.clock = false;
                        ++states;
                        const uint32_t request = m.request, interrupt = m.interrupt;
                        const ResetUnit found{request ^ (states & 1 ? heat : 0),
                                              interrupt ^ (states & 2 ? heat : 0)};
                        m.start();
                        Model alone = m;
                        check(disarm(m, &found), "disarm failed");
                        check(m.all_zero() && !m.sign && !m.old_sign, "something is left");
                        check(m.request == found.request && m.interrupt == found.interrupt,
                              "the unit is not as wished");
                        check(disarm(m, &found) && m.all_zero(), "the second disarm failed");
                        check(m.request == found.request && m.interrupt == found.interrupt,
                              "the unit is not as wished");
                        check(disarm(alone, nullptr) && alone.all_zero(), "disarm failed");
                        check(alone.request == request && alone.interrupt == interrupt,
                              "the unit was changed without being asked");
                    }
    check(states > 10000, "too few states");

    current_case = "disarm, and something does not go";
    for (bool deaf_works : {true, false}) {
        Model m;
        m.compare = 2u << 16 | 1u << 18;
        m.stage3 = exact_reading(m.g, 117000);
        m.q.stuck_at = 0xCC;
        m.q.stuck_bits = 0xFFFF;
        m.start();
        struct Two : Model {
            bool unit_stuck = false;
            void reset_wr(uint32_t offset, uint32_t value) {
                if (!unit_stuck) Model::reset_wr(offset, value);
            }
        } two;
        static_cast<Model &>(two) = m;
        two.unit_stuck = !deaf_works;
        const ResetUnit found{two.request, two.interrupt};
        check(!disarm(two, &found), "fine although the threshold stays");
        if (deaf_works)
            check(!two.listens() && two.compare == 0, "the unit still listens");
        else
            check((two.compare & 0xFFFF) == shield, "the shield fell in front of a threshold");
        for (auto &t : two.temperature)
            t = 114000;
        two.sleep_ms(50);
    }
    for (uint32_t at : {0xC0u, 0xC4u, 0xC8u}) {
        Model m;
        m.compare = 2u << 16;
        m.stage1 = m.stage2 = 5;
        m.q.stuck_at = at;
        m.q.stuck_bits = 0xFFFFFFFF;
        m.start();
        const ResetUnit found{m.request, m.interrupt};
        check(!disarm(m, &found), "fine although something stays");
        check(!m.listens(), "the unit still listens");
    }
    current_case = "disarm without a clock";
    {
        Model m;
        m.clock = false;
        m.q.clock_dead = true;
        m.start();
        check(!disarm(m, nullptr) && !m.listens(), "fine without a clock");
    }
    current_case = "disarm, and the unit does not go back";
    {
        Model m;
        m.q.stuck_at = 0x130;
        m.q.stuck_bits = heat;
        m.start();
        const ResetUnit found{0, 0};
        check(!disarm(m, &found) && m.all_zero(), "fine although the unit stays");
    }
}

void rehearsing() {
    current_case = "a rehearsal";
    for (uint32_t sensors = 1; sensors <= 4; ++sensors)
        for (uint32_t sensor = 0; sensor < sensors; ++sensor)
            for (uint32_t unit = 0; unit < 4; ++unit)
                for (int64_t t : {1000, 25000, 60000, 89000})
                    for (uint64_t late : {0, 10, 19}) {
                        Model m;
                        m.sensors = sensors;
                        m.measure = 0x200 | ((1u << sensors) - 1);
                        // The others are far away on either side.
                        for (uint32_t n = 0; n < 4; ++n)
                            m.temperature[n] = n & 1 ? 5000 : 88000;
                        m.temperature[sensor] = t;
                        m.q.answer_time = late * ms;
                        m.q.answers_without_enable = unit & 1;
                        m.request = (m.request & ~heat) | (unit & 1 ? heat : 0);
                        m.interrupt = (m.interrupt & ~heat) | (unit & 2 ? heat : 0);
                        const uint32_t request = m.request, interrupt = m.interrupt;
                        m.start();
                        const Result r = rehearse(m, sensor, m.g);
                        if (!r.good) wrong(r.failure);
                        check(!*r.failure && r.clean && r.looked, "a strange result");
                        check(m.any_threshold, "nothing was compared");
                        check(m.all_zero() && !m.sign, "something was left set");
                        check(m.request == request && m.interrupt == interrupt, "the unit is not as found");
                    }

    auto fault = [](Change change, const char *text) {
        Model m;
        change(m);
        const uint32_t request = m.request, interrupt = m.interrupt;
        m.start();
        const Result r = rehearse(m, 1, m.g);
        check(!r.good && text_is(r.failure, text), "the wrong reason");
        check(r.clean && !m.compare && !m.stage3, "something was left set");
        check(m.request == request && m.interrupt == interrupt, "the unit is not as found");
        return m.any_threshold;
    };
    const char *silent = "it does not answer although the sensor is above the threshold";
    const char *noisy = "it answers although the sensor is below the threshold";
    current_case = "a comparison that never answers";
    fault([](Model &m) { m.q.never_answers = true; }, silent);
    fault([](Model &m) { m.q.answer_time = 40 * ms; }, silent);
    current_case = "a comparison that always answers";
    fault([](Model &m) { m.q.always_answers = true; }, noisy);
    current_case = "a comparison the wrong way round";
    fault([](Model &m) { m.q.wrong_way = true; }, noisy);
    current_case = "a reset unit that goes on listening";
    check(!fault(
              [](Model &m) {
                  m.q.stuck_at = 0x130;
                  m.q.stuck_bits = heat;
              },
              "the reset unit can not be told not to listen"),
          "a threshold in front of a listening unit");
    current_case = "a sign that can not be cleared";
    fault(
        [](Model &m) {
            m.old_sign = true;
            m.q.stuck_at = 0x10;
            m.request &= ~heat;
        },
        "the sign of stage 3 can not be cleared");
    {
        // The unit was made deaf, and must stay so with such a sign.
        Model m;
        m.old_sign = true;
        m.q.stuck_at = 0x10;
        m.start();
        const Result r = rehearse(m, 1, m.g);
        check(!r.good && !r.clean && m.all_zero() && !m.listens(), "the unit listens again");
    }
    current_case = "an interrupt that stays on";
    {
        // It could be switched on, but not off again.
        struct Sticky : Model {
            void wr32(uint32_t offset, uint32_t value) {
                Model::wr32(offset, offset == 0x0C ? value | (enable & top) : value);
            }
        } m;
        m.start();
        const Result r = rehearse(m, 1, m.g);
        check(!r.good && *r.failure && !m.stage3 && !m.compare, "good with the interrupt on");
    }
}

void thresholds() {
    current_case = "threshold_for";
    constexpr uint32_t by_compiler = threshold_for(50, 117000);
    check(by_compiler == 10414, "not as in the sheet's example");
    for (uint32_t g = 0; g <= 63; ++g)
        for (int32_t limit = 113000; limit <= 121000; limit += 100) {
            const bool allowed = g >= 1 && g <= 61 && limit >= 115000 && limit <= 119000;
            check(threshold_for(g, limit) == (allowed ? exact_reading(g, limit) : 0), "a wrong threshold");
        }
    check(threshold_for(50, 115000) == 10544 && threshold_for(50, 119000) == 10284,
          "not as in the sheet's example");
    for (int32_t limit : {INT32_MIN, -1, 0, 117, 114999, 119001, INT32_MAX})
        check(threshold_for(50, limit) == 0, "a limit that is not allowed");
    check(threshold_for(0xFFFFFFFF, 117000) == 0, "a number that is not allowed");
}

} // namespace

int main() {
    thresholds();
    working();
    still_armed_cases();
    refusals();
    faults_while_arming();
    lost_writes();
    disarming();
    rehearsing();
    printf("heat stop: all right, %ld checks\n", checks_done);
}
