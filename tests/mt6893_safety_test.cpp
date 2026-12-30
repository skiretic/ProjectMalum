// SPDX-License-Identifier: MIT
/* Host test of the MT6893 safety rules and conversions: mt6893_safety_proto.hpp, mt6893_safety_policy.hpp and the lists of
 * what may be written over I2C and to the power chip. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <array>
#include <map>
#include <set>
#include <vector>

#include "mt6893_i2c.hpp"
#include "mt6893_load.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_safety_policy.hpp"

using namespace malum::mt6893_safety;

static int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

static Sample healthy() {
    Sample s;
    s.soc_ok = s.soc_exact = s.board_ok = s.mv_ok = s.ma_ok = true;
    s.soc_mc = 45000;
    s.board_mc = 38000;
    s.mv = 3900;
    s.ma = -500;
    return s;
}

/* Runs a policy as mt6893_safety.cpp does, in simulated time. */
struct Run {
    Policy policy;
    uint32_t now = 1000u;
    Decision last;
    explicit Run(const Limits &l = {}, uint32_t start = 1000u, uint32_t duty = kDutyFull,
                 uint32_t busy = kDutyFull)
        : policy(l, duty, busy), now(start) {}
    /* Seconds until it stops, or -1. */
    double go(double seconds, const std::function<void(Sample &, double)> &change = {}) {
        const uint32_t start = now;
        while (now - start < static_cast<uint32_t>(seconds * 1000.0)) {
            Sample s = healthy();
            const double t = (now - start) / 1000.0;
            if (change) change(s, t);
            s.now_ms = now;
            last = policy.step(s);
            if (last.stop != Stop::None) return t;
            now += last.next_ms;
        }
        return -1.0;
    }
};

/* With the clocks up: the whole fan although all is cool, ten looks a second, and down slowly afterwards. */
static void clocks_up() {
    Run r;
    r.go(120.0);
    CHECK(r.last.duty == kDutyQuiet && r.last.next_ms == 1000u);
    const auto up = [](Sample &s, double) { s.clocks_up = true; };
    CHECK(r.go(0.2, up) < 0.0 && r.last.duty == kDutyFull && r.last.next_ms == 100u && !r.last.fan_forced);
    r.go(4.0);
    CHECK(r.last.duty == kDutyFull && r.last.next_ms == 1000u);
    r.go(60.0);
    CHECK(r.last.duty == kDutyQuiet);
    /* From 45 to 115 C in 1.4 s: the second reading over the limit stops it. */
    const double at = r.go(5.0, [](Sample &s, double t) {
        s.clocks_up = true;
        s.soc_mc = 45000 + static_cast<int32_t>(t * 50000.0);
    });
    CHECK(at > 1.2 && at < 1.45);
}

/* The quieter fan with the clocks up. */
static void busy_fan() {
    CHECK(duty_of(30u) == 77u && duty_of(1u) == 77u && duty_of(40u) == 102u && duty_of(100u) == 255u &&
          duty_of(900u) == 255u);
    const uint32_t busy = duty_of(50u);
    uint32_t before = 0u;
    for (int32_t mc = -40000; mc < 120000; mc += 100) { /* never slower when warmer */
        const uint32_t d = busy_duty(mc, busy);
        CHECK(d >= before && d >= kDutyQuiet && d <= kDutyFull && d == busy_duty(mc, busy));
        CHECK(busy_duty(mc, kDutyQuiet) <= d);
        before = d;
    }
    CHECK(busy_duty(44000, busy) == busy && busy_duty(51500, busy) == busy && busy_duty(53000, busy) == 255u);
    CHECK(kBusyDuty == duty_of(70u) && busy_duty(40000, kBusyDuty) == 77u &&
          busy_duty(52900, kBusyDuty) < 255u);

    static int32_t board, chip;
    static uint32_t test;
    const auto with = [](Sample &s, double) {
        s.clocks_up = true;
        s.board_mc = board;
        s.soc_mc = chip;
        s.test_duty = test;
    };
    board = 38000, chip = 79000, test = 0u;
    Run r({}, 1000u, kDutyFull, busy);
    r.go(120.0, with);
    CHECK(r.last.duty == kDutyQuiet && !r.last.fan_forced && r.last.next_ms == 100u);
    /* Warmer and cooler: small steps, five seconds apart, and to and fro by a degree changes nothing. */
    uint32_t last = r.last.duty, changes = 0u, changed = r.now;
    const auto watch = [&](double seconds, const std::function<void(double)> &change) {
        for (double t = 0.0; t < seconds; t += 0.1) {
            change(t);
            r.go(0.1, with);
            if (r.last.duty == last) continue;
            CHECK((r.last.duty > last ? r.last.duty - last : last - r.last.duty) <= kBusyStep &&
                  r.now - changed >= 4900u);
            last = r.last.duty, changed = r.now, ++changes;
        }
    };
    changed = 0u;
    watch(300.0, [](double t) { board = 38000 + static_cast<int32_t>(t * 1000.0 / 35.0); });
    CHECK(board > 46000 && r.last.duty == busy);
    changes = 0u;
    watch(120.0, [](double t) { board = static_cast<int32_t>(t) % 2 ? 42500 : 43500; });
    CHECK(changes <= 5u);
    changes = 0u;
    watch(120.0, [](double t) { board = static_cast<int32_t>(t) % 2 ? 42500 : 43500; });
    CHECK(changes == 0u);
    /* A limit: the whole fan at the first reading, for half a minute, then down in small steps. */
    for (const bool by_chip : {true, false}) {
        board = 45000, chip = 79000;
        r.go(120.0, with);
        CHECK(r.last.duty == busy);
        (by_chip ? chip : board) = by_chip ? 85000 : 53000;
        r.go(by_chip ? 0.05 : 0.1, with);
        CHECK(r.last.duty == 255u);
        board = 45000, chip = 79000;
        r.go(29.0, with);
        CHECK(r.last.duty == 255u);
        r.go(8.0, with);
        CHECK(r.last.duty < 255u && r.last.duty >= 255u - 2u * kBusyStep);
    }
    /* A test: at once, but never against a limit or a sensor, and not with the clocks down. */
    r.go(120.0, with);
    test = duty_of(30u);
    r.go(0.1, with);
    CHECK(r.last.duty == 77u);
    chip = 85000;
    r.go(0.1, with);
    CHECK(r.last.duty == 255u);
    chip = 79000;
    r.go(31.0, with);
    CHECK(r.last.duty == 77u);
    r.go(5.0, [](Sample &s, double) { s.clocks_up = true, s.test_duty = test, s.board_ok = false; });
    CHECK(r.last.duty == 255u && r.last.fan_forced);
    r.go(60.0, with);
    CHECK(r.last.duty == 77u);
    r.go(1.0, [](Sample &s, double) { s.test_duty = test, s.board_mc = 46000; });
    CHECK(r.last.duty == 255u);
    r.go(0.1, with);
    chip = 106000;
    CHECK(r.go(1.0, with) >= 0.0 && r.last.stop == Stop::SocHot && r.last.duty == 255u);
    /* The clocks' driver has given up and the firmware does not obey: the whole fan. Each of the two alone is normal. */
    board = 38000, chip = 79000, test = 0u;
    Run lost({}, 1000u, kDutyFull, busy);
    lost.go(120.0, with);
    lost.go(60.0, [&](Sample &s, double t) { with(s, t), s.still_fast = true; });
    CHECK(lost.last.duty == kDutyQuiet);
    lost.go(60.0, [&](Sample &s, double t) { with(s, t), s.given_up = true; });
    CHECK(lost.last.duty == kDutyQuiet);
    lost.go(0.1,
            [&](Sample &s, double t) { with(s, t), s.given_up = s.still_fast = true, s.test_duty = busy; });
    CHECK(lost.last.duty == 255u);
    /* The board's sensor hangs: noticed by its value, and by the chip if that stays warm. */
    Run stuck({}, 1000u, kDutyFull, busy);
    stuck.go(290.0, with);
    CHECK(stuck.last.duty == kDutyQuiet);
    stuck.go(15.0, with);
    CHECK(stuck.last.duty == 255u);
    test = busy; /* a measurement does not hide it */
    stuck.go(1.0, with);
    CHECK(stuck.last.duty == 255u);
    test = 0u;
    board = 38041;
    stuck.go(120.0, with);
    CHECK(stuck.last.duty == kDutyQuiet);
    const auto noisy = [&](Sample &s, double t) {
        with(s, t), s.board_mc += static_cast<int32_t>(t) % 2 * 41;
    };
    Run warm({}, 1000u, kDutyFull, busy);
    warm.go(600.0, noisy);
    CHECK(warm.last.duty == kDutyQuiet);
    chip = 84900;
    warm.go(10.0, noisy);
    CHECK(warm.last.duty == kDutyQuiet); /* not for a burst */
    warm.go(240.0, noisy);
    CHECK(warm.last.duty == 255u);
    test = busy;
    warm.go(10.0, noisy);
    CHECK(warm.last.duty == 255u);
    test = 0u;
    chip = 76000;
    warm.go(300.0, noisy);
    CHECK(warm.last.duty == kDutyQuiet);
    /* Without a measured speed all is as it was: the whole fan while the clocks are up. */
    board = 38000, chip = 45000, test = 0u;
    Run old;
    old.go(60.0);
    CHECK(old.last.duty == kDutyQuiet);
    old.go(0.1, with);
    CHECK(old.last.duty == 255u);
    old.go(300.0, with);
    CHECK(old.last.duty == 255u);
}

/* When the power goes without an orderly stop. */
static void cut() {
    /* 112 C twice in a row, not once, not with a good reading in between; a missing one does not count as good. */
    Run r;
    CHECK(kCutMc > limits_from(500, 0).soc_off_mc);
    r.go(60.0);
    Sample s = healthy();
    const auto step = [&](bool ok, int32_t mc) {
        s.now_ms = r.now += 100u;
        s.soc_ok = ok;
        s.soc_mc = mc;
        return r.policy.step(s);
    };
    CHECK(!step(true, 150000).cut && !step(true, 60000).cut && !step(true, 150000).cut);
    CHECK(!step(false, 0).cut && !step(true, 60000).cut);
    CHECK(!step(true, kCutMc - 1).cut);
    Decision d = step(true, kCutMc - 1);
    CHECK(d.stop == Stop::SocHot && !d.cut && d.next_ms == 100u);
    CHECK(!step(true, kCutMc).cut && step(true, kCutMc).cut);
    CHECK(step(true, 50000).cut); /* it stays decided */
}

static void conversions() {
    /* The same integer arithmetic as Linux's, worked out by hand. */
    CHECK(lvts_mc(16384u, 50u) == 25000);
    CHECK(lvts_mc(0x1FFFFu & 0xFFFFu, 50u) < -700000);
    CHECK(lvts_mc(14000u, 60u) ==
          282500 - 215760); /* 14000 * 252500 / 16384 = 215759.3, rounded down when negative */
    CHECK(lvts_mc(14000u, 60u) - lvts_mc(14000u, 40u) == 10000);
    for (uint32_t golden = 1u; golden <= kGoldenMax; ++golden) /* not knowing it never reads cooler */
        CHECK(lvts_mc(12000u, kGoldenMax) >= lvts_mc(12000u, golden));
    CHECK(!plausible_mc(lvts_mc(1u, 50u)) && !plausible_mc(lvts_mc(0xFFFFu, 50u)));

    int32_t mc = 0;
    CHECK(!board_mc(0u, mc) && !board_mc(4095u, mc) && !board_mc(60u, mc));
    CHECK(board_mc(2457u, mc) && mc > 24900 && mc < 25100); /* 900 mV: both resistors are 100 kOhm */
    /* 50 C: 33195 Ohm, 448.6 mV */
    CHECK(board_mc(1225u, mc) && mc > 49800 && mc < 50200);
    int32_t before = -1;
    for (uint32_t raw = 4000u; raw > 130u; --raw) { /* hotter with every step down */
        if (!board_mc(raw, mc)) continue;
        CHECK(mc >= before && mc <= 125000);
        before = mc;
    }
    CHECK(before > 120000);

    CHECK(battery_mv(0x7FFFu) == 6299 && battery_mv(0x8000u | 20000u) == 3845 &&
          !plausible_mv(battery_mv(0u)));
    CHECK(gauge_ma(0u) == 0 && gauge_ma(1000u) == 610 && gauge_ma(static_cast<uint16_t>(-1000)) == -610);
    CHECK(gauge_uah(0xFFFFFF00u, 0x100u) == 43 && gauge_uah(1000u, 0u) == -85);
    CHECK(battery_percent(4400, 0) == 100u && battery_percent(3500, 0) == 0u &&
          battery_percent(3806, 0) == 50u);
    CHECK(battery_percent(3690, -1000) == 50u); /* 116 mV more without the load */
}

static void handover() {
    /* Made with thermal_handover.py's record(50, {...}, 1): see test_mt6893_safety.py, which checks both sides. */
    uint8_t r[kHandoverBytes] = {};
    Handover h;
    CHECK(read_handover(r, 0u, h) != nullptr && h.golden == 0u);
    CHECK(read_handover(r, sizeof(r), h) != nullptr);
    const auto seal = [&] {
        const uint32_t crc = record_crc(r, 52u);
        for (uint32_t i = 0u; i < 4u; ++i)
            r[52u + i] = static_cast<uint8_t>(crc >> (8u * i));
    };
    const uint8_t head[12] = {0x4D, 0x36, 0x54, 0x48, 1, 0, 56, 0, 50, 17, 0x9A, 0x01};
    std::memcpy(r, head, sizeof(head));
    for (uint32_t i = 12u; i < 46u; i += 2u) {
        r[i] = 0xFFu;
        r[i + 1u] = 0x7Fu;
    }
    r[12] = 0xF4u; /* 50.0 C */
    r[13] = 0x01u;
    seal();
    CHECK(read_handover(r, sizeof(r), h) == nullptr && h.golden == 50u && h.board_mc == 41000);
    CHECK(h.sensor_mc[0] == 50000 && h.sensor_mc[1] == kUnknownMc && h.sensor_mc[16] == kUnknownMc);
    CHECK(read_handover(r, sizeof(r) - 1u, h) != nullptr && h.golden == 0u);
    for (uint32_t bit = 0u; bit < 8u * sizeof(r); ++bit) {
        r[bit / 8u] ^= static_cast<uint8_t>(1u << (bit % 8u));
        CHECK(read_handover(r, sizeof(r), h) != nullptr && h.golden == 0u);
        r[bit / 8u] ^= static_cast<uint8_t>(1u << (bit % 8u));
    }
    for (const uint8_t golden : {0, 62, 255}) {
        r[8] = golden;
        seal();
        CHECK(read_handover(r, sizeof(r), h) != nullptr && h.golden == 0u);
    }
}

static void fan() {
    CHECK(board_duty(0) == 77u && board_duty(42000) == 77u && board_duty(44000) == 166u);
    CHECK(board_duty(46000) == 255u && board_duty(90000) == 255u);
    CHECK(soc_duty(65000) == 77u && soc_duty(85000) == 255u && soc_duty(200000) == 255u &&
          soc_duty(-40000) == 77u);

    Run r;
    r.go(5.0);
    CHECK(r.last.duty == 255u && r.last.fan_forced); /* until the sensors have proved themselves */
    r.go(60.0);
    CHECK(r.last.duty == 77u && !r.last.fan_forced);
    r.go(2.0, [](Sample &s, double) { s.soc_mc = 85000; });
    CHECK(r.last.duty == 255u); /* up at once */
    r.go(4.0);
    CHECK(r.last.duty == 255u);
    r.go(5.0);
    CHECK(r.last.duty >= 205u && r.last.duty < 255u); /* down in steps */
    r.go(60.0);

    /* One missing answer is nothing. Three seconds of them are. */
    r.go(1.0, [](Sample &s, double) { s.soc_ok = s.soc_exact = false; });
    r.go(3.0);
    CHECK(r.last.duty == 77u);
    for (int which = 0; which < 2; ++which) {
        r.go(5.0, [which](Sample &s, double) { (which ? s.soc_ok : s.board_ok) = false; });
        CHECK(r.last.duty == 255u && r.last.fan_forced && r.last.stop == Stop::None);
        r.go(5.0);
        CHECK(r.last.duty == 255u); /* not trusted again yet */
        r.go(90.0);
        CHECK(r.last.duty == 77u);
    }
    { /* Linux's record vouches for the first readings, but only as long as there are any */
        Run q({}, 1000u, kDutyQuiet);
        q.go(1.0);
        CHECK(q.last.duty == 77u && !q.last.fan_forced);
        q.go(4.0, [](Sample &s, double) { s.soc_ok = false; });
        CHECK(q.last.duty == 255u && q.last.fan_forced);
        q.go(5.0);
        CHECK(q.last.duty == 255u); /* from now on as without the record */
        for (int what = 0; what < 4; ++what) {
            Run bad({}, 1000u, kDutyQuiet);
            bad.go(1.0, [what](Sample &s, double) {
                if (what == 0) s.soc_ok = false;
                if (what == 1) s.board_ok = false;
                if (what == 2) s.soc_exact = false;
                if (what == 3) s.soc_mc = 85000;
            });
            CHECK(bad.last.duty == 255u);
        }
    }
    /* Doubtful calibration: full speed for as long as it lasts. */
    r.go(600.0, [](Sample &s, double) { s.soc_exact = false; });
    CHECK(r.last.duty == 255u && r.last.stop == Stop::None);
}

static void heat() {
    {
        Run r;
        CHECK(r.go(86400.0) < 0.0); /* a healthy day */
    }
    { /* 4 C a second, as the big cores do under full load: stops before Linux's 110 C */
        Run r;
        r.go(60.0);
        double t =
            r.go(60.0, [](Sample &s, double at) { s.soc_mc = 45000 + static_cast<int32_t>(at * 4000.0); });
        CHECK(r.last.stop == Stop::SocHot && 45.0 + 4.0 * t < 107.0 && r.last.duty == 255u);
        r.now += 1000u;
        r.go(1.0); /* stays, although it is cool again */
        CHECK(r.last.stop == Stop::SocHot && r.last.duty == 255u && r.last.next_ms == 250u);
    }
    { /* a single wrong value is not enough, whatever follows after a gap is */
        Run r;
        r.go(30.0);
        CHECK(r.go(60.0, [](Sample &s, double at) {
            if (at >= 5.0 && at < 5.1) s.soc_mc = 149000;
        }) < 0.0);
        int n = 0;
        CHECK(r.go(5.0, [&](Sample &s, double) {
            ++n;
            if (n == 1 || n == 4)
                s.soc_mc = 106000;
            else
                s.soc_ok = false;
        }) >= 0.0);
        CHECK(r.last.stop == Stop::SocHot);
    }
    {
        Run r;
        r.go(30.0);
        const double t = r.go(60.0, [](Sample &s, double at) {
            s.soc_mc = 96000;
            if (at > 2.0) s.soc_ok = false;
        });
        CHECK(r.last.stop == Stop::SocLostHot && t >= 4.0 && t < 7.0);
    }
    {
        Run r;
        CHECK(r.go(3600.0, [](Sample &s, double) { s.soc_ok = false; }) <
              0.0); /* the board's sensor is left */
        CHECK(r.last.duty == 255u);
        CHECK(r.go(60.0, [](Sample &s, double) {
            s.soc_ok = false;
            s.board_mc = 61000;
        }) >= 0.0);
        CHECK(r.last.stop == Stop::BoardHot);
    }
    {
        Run r;
        CHECK(r.go(3600.0, [](Sample &s, double) { s.board_mc = 69000; }) < 0.0);
        CHECK(r.go(10.0, [](Sample &s, double) { s.board_mc = 70000; }) >= 0.0 &&
              r.last.stop == Stop::BoardHot);
    }
    for (const uint32_t start : {0u, 1000u, 0xFFFFFF00u}) { /* the clock may wrap */
        Run r({}, start);
        const double t = r.go(600.0, [](Sample &s, double) { s.soc_ok = s.board_ok = false; });
        CHECK(r.last.stop == Stop::NoSensor && t >= 120.0 && t < 122.0 && r.last.duty == 255u);
    }
    const Limits l = limits_from(80, 3600);
    CHECK(l.soc_off_mc == 80000 && l.low_mv == 3600);
    CHECK(limits_from(0, 0).soc_off_mc == 105000 && limits_from(0, 0).low_mv == 3450);
    CHECK(limits_from(500, 100).soc_off_mc == 110000 && limits_from(500, 100).low_mv == 3350);
    CHECK(limits_from(-5, 9999).soc_off_mc == 70000 && limits_from(-5, 9999).low_mv == 3800);
}

static void battery() {
    { /* sagging by 1 mV a second */
        Run r;
        const double t = r.go(3600.0, [](Sample &s, double at) { s.mv = 3600 - static_cast<int32_t>(at); });
        CHECK(r.last.stop == Stop::BatteryLow && t > 150.0 && t < 160.0 && r.last.average_mv >= 3440);
        CHECK(r.last.duty == 255u);
    }
    { /* dips: 2 seconds in 20 down to 3.31 V */
        Run r;
        CHECK(r.go(600.0, [](Sample &s, double at) { s.mv = static_cast<int>(at) % 20 < 2 ? 3310 : 3560; }) <
              0.0);
    }
    { /* but a load that comes back all the time counts as what it is */
        Run r;
        CHECK(r.go(600.0, [](Sample &s, double at) { s.mv = static_cast<int>(at) % 2 ? 3350 : 3500; }) >=
              0.0);
        CHECK(r.last.stop == Stop::BatteryLow);
    }
    { /* below the limit while it is being charged: wait; much lower: do not */
        Run r;
        CHECK(r.go(600.0, [](Sample &s, double) {
            s.mv = 3400;
            s.ma = 800;
        }) < 0.0);
        CHECK(r.go(20.0, [](Sample &s, double) {
            s.mv = 3290;
            s.ma = 800;
        }) >= 0.0);
        CHECK(r.last.stop == Stop::BatteryFlat);
    }
    { /* without a current it cannot be known to charge */
        Run r;
        CHECK(r.go(60.0, [](Sample &s, double) {
            s.mv = 3400;
            s.ma = 800;
            s.ma_ok = false;
        }) >= 0.0);
    }
    { /* flat at once: quicker than the average */
        Run r;
        r.go(30.0);
        const double t = r.go(60.0, [](Sample &s, double) { s.mv = 3200; });
        CHECK(r.last.stop == Stop::BatteryFlat && t <= 3.5);
    }
    {
        Run r;
        CHECK(r.go(600.0, [](Sample &s, double) {
            s.mv = 4390;
            s.ma = 100;
        }) < 0.0); /* seen on Android near full */
        CHECK(r.go(60.0, [](Sample &s, double) {
            s.mv = 4390;
            s.ma = 100;
            s.second_charger_on = true;
        }) >= 0.0);
        CHECK(r.last.stop == Stop::BatteryHigh);
        Run q;
        CHECK(q.go(60.0, [](Sample &s, double) {
            s.mv = 4430;
            s.ma = 100;
        }) >= 0.0);
    }
    { /* no voltage: five minutes. A gap does not mix old values with new ones. */
        Run r;
        r.go(30.0);
        CHECK(r.go(200.0, [](Sample &s, double) { s.mv_ok = false; }) < 0.0);
        r.go(2.0, [](Sample &s, double) { s.mv = 3400; });
        CHECK(r.last.average_mv == 0);
        r.go(60.0);
        const double t = r.go(600.0, [](Sample &s, double) { s.mv_ok = false; });
        CHECK(r.last.stop == Stop::NoBattery && t > 295.0 && t < 305.0);
    }
    { /* looking four times a second does not shorten the filter */
        Run r;
        r.go(60.0);
        const double t = r.go(60.0, [](Sample &s, double) {
            s.soc_mc = 92000;
            s.mv = 3440;
        });
        CHECK(r.last.stop == Stop::BatteryLow && t > 8.0);
    }
    for (const Stop s : {Stop::SocHot, Stop::SocLostHot, Stop::BoardHot, Stop::NoSensor, Stop::BatteryLow,
                         Stop::BatteryFlat, Stop::BatteryHigh, Stop::NoBattery})
        CHECK(grace_ms(s) >= 15000u && grace_ms(s) <= 60000u && stop_name(s)[0] != '?');
}

/* Every possible one or two byte write to every address: the amplifiers can be written, and only off, and of the
 * main charger the input limit, its floor and the battery's current, and three registers of the USB-C controller; the second charger only off (mt6893_charge_test.cpp has the
 * values); the touchscreen its registers' numbers, never a command from A0 on. */
static void permissions() {
    using malum::mt6893_i2c::Bus;
    using malum::mt6893_i2c::write_allowed;
    uint32_t allowed = 0u;
    for (const Bus bus : {Bus::I2c3, Bus::I2c5, Bus::I2c7, Bus::I2c0})
        for (uint32_t address = 0u; address < 128u; ++address)
            for (uint32_t reg = 0u; reg < 256u; ++reg)
                for (uint32_t value = 0u; value < 256u; ++value) {
                    const uint8_t data[4] = {static_cast<uint8_t>(reg), static_cast<uint8_t>(value), 0u, 0u};
                    for (uint32_t length = 1u; length <= 3u; ++length) {
                        if (!write_allowed(bus, static_cast<uint8_t>(address), data, length)) continue;
                        /* USB Power Delivery: mt6893_pd_test.cpp has these. 0x2F = 0 and a sink's or a source's resistors are older. */
                        if (bus == Bus::I2c5 &&
                            ((address == 0x34u && length == 2u &&
                              malum::mt6893_pd::charger_write_allowed(data[0], data[1])) ||
                             (address == 0x4Eu && malum::mt6893_pd::port_write_allowed(data, length) &&
                              !(reg == 0x2Fu && value == 0u) && !(reg == 0x1Au && value != 0x0Fu))))
                            continue;
                        ++allowed;
                        if (bus == Bus::I2c5 && address == 0x34u && length == 2u &&
                            (reg == 0x13u || reg == 0x17u ||
                             (reg == 0x16u && (value == 0x0Bu || value == 0x4Fu)) ||
                             (reg == 0x11u && value == 0u) || (reg == 0x1Au && (value & 15u) == 0u) ||
                             (reg == 0x1Du && (value == 0x52u || value == 0xD2u))))
                            continue;
                        if (bus == Bus::I2c5 && address == 0x4Eu && length == 2u &&
                            (reg == 0x1Au || reg == 0x1Cu || reg == 0x2Fu ||
                             (reg == 0x8Fu && value == 0x7Au)))
                            continue;
                        if (bus == Bus::I2c3 && address == 0x1Au && length == 2u &&
                            ((reg == 1u && (value & 0x7Eu) == 0x0Au) ||
                             (reg == 5u && (value == 0x87u || value == 0x8Fu))))
                            continue;
                        if (bus == Bus::I2c0 && address == 0x1Au && length == 2u && reg >= 0xD0u && reg <= 0xD2u)
                            continue;
                        CHECK(bus == Bus::I2c7 && (address == 0x58u || address == 0x5Au) && reg == 1u &&
                              value == 0u);
                    }
                    if (write_allowed(bus, static_cast<uint8_t>(address), data,
                                      4u)) /* the card's supplies, the touchscreen's */
                        CHECK(bus == Bus::I2c5 && address == 0x64u &&
                              (reg == 5u || reg == 11u || (reg == 9u && (value == 0xD0u || value == 0x40u)) ||
                               (reg == 0x11u && (value & 0x4Fu) == 0x40u) ||
                               (reg == 0x15u && value == 0x8Au)));
                }
    CHECK(allowed == 2u + 41u * 2u + 2u + 11u * 4u + 4u + 19u + 5u + 2u + 6u);

    using pmic_allowed = bool (*)(uint16_t, uint16_t, uint16_t) noexcept;
    constexpr pmic_allowed pmic = malum::mt6893_pmic::write_allowed;
    struct Entry {
        uint32_t reg, mask, value;
        bool any_value;
    };
    std::vector<Entry> entries = {
        {0x0D0Au, 0x0001u, 0u, true},       {0x0D0Au, 0x0008u, 0u, true},
        {0x0D0Au, 0x0009u, 0u, true},                                           /* gauge */
        {0x1108u, 0x0001u, 0u, true},                                           /* converter */
        {0x1B48u, 0x007Fu, 0x0028u, false}, {0x1F08u, 0x0001u, 0x0001u, false}, /* GPU */
        {0x1C2Eu, 0x0001u, 0u, true},       {0x1C2Eu, 0x0002u, 0x0002u, false}, /* radios */
        {0x1C36u, 0xFFFFu, 0x00F0u, false}, {0x1C3Eu, 0xFFFFu, 0x00F0u, false},
        {0x1C1Cu, 0x0001u, 0u, true},       {0x1C1Cu, 0x0002u, 0x0002u, false},
        {0x1C24u, 0xFFFFu, 0x00F0u, false}, {0x1C2Cu, 0xFFFFu, 0x00F0u, false},
        {0x202Eu, 0x0F0Fu, 0x0400u, false}, {0x1BE2u, 0x0002u, 0u, false},
        {0x1BEAu, 0xFFFFu, 0x0060u, false}, {0x1BECu, 0xFFFFu, 0x0060u, false},
        {0x1BF2u, 0xFFFFu, 0x0060u, false}, {0x1F98u, 0x0F00u, 0x0D00u, false},
        {0x1C08u, 0x0002u, 0u, false},      {0x1C10u, 0xFFFFu, 0x0040u, false},
        {0x1C12u, 0xFFFFu, 0x0040u, false}, {0x1C18u, 0xFFFFu, 0x0040u, false},
        {0x1F9Cu, 0x0F00u, 0x0D00u, false}, {0x0032u, 0x3FF0u, 0x3FF0u, false},
        {0x003Cu, 0xFFFFu, 0x8888u, false}, /* audio codec */
        {0x003Eu, 0xFFFFu, 0x8888u, false}, {0x0040u, 0x00FFu, 0x0088u, false},
        {0x0088u, 0x0E00u, 0u, false},      {0x00DAu, 0xFFFFu, 0x0249u, false},
        {0x00DCu, 0xFFFFu, 0x0FFEu, false}, {0x00DCu, 0xFFFFu, 0x0FF8u, false},
        {0x00E0u, 0xFFFFu, 0x0001u, false}, {0x00E2u, 0xFFFFu, 0x0006u, false},
        {0x07A8u, 0x2000u, 0u, true},       {0x1C9Au, 0x0001u, 0x0001u, false},
        {0x2388u, 0x0001u, 0u, true},       {0x238Au, 0x0001u, 0u, true},
        {0x2394u, 0x0003u, 0u, false},      {0x239Au, 0xFFFFu, 0xCBA0u, false},
        {0x239Au, 0xFFFFu, 0xCBA1u, false}, {0x239Eu, 0x0002u, 0u, true},
        {0x24DEu, 0xFFFFu, 0xC800u, false}, {0x24DEu, 0xFFFFu, 0xC801u, false},
        {0x2536u, 0x0001u, 0u, true},       {0x2536u, 0x0002u, 0u, false},
        {0x2588u, 0x3000u, 0x3000u, false}, {0x2588u, 0x0F00u, 0u, false},
        {0x258Cu, 0x7000u, 0u, true},       {0x258Cu, 0x0100u, 0u, true},
        {0x258Cu, 0xFFFFu, 0xF133u, false}, {0x2590u, 0xFFFFu, 0u, false},
        {0x259Cu, 0xFFFFu, 0u, false},      {0x259Cu, 0xFFFFu, 0x0087u, false},
        {0x259Eu, 0x0380u, 0x0080u, false}, {0x25A0u, 0x00C3u, 0u, false},
        {0x25A0u, 0x0100u, 0u, true},       {0x2608u, 0xFFFFu, 0u, false},
        {0x1D08u, 0x0001u, 0x0001u, false}, {0x1C64u, 0x0001u, 0x0001u, false}, /* USB PHY */
        {0x1C40u, 0x0001u, 0x0001u, false}};
    const auto values = [&](uint32_t reg, uint32_t mask, std::initializer_list<uint32_t> list) {
        for (const uint32_t value : list)
            entries.push_back({reg, mask, value, false});
    };
    values(0x239Eu, 0xFFFDu, {0u, 1u, 4u, 9u});
    values(0x2588u, 0xFFFFu, {0x3000u, 0x30C0u, 0x30F0u, 0x30FFu, 0x32FFu, 0x3AFFu});
    values(0x258Au, 0xFFFFu, {0u, 0x0Cu, 0x3Cu, 0xFCu, 0x77CFu, 0x77C3u, 0x7703u});
    values(0x259Au, 0xFFFFu, {0x0C00u, 0x0E00u, 0x0E01u, 0x0C01u, 0x0201u});
    for (uint32_t n = 0u; n < 16u; ++n)
        values(0x259Au, 0xFFFFu, {0x0200u + n * 0x1000u});
    for (uint32_t n = 0u; n < 64u; ++n)
        values(0x258Au, 0xFFFFu, {0x00FFu + n / 8u * 0x1000u + n % 8u * 0x0100u});
    for (uint32_t index = 18u; index < 32u; ++index) /* 0 would be the loudest */
        for (const uint32_t mask : {0x0F9Fu, 0xFFFFu})
            values(0x260Cu, mask, {index * 129u});
    const std::pair<uint32_t, uint32_t> any_bits[] = {
        {0x230Cu, 0x66u}, {0x2396u, 0xFDu}, {0x25A2u, 0x11u}, {0x25A4u, 0x15u}};
    for (const auto &[reg, bits] : any_bits)
        for (uint32_t mask = 1u; mask < 0x100u; ++mask)
            if ((mask & ~bits) == 0u) entries.push_back({reg, mask, 0u, true});
    /* The microphone. */
    for (const auto &[reg, mask, value] :
         std::initializer_list<std::array<uint32_t, 3>>{{0x0088u, 0xE000u, 0u},
                                                        {0x008Eu, 0x0003u, 0u},
                                                        {0x00E0u, 0xFFFFu, 0x0200u},
                                                        {0x00E2u, 0xFFFFu, 0x0E00u},
                                                        {0x00E6u, 0xFFFFu, 0x0009u},
                                                        {0x00E8u, 0xFFFFu, 0x003Fu},
                                                        {0x238Eu, 0x0002u, 0u},
                                                        {0x23CAu, 0xFFFFu, 0x0210u},
                                                        {0x23E0u, 0xFFF7u, 0x2060u},
                                                        {0x23E0u, 0xFFF7u, 0x2061u},
                                                        {0x23E0u, 0xFFF7u, 0x2062u},
                                                        {0x23E2u, 0xFFFFu, 0x0100u},
                                                        {0x23E8u, 0xFF00u, 0x3000u},
                                                        {0x23E8u, 0xFF00u, 0x3800u},
                                                        {0x23E8u, 0xFF00u, 0x3900u},
                                                        {0x23FAu, 0x000Fu, 0u},
                                                        {0x2508u, 0x00C0u, 0x0040u},
                                                        {0x2508u, 0x6000u, 0x4000u},
                                                        {0x2508u, 0x0700u, 0x0400u},
                                                        {0x2512u, 0x0018u, 0u},
                                                        {0x2512u, 0x0006u, 0u},
                                                        {0x2512u, 0x0060u, 0u},
                                                        {0x2512u, 0x0060u, 0x0020u},
                                                        {0x2524u, 0xFFFFu, 0x0004u},
                                                        {0x2526u, 0xFFFFu, 0u},
                                                        {0x2526u, 0xFFFFu, 0x0020u},
                                                        /* The jack. */
                                                        {0x24E2u, 0x0001u, 0x0001u},
                                                        {0x2528u, 0x3070u, 0u},
                                                        {0x2528u, 0x3004u, 0x3004u},
                                                        {0x252Cu, 0x008Fu, 0x008Fu},
                                                        {0x252Eu, 0xFFFFu, 0u},
                                                        {0x2530u, 0x0004u, 0x0004u},
                                                        {0x2532u, 0x0100u, 0x0100u},
                                                        {0x2532u, 0x0003u, 0x0003u},
                                                        {0x268Au, 0x1000u, 0u},
                                                        {0x2334u, 0xFFFFu, 0x0060u},
                                                        {0x26ACu, 0x0500u, 0x0500u},
                                                        {0x26ACu, 0x0500u, 0u},
                                                        {0x268Au, 0x0001u, 0u},
                                                        {0x268Au, 0x0400u, 0u},
                                                        {0x252Cu, 0x1800u, 0u},
                                                        {0x268Cu, 0xFFFFu, 0x0067u},
                                                        {0x268Eu, 0xFFFFu, 0x04FFu},
                                                        {0x2690u, 0xFFFFu, 0x04FFu},
                                                        {0x2692u, 0xFFFFu, 0x81F0u},
                                                        {0x2694u, 0xFFFFu, 0x0041u},
                                                        {0x2698u, 0xFFFFu, 0x0800u},
                                                        {0x269Au, 0xFFFFu, 0x0800u},
                                                        {0x269Eu, 0xFFFFu, 0x0020u},
                                                        {0x26A0u, 0xFFFFu, 0x0044u},
                                                        {0x26A4u, 0xF0FFu, 0x5035u},
                                                        {0x26A6u, 0xFFFFu, 0x000Eu},
                                                        {0x26ACu, 0x7000u, 0x1000u},
                                                        {0x26AEu, 0xFFFFu, 0x0027u},
                                                        {0x26B0u, 0xFFFFu, 0x0100u}})
        entries.push_back({reg, mask, value, false});
    for (const auto &[reg, mask] : std::initializer_list<std::array<uint32_t, 2>>{{0x238Eu, 1u},
                                                                                  {0x2508u, 1u},
                                                                                  {0x2508u, 2u},
                                                                                  {0x2508u, 4u},
                                                                                  {0x2508u, 0x1000u},
                                                                                  {0x2512u, 1u},
                                                                                  {0x2526u, 1u},
                                                                                  {0x2320u, 2u},
                                                                                  {0x268Au, 0x40u},
                                                                                  {0x268Au, 2u}})
        entries.push_back({reg, mask, 0u, true});
    /* Two phases, with and without the test pattern on each lane: too many for a list, so `value` is 0 here. */
    constexpr uint32_t kPhases = 0x23E4u;
    values(kPhases, 0xFFFFu, {0u});
    std::map<uint32_t, std::vector<Entry>> listed;
    for (const Entry &e : entries)
        listed[e.reg].push_back(e);
    const auto expected = [&](uint32_t reg, uint32_t mask, uint32_t value) {
        const auto at = listed.find(reg);
        if (at == listed.end()) return false;
        if (reg == kPhases) return mask == 0xFFFFu && value % 128u < 43u && value / 256u % 128u < 43u;
        for (const Entry &e : at->second)
            if (e.mask == mask && (e.any_value ? (value & ~mask) == 0u : value == e.value)) return true;
        return false;
    };
    static constexpr uint16_t kValues[] = {0u,      1u,    2u,     3u,     8u,     9u,      0x28u,   0x35u,
                                           0x40u,   0x60u, 0xF0u,  0x400u, 0x500u, 0xD00u,  0xF00u,  0xF0Fu,
                                           0xFFFFu, 0x88u, 0x100u, 0x249u, 0x912u, 0x2000u, 0x3AFFu, 0x8888u};
    /* Every register and mask of one bit or of all bits; then every mask, and every value, of the listed registers. */
    uint32_t wrong = 0u;
    const auto check = [&](uint32_t reg, uint32_t mask, uint32_t value) {
        wrong += pmic(static_cast<uint16_t>(reg), static_cast<uint16_t>(mask),
                      static_cast<uint16_t>(value)) != expected(reg, mask, value);
    };
    for (uint32_t reg = 0u; reg < 0x10000u; ++reg)
        for (const uint16_t value : kValues) {
            for (uint32_t bit = 0u; bit < 16u; ++bit)
                check(reg, 1u << bit, value);
            check(reg, 0xFFFFu, value);
        }
    for (const auto &[reg, list] : listed) {
        std::set<uint32_t> masks;
        for (const Entry &e : list)
            masks.insert(e.mask);
        for (uint32_t x = 0u; x < 0x10000u; ++x) {
            for (const uint16_t value : kValues)
                check(reg, x, value); /* also the set and clear registers with a part of the mask */
            for (const uint32_t mask : masks)
                check(reg, mask, x);
        }
    }
    CHECK(wrong == 0u);
    CHECK(!pmic(0x0D0Au, 0u, 0u) && !pmic(0x0D0Au, 0xFFFFu, 0u) && !pmic(0x0D0Au, 1u, 8u));
    for (uint32_t value = 0u; value < 0x10000u; ++value) /* the GPU's memories: one voltage */
        CHECK(pmic(0x1B48u, 0x7Fu, static_cast<uint16_t>(value)) == (value == 0x28u) &&
              !pmic(0x1B48u, 0xFFu, static_cast<uint16_t>(value)));
}

/* malum_load: what ends it. */
static void load() {
    using malum::mt6893_load::must_end;
    const Reading good = {true, false, true, true, true, 80000, 50000, 3900, -3000, {}, {}, 255u, 10000u, 0u};
    CHECK(must_end(good, 10900u) == nullptr && must_end(good, 13001u) != nullptr);
    const auto ends = [&](const std::function<void(Reading &)> &change) {
        Reading r = good;
        change(r);
        return must_end(r, 10000u) != nullptr;
    };
    CHECK(ends([](Reading &r) { r.protects = false; }) && ends([](Reading &r) { r.stopping = true; }));
    CHECK(ends([](Reading &r) { r.soc_ok = false; }) && ends([](Reading &r) { r.board_ok = false; }));
    CHECK(ends([](Reading &r) { r.exact = false; }) && ends([](Reading &r) { r.soc_mc = 95000; }));
    CHECK(ends([](Reading &r) { r.board_mc = 60000; }) && !ends([](Reading &r) { r.soc_mc = 94999; }));
    CHECK(must_end(Reading{}, 0u) != nullptr); /* before the first sample */
    CHECK(malum::mt6893_load::kChipStopMc < Limits{}.soc_off_mc &&
          malum::mt6893_load::kBoardStopMc < kBoardOffMc);
    using malum::mt6893_load::core_of;
    CHECK(core_of(0x81000700u) == 7u && core_of(0x80000003u) == 3u && core_of(0x81000000u) == 0u);
}

int main() {
    clocks_up();
    busy_fan();
    cut();
    load();
    conversions();
    handover();
    fan();
    heat();
    battery();
    permissions();
    if (g_failures == 0) std::puts("mt6893 safety rules: ok");
    return g_failures != 0;
}
