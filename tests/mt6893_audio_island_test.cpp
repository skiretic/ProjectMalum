// SPDX-License-Identifier: MIT
//
// Tests for mt6893_audio_island.hpp on a model of the power controller, the
// bus protection and the clock gates. The model ends the test on every
// access and every change that the sheet does not allow.

#include "mt6893_audio_island.hpp"
#include "mt6893_start_check.h"

using namespace malum::mt6893_audio_island;

namespace {

constexpr uint64_t us = 1000;
constexpr uint64_t never = ~uint64_t{0};
constexpr uint32_t sign_bit = 1u << 21;
constexpr uint32_t neighbor = 1u << 22;

struct Quirks {
    uint64_t first_time = 10 * us, second_time = 10 * us, sram_time = 10 * us;
    uint64_t bus_time = 1 * us;
    uint32_t stuck_bits = 0;    // bits of the control that do not move
    bool first_opens = false;   // the first switch opens with the second
    bool lost_by_reset = false; // the end of the reset stops the clock
    bool bus_stays = false;
    uint64_t clock_stops_at = never; // somebody else stops a clock
    long away_at_wait = -1;
    long away_after_stuck = -1;
};

struct Model {
    Quirks q;
    uint64_t t = 0, last_write = 0, stuck_since = 0;
    long accesses = 0, waits = 0, writes = 0, waits_at_stuck = -1;
    long bus_writes = 0;
    bool released = false;

    bool key = false;
    uint32_t control = 0x112; // without bit 12, which is the SRAM's
    uint32_t others = 0;      // other bits of the control
    uint64_t first_at = never, second_at = never, sram_at = never;
    // Everybody else's bits, the neighbor's among them.
    uint32_t signs[2] = {0x0040A5A5, 0x00405A5A};

    bool held = false;
    uint64_t opens_at = never;
    uint32_t bus_others = 0xFFFFFFEF;
    uint32_t gate_94 = 0xF5FFFFFF & ~(1u << 25), gate_ac = 0xFFFFFFEF, gate_90 = 0xFFFFFF7F;

    void on() {
        control = 0xD;
        first_at = second_at = sram_at = 0;
    }

    bool first() const { return t >= first_at; }
    bool second() const { return t >= second_at; }
    bool sram() const { return t >= sram_at; }
    uint32_t shown() const { return control | others | (sram() ? 0 : 0x1000); }
    bool island_on() const { return (shown() & 0x111F) == 0xD && first() && second(); }
    bool clocks_run() const { return !(gate_94 >> 25 & 1) && !(gate_ac >> 4 & 1) && !(gate_90 >> 7 & 1); }

    void settle() {
        if (t >= opens_at) {
            opens_at = never;
            if (q.bus_stays)
                hang();
            else
                held = false;
        }
        if (t >= q.clock_stops_at) gate_ac |= 1u << 4;
    }

    // The SRAM comes only after the end of the reset, as the device showed:
    // until then the sign stays at "off" for good.
    static bool sram_comes(uint32_t control) { return !(control & 0x100) && (control & 1); }

    void hang() {
        if (waits_at_stuck < 0) {
            waits_at_stuck = waits;
            stuck_since = t;
        }
    }

    uint64_t due(uint64_t time) {
        if (time != never) return t + time;
        hang();
        return never;
    }

    // Whatever hung comes while the thread is away.
    void release_hung() {
        if ((control & 4) && first_at == never) first_at = t;
        if ((control & 8) && second_at == never) second_at = t;
        if (sram_comes(control) && sram_at == never) sram_at = t;
        if (q.bus_stays && released) held = false;
        q.bus_stays = false;
    }

    uint64_t now_us() { return t / us; }

    void wait_us(uint32_t n) {
        if (++waits > 1000000) wrong("waits without end");
        t += n * us + (n >= 1000 ? 70 * us : 0);
        settle();
        if (waits == q.away_at_wait) t += 100000 * us;
        if (waits_at_stuck >= 0 && q.away_after_stuck == waits - waits_at_stuck) {
            t += 50000 * us;
            release_hung();
            t += 50000 * us;
        }
        settle();
    }

    void access() {
        if (++accesses > 1000000) wrong("accesses without end");
        t += 100;
        settle();
    }

    uint32_t read(Area area, uint32_t offset) {
        access();
        if (area == Area::power) {
            if (offset == 0x16C) return signs[0] | (first() ? sign_bit : 0);
            if (offset == 0x170) return signs[1] | (second() ? sign_bit : 0);
            if (offset == 0x354) return shown();
        } else if (area == Area::bus) {
            if (offset == 0x724) return bus_others | (held ? 0x10u : 0);
            if (offset == 0x94) return gate_94;
            if (offset == 0xAC) return gate_ac;
        } else if (offset == 0x90) {
            return gate_90;
        }
        wrong("read of a register that the sheet lacks");
    }

    void write(Area area, uint32_t offset, uint32_t data) {
        access();
        ++writes;
        last_write = t;
        // A clock that stops between the look at it and the write can not be
        // noticed by anybody: half a microsecond is forgiven.
        if (!clocks_run() && !(q.clock_stops_at != never && t < q.clock_stops_at + us / 2))
            wrong("a write while a clock is stopped");
        if (area == Area::power && offset == 0x000) {
            if (data != 0x0B160001) wrong("a wrong key");
            key = true;
        } else if (area == Area::power && offset == 0x354) {
            write_control(data);
        } else if (area == Area::bus && offset == 0x718) {
            if (data != 0x10) wrong("released a protection of somebody else");
            if (!island_on()) wrong("the bus was released before the island was on");
            ++bus_writes;
            released = true;
            opens_at = t + q.bus_time;
        } else {
            wrong("write to a register that the sheet lacks");
        }
    }

    void write_control(uint32_t data) {
        if (!key) wrong("the control was written without the key");
        const uint32_t before = shown(), changed = (before ^ data) & ~0x1000u;
        if (changed & ~0x11Fu) wrong("a bit of the control changed that is not ours");
        if ((changed & 0xD & ~data) || (changed & 0x112 & data)) wrong("a step toward off");
        if ((changed & 2) && !(first() && second()))
            wrong("the isolation went before both switches had closed");
        if ((changed & 1) && (before & 0x12)) wrong("the reset ended with isolation or without clock");
        uint32_t now = data & 0x11F;
        now = (now & ~q.stuck_bits) | (before & q.stuck_bits);
        if (q.lost_by_reset && (changed & 1)) now |= 0x10;
        if (changed & now & 4) first_at = due(q.first_time);
        if (changed & now & 8) {
            second_at = due(q.second_time);
            if (q.first_opens) first_at = never;
        }
        if (sram_comes(now) && !sram_comes(control)) sram_at = due(q.sram_time);
        control = now;
    }
};

Result expect_on(Model &m, bool was_on) {
    const uint32_t found = m.shown();
    const Result r = switch_on(m);
    check(r.fine && r.failure == Failure::none, "it failed");
    check(r.was_on == was_on, "wrong about what was on before");
    check(r.found == found, "the control was not reported as found");
    check(m.island_on() && !m.held, "not on, or the bus is closed");
    check(is_on(m), "is_on does not see it");
    return r;
}

Result expect_failure(Model &m, Failure what, uint32_t offset) {
    const Result r = switch_on(m);
    check(!r.fine && r.failure == what, "the wrong failure, or none");
    check(r.offset == offset, "the wrong register in the result");
    check(!is_on(m), "is_on although it failed");
    check(m.t < 200000 * us, "a failure took too long");
    return r;
}

void expect_silence(const Model &m, uint64_t limit) {
    check(m.t - m.last_write >= limit, "gave up too early, or wrote after the failure");
    check(m.t - m.last_write <= 2 * limit, "gave up too late");
}

// The model against the device, without the code under test.
void model_like_device() {
    auto put = [](Model &m, uint32_t value) {
        m.write(Area::power, 0x354, value);
        m.wait_us(50);
    };
    current_case = "the model: like the seven good starts of December 29";
    Model good;
    good.write(Area::power, 0x000, 0x0B160001);
    for (uint32_t value : {0x116u, 0x11Eu, 0x10Cu, 0x10Du, 0x00Du})
        put(good, value);
    check(good.read(Area::power, 0x354) == 0xD, "not on");

    current_case = "the model: no sign in reset, December 30";
    Model bad;
    bad.write(Area::power, 0x000, 0x0B160001);
    for (uint32_t value : {0x116u, 0x11Eu, 0x10Cu, 0x00Cu})
        put(bad, value);
    bad.wait_us(34000);
    check(bad.read(Area::power, 0x354) == 0x100C, "it does not read as on the device");
    put(bad, 0x00D);
    check(bad.read(Area::power, 0x354) == 0xD, "the sign does not come after the reset");

    current_case = "as a start left it that gave up in reset";
    Model left;
    left.control = 0xC;
    left.first_at = left.second_at = 0;
    check(left.shown() == 0x100C, "the model does not read as on the device");
    expect_on(left, false);
}

void switching_on() {
    for (bool held : {false, true})
        for (bool key : {false, true})
            for (uint32_t others : {0u, 0xC5A5C0E0u}) {
                current_case = "from off";
                Model m;
                m.held = held;
                m.key = key;
                m.others = others;
                check(!is_on(m) && m.writes == 0, "is_on is wrong, or writes");
                const Result r = expect_on(m, false);
                check(m.shown() == (0xD | others), "the control does not read 0xD");
                check(r.sram_us <= 60, "a strange time for the SRAM");
                check(m.bus_writes == 1, "the bus was not released once");

                current_case = "called again, 100 times in use";
                m.writes = 0;
                for (int n = 0; n < 100; ++n) {
                    // Meanwhile the others go on living.
                    m.signs[0] ^= 0x00C31005u << (n & 3) & ~sign_bit;
                    m.signs[1] ^= 0x0041800Fu << (n & 1) & ~sign_bit;
                    m.bus_others ^= 0x80A0C0C0u >> (n & 1);
                    check(expect_on(m, true).sram_us == 0, "a time without a wait");
                }
                check(m.writes == 0, "a write although it is on");
            }

    current_case = "on already";
    Model on;
    on.on();
    expect_on(on, true);
    check(on.writes == 0 && !on.key, "a write although it is on");

    current_case = "on, bus closed";
    Model closed;
    closed.on();
    closed.held = true;
    check(!is_on(closed), "is_on with a closed bus");
    expect_on(closed, true);
    check(closed.writes == 1 && closed.bus_writes == 1, "not just one write to the release");

    current_case = "all but the SRAM's sign is there";
    Model early;
    early.on();
    early.sram_at = 500 * us;
    early.held = true;
    check(!is_on(early), "is_on without the SRAM");
    expect_on(early, false);
    check(early.writes == 1, "more than the release was written");

    current_case = "nobody else's bits set";
    Model empty;
    empty.signs[0] = empty.signs[1] = empty.bus_others = 0;
    empty.gate_94 = empty.gate_ac = empty.gate_90 = 0;
    empty.held = true;
    expect_on(empty, false);
}

void half_on() {
    current_case = "half on";
    static constexpr uint32_t bits[6] = {1, 2, 4, 8, 0x10, 0x100};
    for (uint32_t way = 0; way < 64; ++way)
        for (int kind = 0; kind < 8; ++kind) {
            Model m;
            const bool late = kind & 1;
            m.held = kind & 2;
            m.others = kind & 4 ? 0x00F000E0 : 0;
            m.control = 0;
            for (int b = 0; b < 6; ++b)
                if (way >> b & 1) m.control |= bits[b];
            if (m.control & 4) m.first_at = late ? 700 * us : 0;
            if (m.control & 8) m.second_at = late ? 300 * us : 0;
            if (m.sram_comes(m.control)) m.sram_at = late ? 900 * us : 0;
            const bool on = m.island_on();
            check(is_on(m) == (on && !m.held) && m.writes == 0, "is_on is wrong");
            expect_on(m, on);
            m.writes = 0;
            expect_on(m, true);
            check(m.writes == 0, "a write although it is on");
        }
}

void clocks() {
    current_case = "a clock is stopped";
    for (int which = 0; which < 3; ++which)
        for (int state = 0; state < 3; ++state) {
            Model m;
            if (state) m.on();
            m.held = state == 2;
            if (which == 0)
                m.gate_94 |= 1u << 25;
            else if (which == 1)
                m.gate_ac |= 1u << 4;
            else
                m.gate_90 |= 1u << 7;
            const uint32_t found = m.shown();
            const Result r = expect_failure(m, Failure::clock, which == 0 ? 0x94 : which == 1 ? 0xAC : 0x90);
            check(m.writes == 0, "a write while a clock is stopped");
            check(r.found == found, "the control was not reported as found");
        }

    // The fourth clock stands in a register that the model does not even
    // have: asking for it ends the test.

    current_case = "a clock stops on the way";
    Model good;
    expect_on(good, false);
    const uint64_t end = good.t;
    int failed = 0;
    for (uint64_t at = 0; at <= end; at += 100) {
        Model m;
        m.q.clock_stops_at = at;
        const Result r = switch_on(m);
        if (r.fine) continue;
        ++failed;
        check(r.failure == Failure::clock && r.offset == 0xAC, "the wrong failure");
        check(!is_on(m), "is_on with a stopped clock");
    }
    check(failed > 100, "a stopped clock was not noticed");
}

void signs() {
    current_case = "late signs";
    for (uint64_t late : {0, 10, 100, 5000, 20000, 29000}) {
        Model a;
        a.q.first_time = late * us;
        expect_on(a, false);
        Model b;
        b.q.first_time = 0;
        b.q.second_time = late * us;
        expect_on(b, false);
        Model c;
        c.held = true;
        c.q.sram_time = late * us;
        const Result r = expect_on(c, false);
        check(r.sram_us + 1 >= late && r.sram_us <= late + 2500, "wrong time for the SRAM");
    }

    current_case = "a switch that never closes";
    for (int which = 0; which < 2; ++which) {
        Model m;
        m.held = true;
        (which ? m.q.second_time : m.q.first_time) = never;
        const Result r = expect_failure(m, Failure::power_switch, which ? 0x170 : 0x16C);
        check(!(r.value & sign_bit) && (r.value & neighbor), "the wrong value in the result");
        check(m.bus_writes == 0 && (m.control & 2), "went on without the switch");
        check(m.control & 4, "the power went away again");
        expect_silence(m, 30000 * us);
    }
    {
        Model m;
        m.q.first_opens = true;
        expect_failure(m, Failure::power_switch, 0x16C);
        check(m.bus_writes == 0 && (m.control & 2), "went on without the switch");
    }

    current_case = "an SRAM that never comes";
    {
        Model m;
        m.held = true;
        m.q.sram_time = never;
        const Result r = expect_failure(m, Failure::sram, 0x354);
        check(r.value & 0x1000, "the wrong value in the result");
        check(m.bus_writes == 0 && (m.control & 0xD) == 0xD, "wrong state after a failure");
        check(r.sram_us >= 30000, "the time of the SRAM is missing");
        expect_silence(m, 30000 * us);
    }

    current_case = "a control bit that does not move";
    for (uint32_t bit : {0x1u, 0x2u, 0x10u}) {
        Model m;
        m.q.stuck_bits = bit;
        expect_failure(m, Failure::island, 0x354);
        check(m.bus_writes == 0, "the bus was released");
    }
    for (uint32_t bit : {0x4u, 0x8u, 0x100u}) {
        Model m;
        m.q.stuck_bits = bit;
        expect_failure(m, bit == 0x100 ? Failure::sram : Failure::power_switch,
                       bit == 4   ? 0x16C
                       : bit == 8 ? 0x170
                                  : 0x354);
        check(m.bus_writes == 0, "the bus was released");
    }
    {
        Model m;
        m.q.lost_by_reset = true;
        expect_failure(m, Failure::island, 0x354);
        check(m.bus_writes == 0, "the bus was released");
    }

    current_case = "a protection that stays";
    for (bool on : {false, true}) {
        Model m;
        if (on) m.on();
        m.held = true;
        m.q.bus_stays = true;
        const Result r = expect_failure(m, Failure::bus, 0x724);
        check((r.value & 0x10) && r.was_on == on, "a wrong result");
        check(m.island_on() && m.bus_writes == 1, "wrong state after a failure");
        expect_silence(m, 1000 * us);
    }

    current_case = "again after a failure";
    {
        Model m;
        m.held = true;
        m.q.sram_time = never;
        check(!switch_on(m).fine, "fine");
        m.release_hung();
        expect_on(m, true); /* the reset has ended, so a sign that comes late makes it whole */
    }
}

using Prepare = void (*)(Model &);

void away_from(Prepare prepare, uint64_t limit) {
    Model lost;
    prepare(lost);
    check(!switch_on(lost).fine, "fine although something hangs");
    const long waits = lost.waits - lost.waits_at_stuck;
    check(waits > 1 && lost.t - lost.stuck_since >= limit, "gave up before the limit");
    for (long n = 1; n <= waits; ++n) {
        Model m;
        prepare(m);
        m.q.away_after_stuck = n;
        expect_on(m, false);
    }
}

void away() {
    current_case = "away at any wait";
    Model good;
    good.held = true;
    good.q.bus_time = 100 * us;
    expect_on(good, false);
    for (long n = 1; n <= good.waits; ++n) {
        Model m;
        m.held = true;
        m.q.bus_time = 100 * us;
        m.q.away_at_wait = n;
        expect_on(m, false);
    }
    current_case = "away while something hangs";
    away_from([](Model &m) { m.q.first_time = never; }, 30000 * us);
    away_from([](Model &m) { m.q.second_time = never; }, 30000 * us);
    away_from([](Model &m) { m.q.sram_time = never; }, 30000 * us);
    away_from([](Model &m) { m.held = m.q.bus_stays = true; }, 1000 * us);
}

} // namespace

int main() {
    model_like_device();
    switching_on();
    half_on();
    clocks();
    signs();
    away();
    printf("audio: all right, %ld checks\n", checks_done);
}
