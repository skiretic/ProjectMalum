// SPDX-License-Identifier: MIT
/* Host unit test of the Retroid Pocket 4 Pro's backlight: levels, numbers, and which registers are written when. */
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <utility>
#include <vector>

#include "mt6893_backlight_proto.hpp"

using namespace malum::mt6893_backlight;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

struct Write {
    char block;
    uint32_t at, value;
    bool operator==(const Write &) const = default;
};
struct Hardware {
    std::vector<Write> writes;
    struct Block {
        Hardware *owner;
        char name;
        mutable std::map<uint32_t, uint32_t> values;
        uint32_t rd32(uint32_t at) const { return values[at]; }
        void wr32(uint32_t at, uint32_t value) const {
            values[at] = value;
            owner->writes.push_back({name, at, value});
        }
    } pwm{this, 'p', {}}, gpio{this, 'g', {}};
    Backlight<Block> light;

    /* As the loader's console shows them: enable 1, duty register 0xf003ff at level 60 and 0x3ff at level 0. */
    explicit Hardware(uint32_t duty, uint32_t mode = 1u) {
        pwm.values = {{kPwmEnable, 1u}, {kPwmDuty, duty << 16 | 0x3FFu}};
        gpio.values = {{0x350u, 0x11111110u | mode}, {0x10u, 0x3u}, {0x110u, 0x103u}};
    }
    bool start(uint32_t floor = kDefaultFloor) { return light.start(&pwm, &gpio, floor); }
    std::vector<Write> take() { return std::exchange(writes, {}); }
};
static std::vector<Write> duty(uint32_t high) {
    return {{'p', 0x1Cu, high << 16 | 0x3FFu}, {'p', 0x0Cu, 1u}, {'p', 0x0Cu, 0u}};
}

static void test_levels() {
    CHECK(duty_of(0u) == 0u && duty_of(kMaxCentinits) == kFullDuty && duty_of(99999u) == kFullDuty);
    for (uint32_t d = 0u; d <= kFullDuty; ++d)
        CHECK(duty_of(centinits_of(d)) == d);
    CHECK(duty_of(15000u) == duty_of_level(60u)); /* macOS's first level is the loader's */
}

static void test_start_changes_nothing() {
    Hardware h(0xF0u);
    CHECK(h.start() && h.light.duty() == 0xF0u && h.light.centinits() == 14991u);
    h.light.set(h.light.centinits());
    h.light.power(true);
    CHECK(h.take().empty());
    h.light.set(15000u); /* another value, the same light */
    CHECK(h.take().empty() && h.light.centinits() == 15000u);

    Hardware dim(8u); /* below the floor: the floor again is no order */
    CHECK(dim.start() && dim.light.centinits() == dim.light.floor_centinits());
    dim.light.set(dim.light.centinits());
    CHECK(dim.take().empty() && dim.light.duty() == 8u);

    Hardware off(0xF0u), other(0xF0u), pin(0xF0u, 3u);
    off.pwm.values[kPwmEnable] = 0u;
    other.pwm.values[kPwmDuty] = 0x00F001FFu;
    CHECK(!off.start() && !other.start() && !pin.start() && off.writes.empty() && other.writes.empty() && pin.writes.empty());
}

static void test_set() {
    Hardware h(0xF0u);
    CHECK(h.start());
    h.light.set(kMaxCentinits);
    CHECK(h.take() == duty(0x3FFu));
    h.light.set(0u); /* never dark by the slider */
    CHECK(h.take() == duty(32u) && h.light.centinits() == h.light.floor_centinits());
    Hardware lowest(0xF0u), highest(0xF0u);
    CHECK(lowest.start(0u) && lowest.light.floor_centinits() == centinits_of(4u));
    CHECK(highest.start(200u) && highest.light.floor_centinits() == centinits_of(0xF0u));
}

static void test_sleep() {
    Hardware h(0xF0u);
    CHECK(h.start());
    h.light.power(false);
    std::vector<Write> dark = {{'g', 0x110u, 0x003u}, {'g', 0x10u, 0x103u}, {'g', 0x350u, 0x11111110u}};
    for (const Write &w : duty(0u))
        dark.push_back(w);
    CHECK(h.take() == dark);
    h.light.power(false);
    h.light.set(20000u); /* for later */
    CHECK(h.take().empty() && h.light.duty() == 0u);
    h.light.power(true);
    std::vector<Write> lit = duty(duty_of(20000u));
    lit.push_back({'g', 0x350u, 0x11111111u});
    CHECK(h.take() == lit);

    h.light.power(false);
    h.take();
    h.light.show(); /* a panic while the display sleeps */
    CHECK(h.take() == lit);
    h.light.show();
    CHECK(h.take().empty());
}

static void test_left_dark() {
    Hardware h(0u, 0u); /* Linux at level 0: duty 0, and the pin is not the PWM's */
    CHECK(h.start() && h.light.duty() == 0u);
    h.light.set(h.light.centinits());
    CHECK(h.take().empty());
    h.light.set(15000u);
    std::vector<Write> lit = duty(0xF0u);
    lit.push_back({'g', 0x350u, 0x11111111u});
    CHECK(h.take() == lit);
}

static uint64_t bits(double value) { return std::bit_cast<uint64_t>(value); }

static void test_numbers() {
    CHECK(centinits_of_double(bits(150.0)) == 15000u && centinits_of_double(bits(639.0)) == kMaxCentinits);
    CHECK(centinits_of_double(bits(static_cast<double>(19.99f))) == 1998u); /* the float is a little less */
    CHECK(centinits_of_double(bits(1.0)) == 100u && centinits_of_double(bits(0.5)) == 50u);
    CHECK(centinits_of_double(bits(std::nextafter(100.0, 101.0))) == 10000u);
    for (const double none : {100.0, 0.0, -0.0, -1.0, -150.0, 1e-300, std::numeric_limits<double>::infinity(),
                              std::numeric_limits<double>::quiet_NaN()})
        CHECK(centinits_of_double(bits(none)) == 0u);
    for (const double much : {700.0, 65535.0, 65536.0, 1e300})
        CHECK(centinits_of_double(bits(much)) == kMaxCentinits);
    for (uint32_t c = 1u; c <= kMaxCentinits; ++c) {
        const double nits = c / 100.0;
        const uint32_t back = centinits_of_double(bits(nits));
        CHECK(back == c || back + 1u == c || (c == 10000u && back == 0u));
        const float f = std::bit_cast<float>(float_of_centinits(c));
        CHECK(f <= nits && f > nits * (1.0 - 1e-6));
    }
    CHECK(float_of_centinits(0u) == 0u && std::bit_cast<float>(float_of_centinits(100u)) == 1.0f);
}

int main() {
    test_levels();
    test_start_changes_nothing();
    test_set();
    test_sleep();
    test_left_dark();
    test_numbers();
    std::puts("mt6893_backlight_test: PASS");
    return 0;
}
