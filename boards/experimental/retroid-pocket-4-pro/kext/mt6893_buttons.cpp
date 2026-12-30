// SPDX-License-Identifier: MIT
/* The Retroid Pocket 4 Pro's volume keys, on the MT6893's keypad block, as a HID device (mt6893_touch_proto.hpp).
 *
 * A thread looks at them every 20 ms. Linux leaves the block scanning; if it does not run, it is started. The power key
 * is not here: it is behind the power chip's bus, which must have one owner.
 *
 * Boot-args: malum_buttons=1 turns it on, malum_buttons_log=1 prints the keys, for tests.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/input/keyboard/mt6779-keypad.c. No code taken. */

#include "mt6893_guide.hpp"
#include "mt6893_hid.hpp"
#include "mt6893_screen_off.hpp"
#include "mt6893_touch.hpp"
#include "mt6893_touch_proto.hpp"

namespace malum::mt6893_buttons {
namespace {

using namespace mt6893_touch;

constexpr uint64_t kKeypadPhys = 0x10010000ULL;
constexpr size_t kKeypadBytes = 0x1000u;
constexpr uint32_t kKeys = 0x04u, kDebounce = 0x18u, kEnable = 0x24u; /* 16-bit registers */
constexpr uint16_t kDebounceTicks = 0x400u;                           /* of 32 kHz */
constexpr uint32_t kStepMs = 20u, kRestStepMs = 40u, kFirstScanMs = 50u;

bool g_test_source;
IOService *g_provider;
MmioRegion g_keypad;
mt6893_hid::Device g_device =
    mt6893_hid::device("Retroid Pocket Buttons", kButtonsDescriptor, 1u, 0x0Cu, 0x01u);

bool open() noexcept {
    klog("[MT6893-KEYS] looking at the keypad block\n"); /* the last line if that hangs */
    if (!g_keypad.map(kKeypadPhys, kKeypadBytes)) return false;
    const uint16_t enabled = g_keypad.rd16(kEnable), debounce = g_keypad.rd16(kDebounce);
    klog("[MT6893-KEYS] from Linux: %s, debounce %#x, keys %#x\n", (enabled & 1u) != 0u ? "on" : "OFF",
         debounce, g_keypad.rd16(kKeys));
    if (debounce == 0u) g_keypad.wr16(kDebounce, kDebounceTicks);
    if ((enabled & 1u) == 0u) {
        g_keypad.wr16(kEnable, 1u);
        kpi_IOSleep(kFirstScanMs);
    }
    return true;
}

void thread(void *) noexcept {
    const bool log = mt6893_hid::number_arg("malum_buttons_log", 0) != 0;
    if (!g_test_source && !open()) return;
    if (!mt6893_hid::publish(g_device, g_provider)) {
        klog("[MT6893-KEYS] could not publish the HID device\n");
        return;
    }
    klog("[MT6893-KEYS] volume keys published\n");
    VolumeKeys volume;
    uint8_t last = 0u;
    for (;;) {
        kpi_IOSleep(mt6893_screen_off::poll_ms(kStepMs, kRestStepMs)); /* two looks make a key */
        const uint8_t report = volume.update(g_test_source ? test_keys() : g_keypad.rd16(kKeys));
        if (report == last) continue;
        last = report;
        const IOReturn result = mt6893_hid::deliver(g_device, &report);
        if (mt6893_guide::enabled()) mt6893_guide::volume_keys(report);
        if (log)
            klog("[MT6893-KEYS] TEST: volume up %s, down %s%s\n",
                 (report & kVolumeUp) != 0u ? "PRESSED" : "-", (report & kVolumeDown) != 0u ? "PRESSED" : "-",
                 result == kIOReturnSuccess ? "" : ", NOT TAKEN");
    }
}

} // namespace

void start() noexcept {
    g_provider = mt6893_hid::find_node("/arm-io/mt6893-keys");
    if (!g_provider) {
        g_provider = mt6893_hid::find_node("/arm-io/mt6893-keys-test");
        g_test_source = g_provider != nullptr;
    }
    if (!g_provider) {
        klog("[MT6893-KEYS] off: not in the device tree\n");
    } else if (mt6893_hid::number_arg("malum_buttons", 0) == 0) {
        klog("[MT6893-KEYS] off (malum_buttons=1 turns it on)\n");
    } else if (!kpi_IOCreateThread(thread, nullptr)) {
        klog("[MT6893-KEYS] no thread\n");
    }
}

} // namespace malum::mt6893_buttons
