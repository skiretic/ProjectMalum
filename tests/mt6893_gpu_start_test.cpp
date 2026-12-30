// SPDX-License-Identifier: MIT
//
// Tests for mt6893_gpu_start.hpp on a model of the power controller, the bus
// protection, the PLL and the settings block. The model ends the test on
// every access and every change that the sheet does not allow.

#include "mt6893_gpu_start.hpp"
#include "mt6893_start_check.h"

using namespace malum::mt6893_gpu_start;

namespace {

constexpr uint64_t us = 1000;
constexpr uint64_t never = ~uint64_t{0};

constexpr uint32_t bus_state[4] = {0x220, 0x250, 0x710, 0xBB4};
constexpr uint32_t bus_release[4] = {0x2A4, 0x2AC, 0x718, 0xBBC};
constexpr uint32_t bus_ours[4] = {0x00600000, 0x00380000, 0x000000E0, 0x000A0000};

constexpr uint32_t setting_at[5] = {0x020, 0x024, 0x02C, 0x0B0, 0x0B4};
constexpr uint32_t setting_ones[5] = {0x03C00000, 0x1, 0xF000, 0, 0x10};
constexpr uint32_t setting_zeros[5] = {0, 0, 0, 0x00080700, 0};

// 26 MHz * multiplier / 2^14 / 2^divider, in both directions.
constexpr uint32_t make_rate(uint32_t mhz_before, uint32_t divider) {
    return divider << 24 | static_cast<uint32_t>((uint64_t{mhz_before} << 14) / 26);
}
constexpr uint32_t rate_350 = make_rate(2800, 3);
constexpr uint32_t rate_836 = make_rate(3344, 2);
constexpr uint32_t rate_other = make_rate(2000, 2);
constexpr uint32_t rate_mask = 0x073FFFFF;

struct Quirks {
    uint64_t first_time = 10 * us, second_time = 10 * us, sram_time = 10 * us;
    uint64_t pll_power_time = 20 * us, bus_time = 2 * us;
    int slow_island = -1; // the three times only count for this one
    // The islands whose SRAM gives its sign while the reset still holds. On
    // the device 0 does and 1 does not; 2 to 6 are not known.
    uint32_t sign_in_reset = 1u << 0;
    bool value_reads_31 = false;
    bool value_sticks = false; // the PLL takes no value
    bool run_sticks = false;   // nor the order to run
    bool isolation_sticks = false;
    bool isolation_returns = false; // when the PLL starts
    bool power_drops = false;       // the same with its supply
    int stuck_control = -1;         // the island in which `stuck_bit` stays
    uint32_t stuck_bit = 0;
    int first_opens = -1;   // the first switch opens with the second
    int lost_by_reset = -1; // ending the reset stops this one's clock
    uint32_t bus_stays[4] = {};
    int bad_setting = -1;
    uint32_t bad_setting_bits = 0;
    long away_at_wait = -1;
    long away_after_stuck = -1;
};

struct Island {
    uint32_t control = 0x1112;
    uint64_t first_at = never, second_at = never, sram_at = never;
    int writes = 0;
};

struct Model {
    Quirks q;
    uint64_t t = 0;
    long accesses = 0, waits = 0, writes = 0, setting_accesses = 0;
    uint64_t last_write = 0;

    // The last hung thing, for "the thread is away".
    long waits_at_stuck = -1;
    uint64_t stuck_since = 0;

    bool key = false;
    Island island[7];
    uint32_t signs_junk[2] = {0xA5A5A001, 0x5A5A5E02};
    uint32_t control_junk[7] = {};

    uint32_t held[4] = {};
    uint64_t opens_at[4] = {never, never, never, never};
    uint32_t opening[4] = {};
    // Everybody else's protection is on, so that one touched by mistake shows.
    uint32_t bus_junk[4] = {~bus_ours[0], ~bus_ours[1], ~bus_ours[2], ~bus_ours[3]};

    uint32_t wanted = rate_350;
    uint32_t run = 0x1E1, value = rate_other, power = 0x80000001;
    uint32_t value_junk = 0x00C00000 | 0x50000000;
    uint32_t power_junk = 0x00A5F0F0;
    bool taken = true; // the values are the ones it runs with
    uint64_t pll_power_at = 0;
    uint64_t right_since = 0;

    uint32_t setting[5] = {0xF0055A5A, 0xCAFE0010, 0x5A5A0A5A, 0xFFFFFFFF, 0x12345602};
    uint32_t stamp = 0;
    bool clock_released = false;

    void island_on(int i, uint64_t at = 0) {
        island[i].control = 0xD;
        island[i].first_at = island[i].second_at = island[i].sram_at = at;
    }

    void all_on() {
        for (int i = 0; i < 7; ++i)
            island_on(i);
    }

    bool first(int i) const { return t >= island[i].first_at; }
    bool second(int i) const { return t >= island[i].second_at; }
    bool sram(int i) const { return t >= island[i].sram_at; }
    uint32_t control(int i) const {
        return (island[i].control & ~0x1000u) | (sram(i) ? 0 : 0x1000) | control_junk[i];
    }
    bool is_on(int i) const { return (control(i) & 0x111F) == 0xD && first(i) && second(i); }
    bool bus_open() const {
        for (uint32_t h : held)
            if (h) return false;
        return true;
    }
    bool pll_powered() const { return (power & 1) && t >= pll_power_at; }

    void settle() {
        for (int i = 0; i < 4; ++i)
            if (t >= opens_at[i]) {
                held[i] &= ~opening[i] | q.bus_stays[i];
                opens_at[i] = never;
                if (held[i] & opening[i]) hang();
            }
    }

    void hang() {
        if (waits_at_stuck < 0) {
            waits_at_stuck = waits;
            stuck_since = t;
        }
    }

    uint64_t due(uint64_t time, int i) {
        if (q.slow_island >= 0 && q.slow_island != i) time = 10 * us;
        if (time == never) {
            hang();
            return never;
        }
        return t + time;
    }

    // Is this SRAM on its way? It needs the request and, as the device showed,
    // the end of the reset: until then the sign stays at "off" for good.
    bool sram_comes(int i, uint32_t control) const {
        return !(control & 0x100) && ((control & 1) || (q.sign_in_reset >> i & 1));
    }

    void release_hung() {
        for (int n = 0; n < 7; ++n) {
            Island &i = island[n];
            if ((i.control & 4) && i.first_at == never) i.first_at = t;
            if ((i.control & 8) && i.second_at == never) i.second_at = t;
            if (sram_comes(n, i.control) && i.sram_at == never) i.sram_at = t;
        }
        if ((power & 1) && pll_power_at == never) pll_power_at = t;
        for (int i = 0; i < 4; ++i)
            if (q.bus_stays[i]) {
                held[i] &= ~opening[i];
                q.bus_stays[i] = 0;
            }
        // From now on nothing hangs any more.
        if (q.first_time == never) q.first_time = 0;
        if (q.second_time == never) q.second_time = 0;
        if (q.sram_time == never) q.sram_time = 0;
        if (q.pll_power_time == never) q.pll_power_time = 0;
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
        if (++accesses > 5000000) wrong("reads without end");
        t += 100;
        settle();
    }

    void need_settings() {
        ++setting_accesses;
        if (!is_on(0) || !is_on(1) || !bus_open()) wrong("an access to the settings that would never end");
    }

    uint32_t read(Area area, uint32_t offset) {
        access();
        switch (area) {
        case Area::power:
            if (offset == 0x16C || offset == 0x170) {
                uint32_t bits = signs_junk[offset == 0x170];
                for (int i = 0; i < 7; ++i)
                    if (offset == 0x16C ? first(i) : second(i)) bits |= 4u << i;
                return bits;
            }
            if (offset >= 0x308 && offset <= 0x320 && !(offset & 3))
                return control(static_cast<int>(offset - 0x308) / 4);
            break;
        case Area::bus:
            for (int i = 0; i < 4; ++i)
                if (offset == bus_state[i]) return held[i] | bus_junk[i];
            break;
        case Area::pll:
            if (offset == 0x268) return run;
            if (offset == 0x26C) return value | value_junk | (q.value_reads_31 ? 1u << 31 : 0);
            if (offset == 0x274) return (power & 3) | power_junk | (pll_powered() ? 1u << 31 : 0);
            break;
        case Area::settings:
            for (int i = 0; i < 5; ++i)
                if (offset == setting_at[i]) {
                    need_settings();
                    return setting[i];
                }
            break;
        }
        wrong("read of a register that the sheet lacks");
    }

    void write(Area area, uint32_t offset, uint32_t data) {
        access();
        ++writes;
        last_write = t;
        switch (area) {
        case Area::power:
            if (offset == 0x000) {
                if (data != 0x0B160001) wrong("a wrong key");
                key = true;
                return;
            }
            if (offset >= 0x308 && offset <= 0x320 && !(offset & 3)) {
                write_control(static_cast<int>(offset - 0x308) / 4, data);
                return;
            }
            break;
        case Area::bus:
            for (int i = 0; i < 4; ++i)
                if (offset == bus_release[i]) {
                    if (data & ~bus_ours[i]) wrong("released a protection of somebody else");
                    if (!is_on(1)) wrong("the bus was opened without island 1");
                    opening[i] = data;
                    opens_at[i] = t + q.bus_time;
                    return;
                }
            break;
        case Area::pll:
            write_pll(offset, data);
            return;
        case Area::settings:
            write_setting(offset, data);
            return;
        }
        wrong("write to a register that the sheet lacks");
    }

    void write_control(int i, uint32_t data) {
        Island &isl = island[i];
        ++isl.writes;
        if (!key) wrong("a control was written without the key");
        if (i == 1 && !is_on(0)) wrong("island 1 was switched without island 0");
        if (i > 1 && !is_on(1)) wrong("a core's island was switched without island 1");
        const uint32_t before = control(i), changed = (before ^ data) & ~0x1000u;
        if (changed & ~0x11Fu) wrong("a bit of a control changed that is not ours");
        if (changed & 0xD & ~data) wrong("a switch or the reset went back to off");
        if (changed & 0x112 & data) wrong("isolation, clock or SRAM went back to off");
        if ((changed & 2) && !(first(i) && second(i)))
            wrong("the isolation went before both switches had closed");
        if ((changed & 1) && (before & 0x12)) wrong("the reset ended with isolation or without clock");
        uint32_t now = data & 0x11F;
        if (i == q.stuck_control) now = (now & ~q.stuck_bit) | (before & q.stuck_bit);
        if (i == q.lost_by_reset && (changed & 1)) now |= 0x10;
        if (changed & now & 4) isl.first_at = due(q.first_time, i);
        if (changed & now & 8) {
            isl.second_at = due(q.second_time, i);
            if (i == q.first_opens) isl.first_at = never;
        }
        if (sram_comes(i, now) && !sram_comes(i, isl.control)) isl.sram_at = due(q.sram_time, i);
        isl.control = now;
    }

    void check_rate(uint32_t rate) {
        const double before = 26.0 * (rate & 0x3FFFFF) / 16384;
        const double behind = before / (1u << (rate >> 24 & 7));
        if (before < 1500 || before > 3800 || behind > 836)
            wrong("the PLL got a frequency beyond the limits");
        if ((rate & rate_mask) != (wanted & rate_mask)) wrong("the PLL got a rate that nobody asked for");
    }

    void write_pll(uint32_t offset, uint32_t data) {
        if (offset == 0x268) {
            if ((run ^ data) & ~1u) wrong("a bit of the PLL's run register changed that is not ours");
            if (!(data & 1)) wrong("the PLL was stopped");
            if (!pll_powered() || (power & 2)) wrong("the PLL was told to run without supply or isolated");
            if (!taken) wrong("the PLL was told to run before it took its values");
            check_rate(value);
            if (q.run_sticks) return;
            if (!(run & 1)) right_since = t;
            run = data;
            if (q.isolation_returns) power |= 2;
            if (q.power_drops) pll_power_at = never;
        } else if (offset == 0x26C) {
            if ((data ^ value_junk) & ~(rate_mask | 1u << 31))
                wrong("a bit of the PLL's value changed that is not ours");
            if (!(data & 1u << 31)) wrong("the PLL was not told to take its values over");
            check_rate(data);
            if (q.value_sticks) return;
            value = data & rate_mask;
            taken = true;
            right_since = t;
        } else if (offset == 0x274) {
            if ((data ^ power_junk) & ~(3u | 1u << 31))
                wrong("a bit of the PLL's power register changed that is not ours");
            if ((power & 1) && !(data & 1)) wrong("the PLL's supply was switched off");
            if (!(power & 2) && (data & 2)) wrong("the PLL was isolated");
            if ((power & 2) && !(data & 2) && !pll_powered())
                wrong("the PLL's isolation went before its supply was there");
            if (!(power & 1) && (data & 1)) {
                pll_power_at = q.pll_power_time == never ? never : t + q.pll_power_time;
                if (pll_power_at == never) hang();
            }
            power = (data & 3) | (q.isolation_sticks ? power & 2 : 0);
        } else {
            wrong("write to a register that the sheet lacks");
        }
    }

    void write_setting(uint32_t offset, uint32_t data) {
        need_settings();
        if (offset == 0x008) {
            if (data != 1) wrong("a wrong value for the GPU's clock");
            clock_released = true;
            return;
        }
        if (offset == 0x130) {
            if (data != 3) wrong("a wrong value for the time stamp");
            stamp = data;
            return;
        }
        for (int i = 0; i < 5; ++i)
            if (offset == setting_at[i]) {
                if ((data ^ setting[i]) & ~(setting_ones[i] | setting_zeros[i]))
                    wrong("a bit of a setting changed that is not ours");
                if (i == q.bad_setting)
                    data = (data & ~q.bad_setting_bits) | (setting[i] & q.bad_setting_bits);
                setting[i] = data;
                return;
            }
        wrong("write to a register that the sheet lacks");
    }
};

bool same(const Result &a, const Result &b) {
    return a.fine == b.fine && a.failure == b.failure && a.island == b.island && a.offset == b.offset &&
           a.value == b.value;
}

void expect_pll(Model &m, uint32_t rate = rate_350) {
    m.wanted = rate;
    const Result r = run_pll(m, rate);
    check(r.fine && r.failure == Failure::none && r.island == -1, "the PLL failed");
    check((m.run & 1) && m.pll_powered() && !(m.power & 2) && m.taken && m.value == (rate & rate_mask),
          "the PLL is not as wanted");
    check(m.t >= m.right_since + 20 * us, "the PLL had no time to settle");
}

void expect_power(Model &m) {
    const Result r = power_up(m);
    check(r.fine && r.failure == Failure::none && r.island == -1, "power_up failed");
    for (int i = 0; i < 7; ++i)
        check(m.is_on(i), "an island is not on");
    check(m.bus_open(), "the bus is not open");
}

void expect_settings(Model &m) {
    const Result r = apply_settings(m);
    check(r.fine && r.failure == Failure::none, "apply_settings failed");
    check(m.clock_released, "the GPU's clock was not released");
    check(m.stamp == 3, "no time stamp");
    for (int i = 0; i < 5; ++i)
        check((m.setting[i] & setting_ones[i]) == setting_ones[i] && !(m.setting[i] & setting_zeros[i]),
              "a setting is missing");
}

Result expect_failure(Model &m, Result r, Failure what, int island) {
    check(!r.fine, "fine although something failed");
    check(r.failure == what, "the wrong kind of failure");
    check(r.island == island, "the wrong island in a failure");
    check(m.t < 1000000 * us, "a failure took too long");
    return r;
}

// After the last write there was only waiting, as long as the sheet wants.
void expect_silence(const Model &m, uint64_t limit) {
    check(m.t - m.last_write >= limit, "gave up too early, or wrote after the failure");
    check(m.t - m.last_write <= 2 * limit, "gave up too late");
}

// The model against the device, without the code under test. The values are
// those of the control register, bit 12 aside.
void model_like_device() {
    auto put = [](Model &m, int i, uint32_t value) {
        m.write(Area::power, 0x308 + 4 * static_cast<uint32_t>(i), value);
        m.wait_us(50);
    };
    auto get = [](Model &m, int i) { return m.read(Area::power, 0x308 + 4 * static_cast<uint32_t>(i)); };

    current_case = "the model: started like the seven islands that came on";
    Model good;
    good.write(Area::power, 0x000, 0x0B160001);
    for (int i = 0; i < 7; ++i) {
        put(good, i, 0x11E);
        put(good, i, 0x00C);
        put(good, i, 0x00D);
        good.wait_us(30000);
        check(get(good, i) == 0xD, "not on");
    }

    current_case = "the model: no sign in reset, December 30";
    Model bad;
    bad.write(Area::power, 0x000, 0x0B160001);
    put(bad, 0, 0x11E);
    put(bad, 0, 0x00C);
    check(get(bad, 0) == 0xC, "island 0 gives its sign in reset");
    put(bad, 0, 0x00D);
    put(bad, 1, 0x11E);
    put(bad, 1, 0x00C);
    bad.wait_us(34000);
    check(get(bad, 1) == 0x100C, "island 1 does not read as on the device");
    put(bad, 1, 0x00D);
    check(get(bad, 1) == 0xD, "the sign does not come after the reset");
}

void whole_starts() {
    current_case = "all off, PLL at another rate";
    Model m;
    expect_pll(m);
    expect_power(m);
    expect_settings(m);
    for (int i = 0; i < 7; ++i)
        check(m.control(i) == 0xD, "an island does not read 0xD");

    current_case = "the sign in reset: from none, from all";
    for (uint32_t which : {0u, 0x7Fu}) {
        Model any;
        any.q.sign_in_reset = which;
        expect_power(any);
    }

    current_case = "as a start left it that gave up in reset";
    for (int i = 0; i < 7; ++i) {
        Model left;
        for (int k = 0; k < i; ++k)
            left.island_on(k);
        left.q.sign_in_reset = 0;
        left.island[i].control = 0xC;
        left.island[i].first_at = left.island[i].second_at = 0;
        check(left.control(i) == 0x100C, "the model does not read as on the device");
        expect_power(left);
    }

    current_case = "each operation again";
    m.writes = 0;
    expect_pll(m);
    expect_power(m);
    check(m.writes == 0, "a write although all was right");
    expect_settings(m);

    current_case = "islands first, PLL last";
    Model other;
    expect_power(other);
    expect_settings(other);
    expect_pll(other);

    current_case = "all on";
    Model on;
    on.all_on();
    on.value = rate_350;
    expect_pll(on);
    expect_power(on);
    check(on.writes == 0, "a write although all was right");
    expect_settings(on);

    current_case = "junk in the controls";
    Model junk;
    for (int i = 0; i < 7; ++i)
        junk.control_junk[i] = 0xC5A5E0E0 & ~0x1100u;
    junk.island_on(0);
    expect_power(junk);
    check(junk.island[0].writes == 0, "an island that was on got a write");
}

void pll_cases() {
    current_case = "PLL in every state";
    for (uint32_t state = 0; state < 64; ++state)
        for (uint32_t rate : {rate_350, rate_836, make_rate(1501, 1), make_rate(3799, 7)}) {
            Model m;
            m.run = 0x1E0 | (state & 1);
            m.power = state >> 1 & 3;
            m.pll_power_at = m.power & 1 ? 0 : never;
            m.value = state & 8 ? rate : rate_other;
            // Standing still, it may show values that it never took over.
            m.taken = m.run & 1;
            m.q.value_reads_31 = state & 16;
            if (state & 32) m.run ^= 0xFFFFFE00;
            const bool right = (state & 0xF) == 0xB;
            expect_pll(m, rate);
            check(!right || m.writes == 0, "a write although the PLL was right");
            m.writes = 0;
            expect_pll(m, rate);
            check(m.writes == 0, "a write in the second call");
        }

    current_case = "bits beside the rate";
    Model beside;
    beside.wanted = rate_350;
    check(run_pll(beside, rate_350 | 1u << 31 | 0x00C00000).fine, "not fine");
    check(beside.value == rate_350, "wrong value");

    current_case = "rates that are refused";
    auto refused = [](uint32_t rate) {
        Model m;
        const Result r = expect_failure(m, run_pll(m, rate), Failure::rate, -1);
        check(r.value == rate, "the refused rate is not in the result");
        check(m.accesses == 0 && m.waits == 0, "an access in spite of a refused rate");
    };
    refused(make_rate(3400, 2)); // 850 MHz
    refused(make_rate(1400, 2));
    refused(make_rate(3900, 3));
    refused(make_rate(1700, 0));
    refused(0);
    refused(0xFFFFFFFF);
    refused(rate_mask);

    current_case = "rates around every limit";
    // The limits as multipliers, worked out apart from the code: 1500 MHz is
    // 945230.8, 3800 MHz is 2394584.6, and 836 MHz times 2 or 4 is 1053617.2
    // or 2107234.5. Undivided, 836 MHz is below 1500.
    struct Range {
        uint32_t divider, low, high;
    };
    static constexpr Range ranges[] = {{1, 945231, 1053617}, {2, 945231, 2107234}, {3, 945231, 2394584},
                                       {4, 945231, 2394584}, {5, 945231, 2394584}, {6, 945231, 2394584},
                                       {7, 945231, 2394584}};
    for (auto &r : ranges) {
        const uint32_t top = r.divider << 24;
        for (uint32_t good : {r.low, r.low + 1, (r.low + r.high) / 2, r.high - 1, r.high}) {
            Model m;
            expect_pll(m, top | good);
        }
        for (uint32_t bad : {0u, 1u, r.low / 2, r.low - 1, r.high + 1, 0x3FFFFFu})
            refused(top | bad);
    }
    for (uint32_t multiplier = 0; multiplier <= 0x3FFFFF; multiplier += 4099)
        refused(multiplier); // never with divider 0

    current_case = "the PLL gets no power";
    for (uint32_t iso : {0u, 2u}) {
        Model m;
        m.run = 0;
        m.power = iso;
        m.pll_power_at = never;
        m.q.pll_power_time = never;
        const Result r = expect_failure(m, run_pll(m, rate_350), Failure::pll, -1);
        check(r.offset == 0x274, "the wrong register in the result");
        expect_silence(m, 1000 * us);
        check(!(m.run & 1) && (m.power & 1), "wrong state after the failure");
    }

    current_case = "the PLL takes no value";
    for (uint32_t running : {0u, 1u}) {
        Model m;
        m.run = running;
        m.q.value_sticks = true;
        const Result r = expect_failure(m, run_pll(m, rate_350), Failure::pll, -1);
        check(r.offset == 0x26C && (r.value & rate_mask) == rate_other, "wrong result");
        check(m.writes == 1 && m.run == running, "wrote on after the failure");
    }

    current_case = "other faults of the PLL";
    {
        Model m;
        m.run = 0;
        m.q.run_sticks = true;
        check(expect_failure(m, run_pll(m, rate_350), Failure::pll, -1).offset == 0x268,
              "the wrong register in the result");
    }
    for (uint32_t running : {0u, 1u}) {
        Model m;
        m.run = running;
        m.power = 3;
        m.q.isolation_sticks = true;
        const Result r = expect_failure(m, run_pll(m, rate_350), Failure::pll, -1);
        check(r.offset == 0x274 && (r.value & 2), "wrong result");
    }
    {
        Model m;
        m.run = 0;
        m.q.isolation_returns = true;
        const Result r = expect_failure(m, run_pll(m, rate_350), Failure::pll, -1);
        check(r.offset == 0x274 && (r.value & 2), "wrong result");
    }
    {
        Model m;
        m.run = 0;
        m.q.power_drops = true;
        expect_failure(m, run_pll(m, rate_350), Failure::pll, -1);
    }
    current_case = "a retry after a failure";
    {
        Model m;
        m.run = 0;
        m.q.value_sticks = true;
        check(!run_pll(m, rate_350).fine, "fine");
        m.q.value_sticks = false;
        expect_pll(m);
    }
}

void island_cases() {
    current_case = "the first ones on";
    for (int on = 0; on <= 7; ++on) {
        Model m;
        for (int i = 0; i < on; ++i)
            m.island_on(i);
        expect_power(m);
        for (int i = 0; i < on; ++i)
            check(m.island[i].writes == 0, "an island that was on got a write");
    }

    current_case = "one island half on";
    static constexpr uint32_t bits[6] = {1, 2, 4, 8, 0x10, 0x100};
    for (int half = 0; half < 7; ++half)
        for (uint32_t way = 0; way < 64; ++way)
            for (int kind = 0; kind < 8; ++kind) {
                Model m;
                // The ones after it: on or off. Its signs: there at once or
                // late, because somebody had just begun.
                const bool rest = kind & 1, late = kind & 2;
                for (int i = 0; i < 7; ++i)
                    if (i < half || rest) m.island_on(i);
                Island &isl = m.island[half];
                isl = Island{};
                isl.control = 0;
                for (int b = 0; b < 6; ++b)
                    if (way >> b & 1) isl.control |= bits[b];
                if (isl.control & 4) isl.first_at = late ? 700 * us : 0;
                if (isl.control & 8) isl.second_at = late ? 300 * us : 0;
                if (m.sram_comes(half, isl.control)) isl.sram_at = late ? 900 * us : 0;
                if (kind & 4) m.held[2] = bus_ours[2];
                expect_power(m);
                for (int i = 0; i < 7; ++i)
                    if (i < half || (rest && i != half))
                        check(m.island[i].writes == 0, "an island that was on got a write");
            }

    current_case = "one island off among others that are on";
    for (int off = 0; off < 7; ++off) {
        Model m;
        m.all_on();
        m.island[off] = Island{};
        expect_power(m);
        for (int i = 0; i < 7; ++i)
            check(i == off || m.island[i].writes == 0, "an island that was on got a write");
    }

    current_case = "switches at different times";
    for (uint64_t late : {100, 5000, 29000})
        for (int i = 0; i < 7; ++i) {
            Model a;
            a.q.slow_island = i;
            a.q.first_time = 0;
            a.q.second_time = late * us;
            expect_power(a);
            Model b;
            b.q.slow_island = i;
            b.q.first_time = late * us;
            b.q.second_time = 0;
            expect_power(b);
        }

    current_case = "the sign of the SRAM";
    for (uint64_t late : {0, 10, 20000, 29500})
        for (int i = 0; i < 7; ++i) {
            Model m;
            m.q.slow_island = i;
            m.q.sram_time = late * us;
            const Result r = power_up(m);
            check(r.fine, "not fine");
            check(r.sram_us + 1 >= late && r.sram_us <= late + 2500, "wrong time in the result");
        }

    for (int i = 0; i < 7; ++i) {
        current_case = "an SRAM that never comes";
        {
            Model m;
            m.q.slow_island = i;
            m.q.sram_time = never;
            const Result r = expect_failure(m, power_up(m), Failure::sram, i);
            check(r.offset == 0x308u + 4 * i && (r.value & 0x1000), "wrong result");
            expect_silence(m, 30000 * us);
            check(m.island[i].control & 1, "gave up on the SRAM with the reset still on");
            check((m.island[i].control & 0xC) == 0xC, "a switch went off again");
        }
        current_case = "a switch that never closes";
        for (int which = 0; which < 2; ++which) {
            Model m;
            m.q.slow_island = i;
            (which ? m.q.second_time : m.q.first_time) = never;
            const Result r = expect_failure(m, power_up(m), Failure::power_switch, i);
            check(r.offset == (which ? 0x170 : 0x16C), "the wrong register in the result");
            check(!(r.value & 4u << i), "the wrong value in the result");
            expect_silence(m, 30000 * us);
            check(m.island[i].control & 2, "the isolation went");
        }
        current_case = "the first switch opens again";
        {
            Model m;
            m.q.first_opens = i;
            expect_failure(m, power_up(m), Failure::power_switch, i);
            check(m.island[i].control & 2, "the isolation went");
        }
        current_case = "a control bit that does not move";
        for (uint32_t bit : {0x1u, 0x2u, 0x10u}) {
            Model m;
            m.q.stuck_control = i;
            m.q.stuck_bit = bit;
            const Result r = expect_failure(m, power_up(m), Failure::island, i);
            check(r.offset == 0x308u + 4 * i, "the wrong register in the result");
        }
        current_case = "the clock is lost with the end of the reset";
        {
            Model m;
            m.q.lost_by_reset = i;
            expect_failure(m, power_up(m), Failure::island, i);
        }
        current_case = "a retry after a failure";
        {
            Model m;
            m.q.slow_island = i;
            m.q.sram_time = never;
            check(!power_up(m).fine, "fine");
            m.release_hung();
            expect_power(m);
        }
    }
}

void bus_cases() {
    current_case = "protection bits";
    // Each alone, all, and every group.
    for (int group = -2; group < 4; ++group)
        for (int bit = -1; bit < 32; ++bit)
            for (bool on : {false, true}) {
                Model m;
                if (on) m.all_on();
                if (group == -2) {
                    for (int i = 0; i < 4; ++i)
                        m.held[i] = bus_ours[i];
                } else if (group >= 0) {
                    m.held[group] = bit < 0 ? bus_ours[group] : bus_ours[group] & 1u << bit;
                }
                bool any = false;
                for (uint32_t h : m.held)
                    any |= h != 0;
                expect_power(m);
                check(!on || any || m.writes == 0, "a write although all was right");
                check(!on || !m.key, "the key was used for nothing");
                expect_settings(m);
            }

    current_case = "nobody else's protection is on";
    {
        Model m;
        for (int i = 0; i < 4; ++i) {
            m.held[i] = bus_ours[i];
            m.bus_junk[i] = 0;
        }
        expect_power(m);
        expect_settings(m);
    }

    current_case = "a protection bit that stays";
    for (int group = 0; group < 4; ++group)
        for (int bit = 0; bit < 32; ++bit)
            if (bus_ours[group] >> bit & 1) {
                Model m;
                for (int i = 0; i < 4; ++i)
                    m.held[i] = bus_ours[i];
                m.q.bus_stays[group] = 1u << bit;
                const Result r = expect_failure(m, power_up(m), Failure::bus, -1);
                check(r.offset == bus_state[group] && (r.value >> bit & 1), "wrong result");
                expect_silence(m, 1000 * us);
                for (int i = 0; i < 7; ++i)
                    check(m.is_on(i), "an island went off after a failure");
            }
}

void setting_cases() {
    current_case = "settings refused";
    for (int i = 0; i < 2; ++i)
        for (uint32_t control : {0x1112u, 0x000Cu, 0x000Fu, 0x001Du, 0x010Du, 0x0005u, 0x0009u}) {
            Model m;
            m.all_on();
            m.island[i].control = control;
            expect_failure(m, apply_settings(m), Failure::island, i);
            check(m.writes == 0 && m.setting_accesses == 0, "the settings were touched");
        }
    for (int i = 0; i < 2; ++i)
        for (int sign = 0; sign < 3; ++sign) {
            Model m;
            m.all_on();
            Island &isl = m.island[i];
            (sign == 0 ? isl.first_at : sign == 1 ? isl.second_at : isl.sram_at) = never;
            expect_failure(m, apply_settings(m), sign == 2 ? Failure::sram : Failure::power_switch, i);
            check(m.writes == 0 && m.setting_accesses == 0, "the settings were touched");
        }
    for (int group = 0; group < 4; ++group)
        for (int bit = 0; bit < 32; ++bit)
            if (bus_ours[group] >> bit & 1) {
                Model m;
                m.all_on();
                m.held[group] = 1u << bit;
                expect_failure(m, apply_settings(m), Failure::bus, -1);
                check(m.writes == 0 && m.setting_accesses == 0, "the settings were touched");
            }

    current_case = "a core's island does not matter for the settings";
    {
        Model m;
        m.island_on(0);
        m.island_on(1);
        expect_settings(m);
        expect_settings(m);
    }

    current_case = "a setting that does not stay";
    for (int i = 0; i < 5; ++i)
        for (int bit = 0; bit < 32; ++bit) {
            const uint32_t mask = 1u << bit;
            if (!((setting_ones[i] | setting_zeros[i]) & mask)) continue;
            Model m;
            m.all_on();
            // Start from the opposite of what is wanted.
            for (int k = 0; k < 5; ++k)
                m.setting[k] = (m.setting[k] & ~setting_ones[k]) | setting_zeros[k];
            m.q.bad_setting = i;
            m.q.bad_setting_bits = mask;
            const Result r = expect_failure(m, apply_settings(m), Failure::settings, -1);
            check(r.offset == setting_at[i] && r.value == m.setting[i], "wrong result");
            check(m.stamp == 3 && m.clock_released, "the other settings were not made");
            for (int k = 0; k < 5; ++k)
                check(k == i || ((m.setting[k] & setting_ones[k]) == setting_ones[k] &&
                                 !(m.setting[k] & setting_zeros[k])),
                      "the other settings were not made");
            const Result again = apply_settings(m);
            check(same(r, again), "the second call says something else");
        }
}

using Prepare = void (*)(Model &);

// Something hangs until the thread is away for 100 ms. Whatever wait it is
// in, the very last one included, it has to look again before it gives up.
void away_from(Prepare prepare, uint64_t limit, bool pll) {
    auto go = [&](Model &m) { return pll ? run_pll(m, rate_350) : power_up(m); };
    Model lost;
    prepare(lost);
    check(!go(lost).fine, "fine although something hangs");
    const long waits = lost.waits - lost.waits_at_stuck;
    check(waits > 1 && lost.t - lost.stuck_since >= limit, "gave up before the limit");
    for (long n = 1; n <= waits; ++n) {
        Model m;
        prepare(m);
        m.q.away_after_stuck = n;
        check(go(m).fine, "a false failure after the thread was away");
    }
}

void away_cases() {
    current_case = "away at any wait";
    auto prepare = [](Model &m) {
        m.run = 0;
        m.power = 2;
        m.pll_power_at = never;
        for (int i = 0; i < 4; ++i)
            m.held[i] = bus_ours[i];
        m.q.bus_time = 100 * us;
    };
    Model good;
    prepare(good);
    expect_pll(good);
    expect_power(good);
    for (long n = 1; n <= good.waits; ++n) {
        Model m;
        prepare(m);
        m.q.away_at_wait = n;
        expect_pll(m);
        expect_power(m);
        expect_settings(m);
    }

    current_case = "away while something hangs";
    away_from([](Model &m) { m.q.first_time = never; }, 30000 * us, false);
    away_from([](Model &m) { m.q.second_time = never; }, 30000 * us, false);
    away_from([](Model &m) { m.q.sram_time = never; }, 30000 * us, false);
    away_from(
        [](Model &m) {
            m.q.sram_time = never;
            m.q.slow_island = 6;
        },
        30000 * us, false);
    away_from([](Model &m) { m.held[3] = m.q.bus_stays[3] = bus_ours[3]; }, 1000 * us, false);
    away_from(
        [](Model &m) {
            m.run = 0;
            m.power = 2;
            m.pll_power_at = never;
            m.q.pll_power_time = never;
        },
        1000 * us, true);
}

} // namespace

int main() {
    model_like_device();
    whole_starts();
    pll_cases();
    island_cases();
    bus_cases();
    setting_cases();
    away_cases();
    printf("gpu: all right, %ld checks\n", checks_done);
}
