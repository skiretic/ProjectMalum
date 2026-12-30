// SPDX-License-Identifier: MIT
/* Host unit test of the Retroid Pocket 4 Pro's power key: which presses count, and what macOS gets. */
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "mt6893_power_key_policy.hpp"

using namespace malum::mt6893_power_key;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

/* Values read on the device: 0x6 with the key up. */
constexpr uint16_t kUp = 0x6u, kDown = 0x4u;

static void read(Key &key, uint16_t first, uint16_t again) {
    if (key.suspects(first) && key.suspects(again)) key.confirm(again);
}

static void test_key() {
    Key key;
    CHECK(!key.pressed());
    read(key, kDown, kDown); /* held since before macOS */
    CHECK(!key.pressed());
    read(key, kUp, kUp);
    CHECK(!key.pressed());
    read(key, kDown, kUp); /* one bad read */
    CHECK(!key.pressed());
    read(key, kDown, kDown);
    CHECK(key.pressed());
    read(key, kUp, kDown);
    CHECK(key.pressed());
    key.lost();
    CHECK(!key.pressed());
    read(key, kUp, kUp);
    read(key, 0x2u, 0x2u); /* another bit of the register says nothing about this key */
    CHECK(!key.pressed());
    read(key, 0x0u, 0x0u);
    CHECK(key.pressed());
}

/* The times at which the key goes down for macOS. `held` from 1000 ms on; the screen comes on at `lit`. */
static std::vector<uint32_t> downs(uint32_t mode, uint32_t held, uint32_t lit, uint32_t *longest = nullptr) {
    Sender sender(mode);
    std::vector<uint32_t> at;
    bool was = false;
    uint32_t since = 0u;
    if (longest) *longest = 0u;
    for (uint32_t now = 0u; now < 20000u; now += kStepMs) {
        const bool down = sender.step(now, now >= 1000u && now < 1000u + held, now < lit);
        if (down && !was) at.push_back(now), since = now;
        if (longest && down && now + kStepMs - since > *longest) *longest = now + kStepMs - since;
        was = down;
    }
    CHECK(!was);
    return at;
}

static void test_sender() {
    uint32_t longest = 0u;
    CHECK(downs(kWakeOnly, 100u, 0u).empty()); /* the screen is on: nothing */
    CHECK(downs(kWakeOnly, 100u, 1300u, &longest).size() == 1u);
    CHECK(longest == kStepMs);
    CHECK(downs(kWakeOnly, 5000u, 1300u, &longest).size() == 1u); /* a long press is a tap, too */
    CHECK(longest == kStepMs);
    CHECK(downs(kWakeOnly, 100u, 3000u).size() == 2u); /* macOS did not hear the first one */
    CHECK(downs(kWakeOnly, 100u, ~0u).size() == 1u + kRepeats);
    CHECK(downs(kWakeOnly, 0u, ~0u).empty());
    CHECK(downs(kMac, 100u, 0u, &longest).size() == 1u);
    CHECK(downs(kMac, 2000u, 0u, &longest).size() == 1u);
    CHECK(longest == 2000u);                    /* macOS measures the length itself */
    CHECK(downs(kMac, 100u, ~0u).size() == 1u); /* no repeats: a second press could mean "off" */

    Sender sender(kWakeOnly); /* pressed with the screen on, which then goes off: that is no wish for light */
    CHECK(!sender.step(0u, true, false));
    CHECK(!sender.step(40u, true, true));
    CHECK(!sender.step(5000u, false, true));
    CHECK(sender.step(6000u, true, true));
}

int main() {
    test_key();
    test_sender();
    std::puts("mt6893_power_key_test: ok");
}
