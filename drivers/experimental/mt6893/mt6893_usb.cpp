// SPDX-License-Identifier: MIT
/* Apple's USB host stack (AppleUSBXHCIPCI) on the MT6893's USB port, a MediaTek xHCI controller with one USB 2.0
 * port. The design is docs/APPLE-USB-STACK.md's: Virtualization's PCIe bridge finds an emulated PCI function whose
 * BAR is the controller, and the hooks of apple_usb_patches.py end up here. The DMA hooks are in
 * mt6893_usb_dma.cpp.
 *
 * Set up here: the controller's clock gates, power and port in the host role, the PHY's role, a controller reset.
 * After a start without Linux also: a reset of both controllers, and the PHY's supplies and settings (mt6893_usb_phy.hpp).
 * Relied on from Linux: the PLLs, the PHY's supplies and calibration, and 5 V on the port. That comes from the
 * charger chip's boost converter and is on if Linux had a USB device attached when macOS was started. Without
 * Linux mt6893_port_power.cpp switches it. Nothing here writes to the charger chip; its state is read and logged, to show who
 * supplies the port.
 *
 * The controller also needs a plan for each interrupt and isochronous endpoint, which Apple's driver does not know:
 * mt6893_usb_proto.hpp, plan_periodic().
 *
 * malum_usb=0 leaves the controller alone, malum_usb=poll raises its interrupt from a thread, malum_usb=noplan
 * leaves the endpoints without a plan, to see what that does. malum_usb_keys=1 asks for key presses on the console
 * and shows the input reports.
 *
 * pack.py sets malum_pci=1 for a machine with a PCIe host of its own, QEMU's with a disk: the hooks then leave the
 * bridge to Apple's code.
 *
 * The reset is from Linux's drivers/usb/mtu3/mtu3_plat.c, the supplies' 960 us from drivers/regulator/mt6359-regulator.c (both GPL-2.0).
 * No code taken.
 *
 * The hooks, the emulated configuration space and the look for a halted controller are from Malum's
 * drivers/rp1/apple_usb.cpp (cam396, MIT), whose interrupts and handover follow Pectin's pull request 19
 * (github.com/Cosmo/pectin, 0fdb947) by Cosmo, MIT: licenses/pectin.txt. The ROCK 5B port's rk3588_apple_usb.cpp
 * (pull request 57 of Project Malum) was used as well; it is by Sven Guenther (0x6e3078, MIT). */

#include <stddef.h>
#include <stdint.h>

#include "apple_usb_bridge.hpp"
#include "malum_platform.hpp"
#include "mt6893_guide.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_safety.hpp"
#include "mt6893_sd_power.hpp"
#include "mt6893_usb_phy.hpp"
#include "mt6893_usb_proto.hpp"
#include "vma2_kpi.hpp"
#include "xhci_handoff.hpp"

extern "C" {
malum::IOReturn kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(void *resolver, void *nub,
                                                                                  uint32_t *vectors,
                                                                                  uint32_t count);
/* Apple's functions behind their first instruction, which is now the branch to the hook. */
uint32_t kpi_AppleVirtualPlatformPCIE_configRead32_body(void *, uint32_t space, uint32_t offset);
uint32_t kpi_AppleVirtualPlatformPCIE_configRead16_body(void *, uint32_t space, uint32_t offset);
uint32_t kpi_AppleVirtualPlatformPCIE_configRead8_body(void *, uint32_t space, uint32_t offset);
void kpi_AppleVirtualPlatformPCIE_configWrite32_body(void *, uint32_t space, uint32_t offset, uint32_t v);
void kpi_AppleVirtualPlatformPCIE_configWrite16_body(void *, uint32_t space, uint32_t offset, uint32_t v);
void kpi_AppleVirtualPlatformPCIE_configWrite8_body(void *, uint32_t space, uint32_t offset, uint32_t v);
malum::IOReturn kpi_AppleVirtualPlatformPCIEInterruptResolver_resolve_body(void *, void *nub, uint32_t device,
                                                                           uint32_t pin, uint32_t *irq);
}

namespace malum::mt6893_usb {
namespace {

using apple_usb::Bridge;

constexpr uint64_t kInfraAoPhys = 0x10001000ULL;
constexpr uint64_t kTopckgenPhys = 0x10000000ULL;
constexpr size_t kBlockBytes = 0x1000u;
constexpr size_t kGicdBytes = 0x10000u;

/* MSI_TYPER: AppleVirtualPlatformPCIEMSIController::init wants bit 31. No MSI is ever allocated. */
constexpr uint32_t kMsiTyper = 0x80000000u | (1000u << 16) | 8u;

constexpr uint32_t kWatchdogMs = 50u;
constexpr uint32_t kMaxPortLines = 40u;

constinit Bridge g_bridge;
MmioRegion g_top, g_infra, g_ippc, g_phy, g_phy_block, g_device, g_xhci, g_gicd;
uint32_t g_op, g_runtime, g_kicks;
bool g_polled, g_no_plan, g_show_keys;
uint32_t g_hid_reads, g_hid_reports, g_hid_keys; /* keys: reports with a key held down */

enum InitState : uint32_t { kIdle, kStarting, kReady, kFailed };
uint32_t g_init_state;

bool map_all() noexcept {
    return g_top.map(kTopckgenPhys, kBlockBytes) && g_infra.map(kInfraAoPhys, kBlockBytes) &&
           g_ippc.map(kIppcPhys, kIppcBytes) && g_phy.map(kPhyPhys, kPhyBytes) &&
           g_phy_block.map(kPhyBlockPhys, kPhyBlockBytes) && g_device.map(kDevicePhys, kDeviceBytes) &&
           g_xhci.map(kXhciPhys, kXhciBytes) && g_gicd.map(kGicdPhys, kGicdBytes);
}

/* Before anything else: a register access to a block without its clock may never return. */
bool start_clocks() noexcept {
    const uint32_t gates = g_infra.rd32(kGateStatus);
    for (const MuxGate &mux : kMuxes) {
        const uint32_t value = g_top.rd32(mux.value);
        if ((value & mux.gate) == 0u) continue;
        klog("[MT6893-USB] clock mux %#x was off: %#x\n", mux.value, value);
        g_top.wr32(mux.clear, mux.gate);
        g_top.wr32(kMuxUpdate, mux.update_bit);
    }
    g_infra.wr32(kGateRun, kGateBits);
    udelay(100u);
    const uint32_t now = g_infra.rd32(kGateStatus);
    if ((now & kGateBits) == 0u) return true;
    klog("[MT6893-USB] the clocks did not start: gates %#x -> %#x\n", gates, now);
    return false;
}

/* After Linux only for the log, where both should say 0. The PHY's supplies come before its registers. */
void prepare_phy() noexcept {
    const bool bare = mt6893_safety::without_linux();
    uint32_t off = ~0u;
    {
        mt6893_pmic::Session pmic(1000u);
        if (pmic.ready()) off = check_phy_supplies(pmic, bare);
    }
    udelay(1000u); /* the supplies' own time to come up, 960 us */
    if (bare) {
        const uint32_t reset = g_ippc.rd32(kIppcReset);
        klog("[MT6893-USB] resetting both controllers: %#x\n", reset);
        g_ippc.wr32(kIppcReset, reset | 1u);
        udelay(1u);
        g_ippc.wr32(kIppcReset, reset & ~1u);
    }
    const uint32_t bias = g_phy_block.rd32(0x304u), slew = g_phy_block.rd32(0x314u);
    const uint32_t different = set_up_phy(g_phy_block, bare);
    klog("[MT6893-USB] PHY: supplies off %#x, %u settings unlike Linux's%s; bias %#x, slew %#x\n", off,
         different, bare ? ", set" : "", bias >> 19 & 0x1Fu, slew >> 12 & 7u);
}

bool host_role() noexcept {
    const uint32_t port = g_ippc.rd32(kIppcPort), role = g_phy.rd32(kPhyRole);
    const uint32_t power = g_ippc.rd32(kIppcHostPower);
    const bool was_host = port_is_host(port) && phy_is_host(role);
    klog("[MT6893-USB] found: %s role, port %#x, PHY %#x, power %#x, status %#x %#x\n",
         was_host ? "host" : "device", port, role, power, g_ippc.rd32(kIppcStatus1),
         g_ippc.rd32(kIppcStatus2));
    if (!was_host) klog("[MT6893-USB] no USB device was attached: expect no 5 V on the port\n");

    if ((power & kHostPoweredDown) != 0u) g_ippc.wr32(kIppcHostPower, power & ~kHostPoweredDown);
    if (!phy_is_host(role)) g_phy.wr32(kPhyRole, phy_host(role));
    if (!port_is_host(port)) {
        g_ippc.wr32(kIppcPort, port_off(port));
        g_ippc.wr32(kIppcPort, port_host(port));
    }
    const bool up = platform::wait_us_until(20000u, 100u, [] {
        return (g_ippc.rd32(kIppcStatus1) & kStatus1Ready) == kStatus1Ready &&
               (g_ippc.rd32(kIppcStatus2) & kStatus2Ready) == kStatus2Ready;
    });
    if (!up) {
        klog("[MT6893-USB] the port did not come up: port %#x, status %#x %#x\n", g_ippc.rd32(kIppcPort),
             g_ippc.rd32(kIppcStatus1), g_ippc.rd32(kIppcStatus2));
        return false;
    }
    if (!was_host) {
        g_device.wr32(kDeviceControl, g_device.rd32(kDeviceControl) | kDeviceSession);
        g_device.wr32(kDevicePower, g_device.rd32(kDevicePower) | kDeviceConnect);
    }
    return true;
}

/* AppleARMGICv3 enables the interrupt but leaves its target as it finds it. macOS runs on core 0. */
void route_interrupt() noexcept {
    const uint32_t route = gicd_route(kXhciInterrupt);
    const uint32_t before = g_gicd.rd32(route);
    if (before != 0u) g_gicd.wr32(route, 0u);
    klog("[MT6893-USB] interrupt %u: route %#x -> %#x, enabled words %#x, pending words %#x\n",
         kXhciInterrupt, before, g_gicd.rd32(route), g_gicd.rd32(gicd_word(kGicdEnabled, kXhciInterrupt)),
         g_gicd.rd32(gicd_word(kGicdPending, kXhciInterrupt)));
}

void print_state(uint32_t ms) noexcept {
    const uint32_t ir0 = g_runtime + 0x20u;
    klog("[MT6893-USB] t=%u ms: command %#x, status %#x, slots %u, iman %#x, event ring %#x%08x, port %#x, "
         "%s %u\n",
         ms, g_xhci.rd32(g_op), g_xhci.rd32(g_op + 4u), g_xhci.rd32(g_op + 0x38u), g_xhci.rd32(ir0),
         g_xhci.rd32(ir0 + 0x1Cu), g_xhci.rd32(ir0 + 0x18u), g_xhci.rd32(g_op + 0x400u),
         g_polled ? "polls" : "missed interrupts", g_kicks);
    klog("[MT6893-USB] t=%u ms: %u HID reads, %u reports, %u with a key down\n", ms,
         __atomic_load_n(&g_hid_reads, __ATOMIC_RELAXED), __atomic_load_n(&g_hid_reports, __ATOMIC_RELAXED),
         __atomic_load_n(&g_hid_keys, __ATOMIC_RELAXED));
}

/* Who supplies the port: our boost converter and an external supply must never both be on. Prints changes only, or
 * with `summary` how many looks there were. */
void print_power(uint32_t ms, bool summary) noexcept {
    static mt6893_sd::PortPower s_last;
    static uint32_t s_looks, s_changes, s_failures;
    static bool s_failing;
    mt6893_sd::PortPower power = {};
    if (!mt6893_sd::read_port_power(power, s_failing)) {
        ++s_failures;
        if (!s_failing || summary)
            klog("[MT6893-USB] t=%u ms: port power unknown, %u looks failed; silent until it works\n", ms,
                 s_failures);
        s_failing = true;
        return;
    }
    if (s_failing)
        klog("[MT6893-USB] t=%u ms: port power can be read again, %u looks failed\n", ms, s_failures);
    s_failing = false;
    ++s_looks;
    const bool changed = s_looks == 1u || power.charger_control != s_last.charger_control ||
                         power.status != s_last.status || power.fault != s_last.fault ||
                         power.charger_status != s_last.charger_status;
    if (changed) ++s_changes;
    s_last = power;
    if (summary) klog("[MT6893-USB] port power: %u looks, %u times different\n", s_looks, s_changes);
    if (!changed && !summary) return;
    klog("[MT6893-USB] t=%u ms: port power: boost %s (%#x), VBUS %s, sinking %u, sourcing %u (%#x), fault "
         "%#x, "
         "charger %#x\n",
         ms, power.boost_on() ? "ON" : "off", power.charger_control,
         power.vbus_present() ? "present" : "ABSENT", power.sinking() ? 1u : 0u, power.sourcing() ? 1u : 0u,
         power.status, power.fault, power.charger_status);
}

bool event_waiting() noexcept {
    const uint32_t iman = g_xhci.rd32(g_runtime + 0x20u);
    return (g_xhci.rd32(g_op) & 4u) != 0u && (iman & 3u) == 3u && iman != ~0u;
}

/* Text or number property of a registry entry, for the log. */
void print_property(const IORegistryEntry *entry, const char *key) noexcept {
    OSObject *property = kpi_IORegistryEntry_copyProperty(entry, key);
    if (!property) return;
    if (const OSObject *text = kpi_OSMetaClassBase_metaCast(property, "OSString"))
        klog("[MT6893-USB]   %s: \"%s\"\n", key, kpi_OSString_getCStringNoCopy(text));
    else if (const OSObject *number = kpi_OSMetaClassBase_metaCast(property, "OSNumber"))
        klog("[MT6893-USB]   %s: %#llx\n", key, kpi_OSNumber_unsigned64BitValue(number));
    kpi_OSObject_release(property);
}

/* What the stack above the controller found: USB devices, the mass storage driver, and what the SCSI INQUIRY
 * returned. Only registry properties are read. */
void print_devices() noexcept {
    struct Class {
        const char *name;
        const char *keys[5];
    };
    static constexpr Class kClasses[] = {
        {"IOUSBHostDevice", {"USB Product Name", "idVendor", "idProduct", "Device Speed", nullptr}},
        {"IOUSBMassStorageDriver", {nullptr}},
        {"IOSCSIPeripheralDeviceNub",
         {"Vendor Identification", "Product Identification", "Product Revision Level",
          "Peripheral Device Type", nullptr}},
        {"IOSCSIPeripheralDeviceType00", {nullptr}},
        {"IOUSBHostHIDDevice", {"Product", "ReportInterval", nullptr}},
        {"IOHIDEventService", {"IOClass", "Product", nullptr}},
    };
    for (const Class &c : kClasses) {
        OSDictionary *matching = kpi_IOService_serviceMatching(c.name, nullptr);
        if (!matching) continue;
        uint32_t count = 0u;
        if (void *iterator = kpi_IOService_getMatchingServices(matching)) {
            auto *object = static_cast<OSObject *>(iterator);
            if (const OSObject *it = kpi_OSMetaClassBase_metaCast(object, "OSCollectionIterator")) {
                while (OSObject *entry = kpi_OSCollectionIterator_getNextObject(const_cast<OSObject *>(it))) {
                    klog("[MT6893-USB] %s %u\n", c.name, ++count);
                    for (const char *const *key = c.keys; *key; ++key)
                        print_property(reinterpret_cast<const IORegistryEntry *>(entry), *key);
                }
            }
            kpi_OSObject_release(object);
        }
        if (count == 0u) klog("[MT6893-USB] %s: none\n", c.name);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(matching));
    }
}

/* Asks for key presses: one line every 10 s, so that the console stays readable. */
void prompt_keys(uint32_t ms) noexcept {
    constexpr uint32_t kFirstMs = 45000u, kSeconds = 70u, kStepMs = 10000u;
    static uint32_t s_next = kFirstMs;
    if (ms < s_next) return;
    const uint32_t elapsed = (s_next - kFirstMs) / 1000u;
    if (elapsed > kSeconds) return;
    s_next += kStepMs;
    const uint32_t reports = __atomic_load_n(&g_hid_reports, __ATOMIC_RELAXED);
    const uint32_t keys = __atomic_load_n(&g_hid_keys, __ATOMIC_RELAXED);
    if (elapsed < kSeconds)
        klog("\n#### PRESS KEYS NOW #### %u seconds left (%u reports, %u with a key down)\n\n",
             kSeconds - elapsed, reports, keys);
    else
        klog("\n#### DONE, THANK YOU #### (%u reports, %u with a key down)\n\n", reports, keys);
}

/* Reports the port, and raises the interrupt by hand if it stays pending for two looks, or always with
 * malum_usb=poll. */
void watch(void *) {
    constexpr uint32_t kStateAt[] = {1000u, 10000u, 40000u};
    constexpr uint32_t kPowerEveryMs = 5000u;
    constexpr uint32_t kSummaryMs = 60000u;
    uint32_t power_at = 0u;
    const uint32_t step = g_polled ? 1u : kWatchdogMs;
    uint32_t ms = 0u, next = 0u, lines = 0u, port = 0u;
    bool waited = false;
    for (;;) {
        const bool waiting = event_waiting();
        if (waiting && (g_polled || waited)) {
            g_gicd.wr32(gicd_word(kGicdPending, kXhciInterrupt), gicd_bit(kXhciInterrupt));
            if (g_kicks++ == 0u && !g_polled)
                klog("[MT6893-USB] interrupt %u did not arrive: raising it by hand\n", kXhciInterrupt);
        }
        waited = waiting;
        const uint32_t now = g_xhci.rd32(g_op + 0x400u);
        if (now != port && lines < kMaxPortLines) {
            klog("[MT6893-USB] t=%u ms: port %#x -> %#x\n", ms, port, now);
            port = now;
            ++lines;
        }
        if (next < sizeof(kStateAt) / sizeof(kStateAt[0]) && ms >= kStateAt[next]) {
            print_state(ms);
            if (next++ != 0u) print_devices();
        }
        if (ms >= power_at) {
            print_power(ms, ms != 0u && ms % kSummaryMs < step);
            power_at += kPowerEveryMs;
        }
        if (g_show_keys && !mt6893_guide::enabled()) prompt_keys(ms);
        kpi_IOSleep(step);
        ms += step;
    }
}

bool bring_up() noexcept {
    const UsbMode mode = usb_mode(kpi_PE_parse_boot_argn);
    if (mode == UsbMode::Off) {
        klog("[MT6893-USB] off (malum_usb=0)\n");
        return false;
    }
    g_polled = mode == UsbMode::Polled;
    g_no_plan = mode == UsbMode::NoPlan;
    uint32_t keys = 0u;
    g_show_keys = kpi_PE_parse_boot_argn("malum_usb_keys", &keys, sizeof(keys)) && keys == 1u;
    if (!map_all()) {
        klog("[MT6893-USB] could not map the registers\n");
        return false;
    }
    if (!start_clocks()) return false;
    prepare_phy();
    if (!host_role()) return false;

    const uint32_t first = g_xhci.rd32(0u), structure = g_xhci.rd32(4u), features = g_xhci.rd32(0x10u);
    const xhci::host::Capabilities caps = {first & 0xFFu, first >> 16, 0u, g_xhci.rd32(0x18u) & ~31u,
                                           (structure >> 8) & 0x7FFu};
    if (!caps.valid() || caps.runtime + 0x40u > kXhciBytes || (features & 1u) == 0u) {
        klog("[MT6893-USB] unexpected controller: %#x, %#x, %#x, runtime %#x\n", first, structure, features,
             caps.runtime);
        return false;
    }
    g_op = caps.operational;
    g_runtime = caps.runtime;
    const uint32_t status = g_xhci.rd32(g_op + 4u), port = g_xhci.rd32(g_op + 0x400u);
    const xhci::host::Controller<MmioRegion, void (*)(unsigned int)> handoff{g_xhci, caps, kpi_IODelay};
    if (!handoff.prepareHandoff()) {
        klog("[MT6893-USB] the controller did not reset: command %#x, status %#x\n", g_xhci.rd32(g_op),
             g_xhci.rd32(g_op + 4u));
        return false;
    }
    klog("[MT6893-USB] xHCI %#x, structure %#x, features %#x; status %#x -> %#x, port %#x -> %#x\n",
         caps.version, structure, features, status, g_xhci.rd32(g_op + 4u), port, g_xhci.rd32(g_op + 0x400u));
    route_interrupt();
    kpi_IOCreateThread(watch, nullptr);
    return true;
}

/* Asked on every access, from the first one, long before the kext's entry point runs. */
bool real_pci() noexcept {
    static uint32_t s_mode; /* 0: not read yet, 1: emulated, 2: real */
    uint32_t mode = __atomic_load_n(&s_mode, __ATOMIC_RELAXED);
    if (mode == 0u) {
        uint32_t value = 0u;
        mode = kpi_PE_parse_boot_argn("malum_pci", &value, sizeof(value)) && value == 1u ? 2u : 1u;
        __atomic_store_n(&s_mode, mode, __ATOMIC_RELAXED);
    }
    return mode == 2u;
}

/* The bridge has two functions; this machine has one controller. */
bool present(uint32_t space) noexcept {
    return Bridge::decode(space, 0u).dev == 0u;
}

uint32_t config_read(uint32_t space, uint32_t offset, uint32_t width) noexcept {
    if (!present(space)) return width == 4u ? ~0u : (1u << (8u * width)) - 1u;
    return g_bridge.read(space, offset & 0xFFu & ~(width - 1u), width);
}

void config_write(uint32_t space, uint32_t offset, uint32_t width, uint32_t value) noexcept {
    if (present(space)) g_bridge.write(space, offset & 0xFFu & ~(width - 1u), width, value);
}

} // namespace

/* For the end of a halt or restart: stop the controller's DMA. Its devices have been given up by then. */
bool quiesce() noexcept {
    if (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) != kReady) return true;
    constexpr uint32_t kRunAndInterrupts = 5u, kHalted = 1u;
    g_xhci.wr32(g_op, g_xhci.rd32(g_op) & ~kRunAndInterrupts);
    return platform::wait_us_until(20000u, 100u, [] { return (g_xhci.rd32(g_op + 4u) & kHalted) != 0u; });
}
} // namespace malum::mt6893_usb

using namespace malum;
using namespace malum::mt6893_usb;

#define MALUM_HOOK __attribute__((section(".text.malum_hooks"), used))

extern "C" __attribute__((section(".rodata.malum_msi_frame"), aligned(4096), used))
const uint32_t malum_apple_usb_msi_frame[1024] = {0u, 0u, kMsiTyper};

extern "C" MALUM_HOOK uint32_t malum_apple_usb_cfg_read32(void *self, uint32_t space, uint32_t offset) {
    if (real_pci()) return kpi_AppleVirtualPlatformPCIE_configRead32_body(self, space, offset);
    return config_read(space, offset, 4u);
}
extern "C" MALUM_HOOK uint32_t malum_apple_usb_cfg_read16(void *self, uint32_t space, uint32_t offset) {
    if (real_pci()) return kpi_AppleVirtualPlatformPCIE_configRead16_body(self, space, offset);
    return config_read(space, offset, 2u);
}
extern "C" MALUM_HOOK uint32_t malum_apple_usb_cfg_read8(void *self, uint32_t space, uint32_t offset) {
    if (real_pci()) return kpi_AppleVirtualPlatformPCIE_configRead8_body(self, space, offset);
    return config_read(space, offset, 1u);
}
extern "C" MALUM_HOOK void malum_apple_usb_cfg_write32(void *self, uint32_t space, uint32_t offset,
                                                       uint32_t v) {
    if (real_pci()) return kpi_AppleVirtualPlatformPCIE_configWrite32_body(self, space, offset, v);
    config_write(space, offset, 4u, v);
}
extern "C" MALUM_HOOK void malum_apple_usb_cfg_write16(void *self, uint32_t space, uint32_t offset,
                                                       uint32_t v) {
    if (real_pci()) return kpi_AppleVirtualPlatformPCIE_configWrite16_body(self, space, offset, v);
    config_write(space, offset, 2u, v);
}
extern "C" MALUM_HOOK void malum_apple_usb_cfg_write8(void *self, uint32_t space, uint32_t offset,
                                                      uint32_t v) {
    if (real_pci()) return kpi_AppleVirtualPlatformPCIE_configWrite8_body(self, space, offset, v);
    config_write(space, offset, 1u, v);
}

extern "C" MALUM_HOOK IOReturn malum_apple_usb_resolve_irq(void *self, void *nub, uint32_t device,
                                                           uint32_t pin, uint32_t *irq) {
    if (real_pci())
        return kpi_AppleVirtualPlatformPCIEInterruptResolver_resolve_body(self, nub, device, pin, irq);
    if (!irq) return kIOReturnBadArgument;
    if (pin != 0u || g_bridge.controller(device) != 0) return kIOReturnUnsupported;
    *irq = kXhciInterrupt;
    return kIOReturnSuccess;
}

/* Runs before AppleUSBXHCIPCI::start. False keeps Apple's driver off the controller. */
extern "C" MALUM_HOOK bool malum_apple_usb_prestart(void *, void *provider) {
    if (!provider) return false;
    /* IOPCIDevice::space; apple_usb_patches.py checks the offset */
    const uint32_t space =
        *reinterpret_cast<const volatile uint32_t *>(static_cast<const uint8_t *>(provider) + 168);
    const auto at = Bridge::decode(space, 0u);
    if (at.bus != 0u || at.fn != 0u || g_bridge.controller(at.dev) != 0) {
        klog("[MT6893-USB] PCI %u:%u.%u is not the controller\n", at.bus, at.dev, at.fn);
        return false;
    }
    uint32_t expected = kIdle;
    if (__atomic_compare_exchange_n(&g_init_state, &expected, kStarting, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_init_state, bring_up() ? kReady : kFailed, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) == kStarting)
            kpi_IOSleep(1u);
    }
    if (__atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE) != kReady) return false;
    uint32_t vector = kXhciInterrupt;
    const IOReturn r =
        kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts(nullptr, provider, &vector, 1u);
    if (r != kIOReturnSuccess)
        klog("[MT6893-USB] could not publish the interrupt: %#x\n", static_cast<uint32_t>(r));
    return r == kIOReturnSuccess;
}

/* Before AppleUSBXHCICommandRing::addEndpoint and updateEndpoint, which copy both contexts, all 32 bytes, for the
 * controller. An endpoint keeps the plan it has. */
extern "C" MALUM_HOOK void malum_mt6893_usb_plan(void *, uint32_t slot, uint32_t index,
                                                 const uint32_t *slot_context, uint32_t *endpoint) {
    static uint32_t s_planned;
    if (!slot_context || !endpoint || endpoint[kPlanWord5] != 0u) return;
    PeriodicPlan plan = {};
    if (!plan_periodic(slot_context, endpoint, __atomic_load_n(&s_planned, __ATOMIC_RELAXED), plan)) return;
    __atomic_fetch_add(&s_planned, 1u, __ATOMIC_RELAXED);
    if (g_no_plan) plan = {};
    endpoint[kPlanWord5] = plan.word5;
    endpoint[kPlanWord6] = plan.word6;
    klog("[MT6893-USB] slot %u endpoint %u: context %#x %#x, speed %u, hub slot %u: plan %#x %#x\n", slot,
         index, endpoint[0], endpoint[1], (slot_context[0] >> 20) & 0xFu, slot_context[2] & 0xFFu, plan.word5,
         plan.word6);
}

/* Fields of IOUSBHostHIDDevice, from its readInterruptPipeAsyncGated() and interruptReadComplete(). */
constexpr uint32_t kHidPipe = 248u, kHidInputBuffer = 264u;

template <typename T> T hid_field(const void *device, uint32_t offset) noexcept {
    return *reinterpret_cast<T const *>(static_cast<const uint8_t *>(device) + offset);
}

/* Before IOUSBHostHIDDevice::readInterruptPipeAsyncGated(): the driver wants the next input report. */
extern "C" MALUM_HOOK void malum_mt6893_usb_read(void *device) {
    constexpr uint32_t kMaxLines = 8u;
    const uint32_t n = __atomic_add_fetch(&g_hid_reads, 1u, __ATOMIC_RELAXED);
    if (n <= kMaxLines)
        klog("[MT6893-USB] HID read %u: device %p, pipe %p, buffer %p\n", n, device,
             hid_field<void *>(device, kHidPipe), hid_field<void *>(device, kHidInputBuffer));
}

/* Before IOUSBHostHIDDevice::interruptReadComplete(owner, status, bytes). Prints what differs from the device's last
 * report: keyboards may repeat theirs while nothing happens. */
extern "C" MALUM_HOOK void malum_mt6893_usb_report(void *device, void *, uint32_t status, uint32_t bytes) {
    constexpr uint32_t kMaxLines = 80u, kShown = 8u, kDevices = 4u, kUsageA = 4u, kUsageZ = 29u;
    static struct {
        void *device;
        uint64_t data;
        uint32_t status;
    } s_last[kDevices];
    static uint32_t s_lines;
    const uint32_t n = __atomic_add_fetch(&g_hid_reports, 1u, __ATOMIC_RELAXED);
    uint64_t data = 0u; /* first report byte on the left */
    if (auto *buffer = hid_field<IOBufferMemoryDescriptor *>(device, kHidInputBuffer);
        buffer && status == 0u) {
        const auto *p =
            static_cast<const volatile uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buffer));
        for (uint32_t i = 0u; p && i < kShown; ++i)
            data = (data << 8) | (i < bytes ? p[i] : 0u);
    }
    if (data != 0u) __atomic_fetch_add(&g_hid_keys, 1u, __ATOMIC_RELAXED);
    if (!g_show_keys) return; /* what is typed may be a password */
    for (auto &last : s_last) {
        if (last.device && last.device != device) continue;
        if (last.device && last.data == data && last.status == status) return;
        last = {device, data, status};
        break;
    }
    if (mt6893_guide::enabled() && status == 0u && (data & 0x0000FFFFFFFFFFFFULL) != 0u) {
        const uint32_t key = static_cast<uint32_t>(data >> 40) & 0xFFu;
        mt6893_guide::keyboard_key(key >= kUsageA && key <= kUsageZ ? static_cast<char>('A' + key - kUsageA)
                                                                    : '\0');
    }
    const uint32_t line = __atomic_add_fetch(&s_lines, 1u, __ATOMIC_RELAXED);
    if (line == kMaxLines + 1u) klog("######## more key changes are counted, not shown\n");
    if (line > kMaxLines) return;
    const uint32_t usage =
        static_cast<uint32_t>(data >> 40) & 0xFFu; /* first key of a boot keyboard report */
    const bool letter = usage >= kUsageA && usage <= kUsageZ;
    klog("######## %s%c   report %u: status %#x, %u bytes, %016llx\n",
         letter       ? "KEY "
         : data != 0u ? "OTHER KEY"
                      : "NO KEY",
         letter ? static_cast<int>('A' + usage - kUsageA) : ' ', n, status, bytes, data);
}

__asm__(
    ".pushsection .text.malum_hooks,\"ax\"\n"
    ".p2align 2\n"
    /* Call a function with the arguments of the hooked one, then go on there after its first instruction. */
    ".macro WATCH_HOOK name, call, target\n"
    ".globl \\name\n"
    "\\name:\n"
    "  stp  x29, x30, [sp, #-64]!\n"
    "  mov  x29, sp\n"
    "  stp  x0, x1, [sp, #16]\n"
    "  stp  x2, x3, [sp, #32]\n"
    "  str  x4, [sp, #48]\n"
    "  bl   \\call\n"
    "  ldp  x0, x1, [sp, #16]\n"
    "  ldp  x2, x3, [sp, #32]\n"
    "  ldr  x4, [sp, #48]\n"
    "  ldp  x29, x30, [sp], #64\n"
    "  b    \\target + 4\n"
    ".endm\n"
    "WATCH_HOOK malum_mt6893_usb_add_endpoint_hook, malum_mt6893_usb_plan, "
    "kpi_AppleUSBXHCICommandRing_addEndpoint\n"
    "WATCH_HOOK malum_mt6893_usb_update_endpoint_hook, malum_mt6893_usb_plan, "
    "kpi_AppleUSBXHCICommandRing_updateEndpoint\n"
    "WATCH_HOOK malum_mt6893_usb_report_hook, malum_mt6893_usb_report, "
    "kpi_IOUSBHostHIDDevice_interruptReadComplete\n"
    "WATCH_HOOK malum_mt6893_usb_read_hook, malum_mt6893_usb_read, "
    "kpi_IOUSBHostHIDDevice_readInterruptPipeAsyncGated\n"
    ".globl malum_apple_usb_xhcipci_start_hook\n"
    "malum_apple_usb_xhcipci_start_hook:\n"
    "  stp  x29, x30, [sp, #-32]!\n"
    "  mov  x29, sp\n"
    "  stp  x0, x1, [sp, #16]\n"
    "  bl   malum_apple_usb_prestart\n"
    "  cbz  w0, 1f\n"
    "  ldp  x0, x1, [sp, #16]\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  b    kpi_AppleUSBXHCIPCI_start + 4\n"
    "1:\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  ret\n"
    "\n"
    /* A level interrupt straight from the controller: nothing to acknowledge afterwards. */
    ".globl malum_apple_usb_interrupt_hook\n"
    "malum_apple_usb_interrupt_hook:\n"
    "  b    kpi_AppleUSBXHCI_interruptOccurred + 4\n"
    ".popsection\n");
