// SPDX-License-Identifier: MIT
/* The Retroid Pocket 4 Pro's power key as a HID device. It is behind the MT6359 power chip, whose status register says whether it is
 * held; a thread looks at that every 40 ms. Nothing is written: the chip's own answer to a long press, which cuts the power, stays.
 *
 * Boot-args: malum_power_key=1 wakes the screen and does nothing while it is on. malum_power_key=2 reports every press as a Mac's power
 * key (Consumer page, Power), as Apple's own virtual machine does; loginwindow decides what that means, and a long press asks
 * about shutting down. malum_power_key_log=1 prints the presses.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/input/keyboard/mtk-pmic-keys.c. No code taken. */

#include "mt6893_power_key.hpp"

#include "mt6893_display.hpp"
#include "mt6893_hid.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_power_key_policy.hpp"
#include "mt6893_screen_off.hpp"
#include "mt6893_touch.hpp"

namespace malum::mt6893_power_key {
namespace {

constexpr uint16_t kTestKey = 1u << 10; /* QEMU: a bit of the simulated keypad, 0 while pressed */
constexpr uint32_t kBusMs = 5u, kMaxErrors = 25u;

constexpr uint8_t kShiftDescriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,             /* Generic Desktop, Keyboard, application */
    0x05, 0x07, 0x09, 0xE1, 0x15, 0x00, 0x25, 0x01, /*   left Shift */
    0x75, 0x01, 0x95, 0x01, 0x81, 0x02,             /*   one bit */
    0x95, 0x07, 0x81, 0x03, 0xC0,                   /*   7 bits unused */
};
constexpr uint8_t kPowerDescriptor[] = {
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, /* Consumer, Consumer Control, application */
    0x09, 0x30, 0x15, 0x00, 0x25, 0x01, /*   Power */
    0x75, 0x01, 0x95, 0x01, 0x81, 0x02, /*   one bit */
    0x95, 0x07, 0x81, 0x03, 0xC0,       /*   7 bits unused */
};

struct State {
    IOService *provider;
    bool test_source;
    uint32_t mode;
    mt6893_hid::Device device;
};
State *g;

bool read(uint16_t &status) noexcept {
    if (g->test_source) {
        status = (mt6893_touch::test_keys() & kTestKey) != 0u ? kReleased : 0u;
        return true;
    }
    return mt6893_pmic::Session(kBusMs).read(kStatus, status);
}

void thread(void *) noexcept {
    const bool log = mt6893_hid::number_arg("malum_power_key_log", 0) != 0;
    uint16_t status = 0u;
    const bool answers = read(status);
    klog("[MT6893-POWERKEY] power chip %s, status %#x: the key is %s\n",
         answers ? "answers" : "DOES NOT ANSWER YET", status,
         (status & kReleased) != 0u ? "up" : "down or unknown");
    if (!mt6893_hid::publish(g->device, g->provider)) {
        klog("[MT6893-POWERKEY] could not publish the HID device\n");
        return;
    }
    klog("[MT6893-POWERKEY] published: %s\n", g->mode == kMac ? "a Mac's power key" : "wakes the screen");
    Key key;
    Sender sender(g->mode);
    uint32_t errors = 0u, repeats = 0u;
    const uint64_t start = now_usec();
    for (bool was = false;;) {
        kpi_IOSleep(kStepMs);
        if (!read(status)) {
            if (++errors == kMaxErrors) {
                klog("[MT6893-POWERKEY] the power chip does not answer\n");
                key.lost();
            }
        } else {
            errors = 0u;
            if (key.suspects(status)) {
                kpi_IOSleep(kConfirmMs);
                uint16_t again = 0u;
                if (read(again) && key.suspects(again)) key.confirm(again);
            }
        }
        const bool pressed = key.pressed(), dark = !mt6893_display::is_on();
        if (log && pressed != was)
            klog("[MT6893-POWERKEY] %s, the screen is %s\n", pressed ? "PRESSED" : "released",
                 dark ? "off" : "on");
        if (pressed && !was && dark) mt6893_screen_off::hurry();
        was = pressed;
        const uint8_t report =
            sender.step(static_cast<uint32_t>((now_usec() - start) / 1000u), pressed, dark);
        (void)mt6893_hid::deliver_change(g->device, &report);
        if (sender.repeats() != repeats) {
            repeats = sender.repeats();
            klog("[MT6893-POWERKEY] the screen is still off: once more\n");
        }
    }
}

} // namespace

void start() noexcept {
    const auto mode = static_cast<uint32_t>(mt6893_hid::number_arg("malum_power_key", 0));
    if (mode != kWakeOnly && mode != kMac) return;
    IOService *provider = mt6893_hid::find_node("/arm-io/mt6893-keys");
    const bool test_source = !provider;
    if (!provider) provider = mt6893_hid::find_node("/arm-io/mt6893-keys-test");
    if (!provider) {
        klog("[MT6893-POWERKEY] off: not in the device tree\n");
        return;
    }
    g = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    if (!g) return;
    g->provider = provider;
    g->test_source = test_source;
    g->mode = mode;
    g->device = mode == kMac
                    ? mt6893_hid::device("Retroid Pocket Power Key", kPowerDescriptor, 1u, 0x0Cu, 0x01u)
                    : mt6893_hid::device("Retroid Pocket Wake Key", kShiftDescriptor, 1u, 0x01u, 0x06u);
    if (!kpi_IOCreateThread(thread, nullptr)) klog("[MT6893-POWERKEY] no thread\n");
}

} // namespace malum::mt6893_power_key
