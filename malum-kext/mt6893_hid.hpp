#pragma once
/* HID devices for the built-in controls: subclass instances of IOHIDDevice, to which Apple's HID family attaches its
 * event drivers. The donor is rk3588_usb2_hid.cpp. */

#include <stdint.h>

#include "vma2_kpi.hpp"

namespace malum::mt6893_hid {

/* For a device with one feature report, without an ID, that the system reads and writes. */
struct Feature {
    void (*read)(uint8_t *report);
    void (*write)(const uint8_t *report);
    const char *container; /* the container ID of the display that it belongs to */
};

struct Device {
    const char *name;
    const uint8_t *descriptor;
    uint32_t descriptor_bytes, report_bytes, usage_page, usage;
    void *object;
    IOBufferMemoryDescriptor *buffer;
    uint8_t *report; /* the last one */
    const Feature *feature;
};
template <uint32_t N>
constexpr Device device(const char *name, const uint8_t (&descriptor)[N], uint32_t report_bytes,
                        uint32_t usage_page, uint32_t usage, const Feature *feature = nullptr) noexcept {
    return {name, descriptor, N, report_bytes, usage_page, usage, nullptr, nullptr, nullptr, feature};
}

/* From a thread, not an interrupt. A device lives as long as the system, with `d`: nothing takes the controls away. */
bool publish(Device &d, IOService *provider) noexcept;
IOReturn deliver(const Device &d, const void *report) noexcept;
/* Only if it differs from the last one. */
IOReturn deliver_change(const Device &d, const void *report) noexcept;

/* For tests: the event drivers that Apple's HID family has put on devices, and what each makes of its reports. */
void print_event_drivers(const char *tag) noexcept;

/* A device tree node as a provider, null without one; the caller keeps the reference. */
IOService *find_node(const char *path) noexcept;
int number_arg(const char *name, int fallback) noexcept;
/* malum_rotate in quarter turns, 0 if it is not valid. */
uint32_t picture_quarters() noexcept;

} // namespace malum::mt6893_hid
