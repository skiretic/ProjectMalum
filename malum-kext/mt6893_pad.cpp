/* The Retroid Pocket 4 Pro's built-in gamepad as a mouse and a keyboard for macOS.
 *
 * A microcontroller sends the state of all controls over UART1. The interrupt handler empties the UART's FIFO into a
 * ring; a thread turns the bytes into frames and those into HID reports (mt6893_pad_proto.hpp, with the mapping).
 * Interrupts, because the FIFO holds little more than one frame and one arrives every 8 ms: a thread that wakes up
 * late would lose bytes. If the interrupt cannot be had, does not come or does not stop, the thread polls every 2 ms.
 *
 * The pad must have its supply (GPIO22) and be told once to send reports. Linux does both, and kexec leaves the supply
 * and the UART's clock on. This driver switches on what is off, never off what is on, sets every UART register that
 * matters, and repeats the command whenever the pad asks or stays silent.
 *
 * Boot-args: malum_pad=0 leaves it all alone, malum_rotate=90 for a picture that nobody turned
 * (mt6893_orientation.hpp), malum_pad_log=1 prints what is pressed, for tests: without it no input is ever
 * logged.
 *
 * pack.py describes the pad for the handheld. For QEMU, pack.py --pad-test describes a PL011 instead, to which the
 * host can send frames: tests/mt6893_pad_feed.py. */

#include <stddef.h>
#include <stdint.h>

#include "irq_kernel.hpp"
#include "mt6893_guide.hpp"
#include "mt6893_pad_proto.hpp"
#include "mt6893_usb_proto.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_pad {
namespace {

/* --- UART ------------------------------------------------------------------------------------------------------- */

constexpr uint64_t kUartPhys = 0x11003000ULL;
constexpr uint32_t kUartInterrupt = 32u + 110u;
/* 16550 registers, 4 bytes apart, and MediaTek's own */
constexpr uint32_t kData = 0x00u, kIntEnable = 0x04u, kFifo = 0x08u, kLine = 0x0Cu, kModem = 0x10u,
                   kLineStatus = 0x14u, kHighSpeed = 0x24u, kSampleCount = 0x28u, kSamplePoint = 0x2Cu,
                   kRateFix = 0x34u, kEscapeEnable = 0x44u, kDmaEnable = 0x4Cu, kExtraLow = 0x54u,
                   kExtraHigh = 0x58u, kFeatures = 0x98u;
constexpr uint32_t kReceiveInterrupts = 0x5u; /* data, line errors */
constexpr uint32_t kFifoOn = 0x47u;           /* cleared, interrupt from 6 bytes on or after a pause */
constexpr uint32_t kStatusData = 0x01u, kStatusOverrun = 0x02u, kStatusBadByte = 0x1Cu,
                   kStatusCanSend = 0x20u;

/* Clock multiplexer, clock gate and pins */
constexpr uint64_t kTopckgenPhys = 0x10000000ULL, kInfraAoPhys = 0x10001000ULL, kGpioPhys = 0x10005000ULL;
constexpr uint32_t kMux = 0x70u, kMuxClear = 0x78u, kMuxUpdate = 0x04u;
constexpr uint32_t kMuxSource = 1u << 16, kMuxOff = 1u << 23, kMuxUpdateBit = 1u << 26; /* source 0: 26 MHz */
constexpr uint32_t kGateStart = 0x84u, kGateStopped = 0x90u, kGateBit = 1u << 23;
constexpr uint32_t kPinOutput = 0x000u, kPinHigh = 0x100u, kPinSet = 4u, kPinClear = 8u;
constexpr uint32_t kSupplyBit = 1u << 22, kSupplyMode = 0x320u, kSupplyModeMask = 0xFu << 24;
constexpr uint32_t kUartPins = 0x3B0u, kUartPinsMask = 0xFFu << 24,
                   kUartPinsMode = 0x11u << 24; /* GPIO94, 95 */

/* QEMU's PL011, for tests */
constexpr uint64_t kPl011Phys = 0x09000000ULL;
constexpr uint32_t kPlFlags = 0x18u, kPlLine = 0x2Cu, kPlControl = 0x30u, kPlIntMask = 0x38u,
                   kPlIntClear = 0x44u;
constexpr uint32_t kPlEmpty = 1u << 4, kPlFull = 1u << 5, kPlReceive = (1u << 4) | (1u << 6);

/* The register accesses that differ between the two. */
class Port {
  public:
    bool open(bool test) noexcept {
        test_ = test;
        return test ? open_pl011() : open_mt6893();
    }

    /* One received byte, with kLost if bytes before it are missing, kBad if it is damaged itself. */
    static constexpr uint16_t kLost = 0x100u, kBad = 0x200u;
    bool receive(uint16_t &entry) const noexcept {
        if (test_) {
            if ((uart_.rd32(kPlFlags) & kPlEmpty) != 0u) return false;
            const uint32_t v = uart_.rd32(0u);
            entry =
                static_cast<uint16_t>((v & 0xFFu) | ((v & 0x800u) ? kLost : 0u) | ((v & 0x700u) ? kBad : 0u));
            return true;
        }
        const uint32_t status = uart_.rd32(kLineStatus);
        if (status == ~0u || (status & kStatusData) == 0u) return false;
        entry = static_cast<uint16_t>((uart_.rd32(kData) & 0xFFu) | ((status & kStatusOverrun) ? kLost : 0u) |
                                      ((status & kStatusBadByte) ? kBad : 0u));
        return true;
    }

    /* A byte is waiting. Only while the handler is not at work: reading the status clears its error bits. */
    bool waiting() const noexcept {
        if (test_) return (uart_.rd32(kPlFlags) & kPlEmpty) == 0u;
        const uint32_t status = uart_.rd32(kLineStatus);
        return status != ~0u && (status & kStatusData) != 0u;
    }

    bool send(const uint8_t *bytes, uint32_t count) const noexcept {
        constexpr uint32_t kByteTimeoutUs = 2000u;
        for (uint32_t i = 0u; i < count; ++i) {
            for (uint32_t waited = 0u; !can_send(); waited += 10u) {
                if (waited >= kByteTimeoutUs) return false;
                udelay(10u);
            }
            uart_.wr32(kData, bytes[i]);
        }
        return true;
    }

    void interrupts(bool on) const noexcept {
        if (test_)
            uart_.wr32(kPlIntMask, on ? kPlReceive : 0u);
        else
            uart_.wr32(kIntEnable, on ? kReceiveInterrupts : 0u);
    }

  private:
    bool can_send() const noexcept {
        return test_ ? (uart_.rd32(kPlFlags) & kPlFull) == 0u
                     : (uart_.rd32(kLineStatus) & kStatusCanSend) != 0u;
    }

    bool open_pl011() noexcept {
        if (!uart_.map(kPl011Phys, 0x1000u)) return false;
        uart_.wr32(kPlIntMask, 0u);
        uart_.wr32(kPlIntClear, 0x7FFu);
        uart_.wr32(kPlLine, 0x70u);     /* 8N1, FIFO */
        uart_.wr32(kPlControl, 0x301u); /* on, both ways */
        return true;
    }

    /* AppleARMGICv3 enables the interrupt but leaves its target as Linux had it. macOS starts on core 0. */
    static bool route_interrupt() noexcept {
        MmioRegion gicd;
        if (!gicd.map(mt6893_usb::kGicdPhys, 0x10000u)) return false;
        const uint32_t route = mt6893_usb::gicd_route(kUartInterrupt);
        if (gicd.rd32(route) != 0u) gicd.wr32(route, 0u);
        return gicd.rd32(route) == 0u;
    }

    bool open_mt6893() noexcept {
        MmioRegion top, infra, gpio;
        if (!top.map(kTopckgenPhys, 0x1000u) || !infra.map(kInfraAoPhys, 0x1000u) ||
            !gpio.map(kGpioPhys, 0x1000u) || !uart_.map(kUartPhys, 0x1000u)) {
            klog("[MT6893-PAD] could not map the registers\n");
            return false;
        }
        /* The clocks first: an access to a block without its clock may never return. */
        const uint32_t mux = top.rd32(kMux), stopped = infra.rd32(kGateStopped);
        const uint32_t output = gpio.rd32(kPinOutput), high = gpio.rd32(kPinHigh);
        const uint32_t supply_mode = gpio.rd32(kSupplyMode), pins = gpio.rd32(kUartPins);
        if ((mux & kMuxSource) != 0u) {
            klog("[MT6893-PAD] the UART's clock is not the 26 MHz one: %#x\n", mux);
            return false;
        }
        if ((mux & kMuxOff) != 0u) {
            top.wr32(kMuxClear, kMuxOff);
            top.wr32(kMuxUpdate, kMuxUpdateBit);
        }
        if ((stopped & kGateBit) != 0u) {
            infra.wr32(kGateStart, kGateBit);
            udelay(100u);
            if ((infra.rd32(kGateStopped) & kGateBit) != 0u) {
                klog("[MT6893-PAD] the UART's clock does not start: %#x\n", stopped);
                return false;
            }
        }
        if ((pins & kUartPinsMask) != kUartPinsMode) {
            gpio.wr32(kUartPins + kPinClear, kUartPinsMask & ~kUartPinsMode);
            gpio.wr32(kUartPins + kPinSet, kUartPinsMode);
        }
        const bool powered = (supply_mode & kSupplyModeMask) == 0u && (output & high & kSupplyBit) != 0u;
        if (!powered) { /* the level first, so that the pin never drives low */
            gpio.wr32(kPinHigh + kPinSet, kSupplyBit);
            gpio.wr32(kPinOutput + kPinSet, kSupplyBit);
            gpio.wr32(kSupplyMode + kPinClear, kSupplyModeMask);
        }
        klog("[MT6893-PAD] from Linux: supply %s, clock %s (mux %#x), pins %#x; UART: interrupts %#x, line "
             "%#x, "
             "speed %u %u %u\n",
             powered ? "on" : "OFF", (stopped & kGateBit) != 0u ? "OFF" : "on", mux, pins >> 24,
             uart_.rd32(kIntEnable), uart_.rd32(kLine), uart_.rd32(kHighSpeed), uart_.rd32(kSampleCount),
             uart_.rd32(kSamplePoint));

        uart_.wr32(kLine, 0x03u); /* 8N1, and the plain registers */
        uart_.wr32(kIntEnable, 0u);
        uart_.wr32(kDmaEnable, 0u);
        uart_.wr32(kEscapeEnable, 0u);
        uart_.wr32(kRateFix, 0u);
        uart_.wr32(kLine, 0xBFu);
        uart_.wr32(kFeatures, 0x10u); /* no flow control */
        uart_.wr32(kLine, 0x83u);
        uart_.wr32(kData, 1u); /* divisor 1, the sample count does the rest */
        uart_.wr32(kIntEnable, 0u);
        uart_.wr32(kLine, 0x03u);
        uart_.wr32(kHighSpeed, 3u);
        uart_.wr32(kSampleCount, kClocksPerBit - 1u);
        uart_.wr32(kSamplePoint, (kClocksPerBit - 1u) / 2u - 1u);
        uart_.wr32(kExtraLow, kExtraClocks & 0xFFu);
        uart_.wr32(kExtraHigh, kExtraClocks >> 8);
        uart_.wr32(kModem, 0x03u);
        uart_.wr32(kFifo, kFifoOn);
        if (!route_interrupt()) {
            klog("[MT6893-PAD] interrupt %u does not go to core 0\n", kUartInterrupt);
            return false;
        }
        return true;
    }

    MmioRegion uart_;
    bool test_ = false;
};

/* --- From the interrupt to the thread --------------------------------------------------------------------------- */

constexpr uint32_t kRingEntries = 1024u;    /* 90 ms at full speed */
constexpr uint32_t kMaxPerInterrupt = 256u; /* more than the FIFO holds */
constexpr uint32_t kMaxIdleInterrupts = 1000u;

constinit Port g_port;
DeviceInterrupt g_wake;
IOService *g_nub;
bool
    g_interrupts; /* the handler owns the receiver; cleared by the thread, or by the handler if the line is stuck */
uint16_t g_ring[kRingEntries];
uint32_t g_written, g_taken; /* only the handler writes the first, only the thread the second */
uint32_t g_interrupt_count, g_ring_overflows;

void pad_interrupt(OSObject *, void *, IOService *nub, int source) noexcept {
    static uint32_t s_idle;
    static bool s_lost;
    if (!__atomic_load_n(&g_interrupts, __ATOMIC_ACQUIRE)) { /* the UART does not let go: at the controller */
        (void)kpi_IOService_disableInterrupt(nub, source);
        return;
    }
    __atomic_fetch_add(&g_interrupt_count, 1u, __ATOMIC_RELAXED);
    uint32_t written = g_written;
    uint16_t entry = 0u;
    uint32_t count = 0u;
    for (; count < kMaxPerInterrupt && g_port.receive(entry); ++count) {
        if (written - __atomic_load_n(&g_taken, __ATOMIC_ACQUIRE) == kRingEntries) {
            s_lost = true;
            __atomic_fetch_add(&g_ring_overflows, 1u, __ATOMIC_RELAXED);
            continue;
        }
        g_ring[written % kRingEntries] = static_cast<uint16_t>(entry | (s_lost ? Port::kLost : 0u));
        s_lost = false;
        __atomic_store_n(&g_written, ++written, __ATOMIC_RELEASE);
    }
    s_idle = count != 0u ? 0u : s_idle + 1u;
    if (s_idle >= kMaxIdleInterrupts) { /* asserted without data: it would keep the core busy for good */
        g_port.interrupts(false);
        __atomic_store_n(&g_interrupts, false, __ATOMIC_RELEASE);
    }
    g_wake.signal();
}

/* The next byte for the thread, from the ring first: it may still hold some after the change to polling. */
bool take(uint16_t &entry) noexcept {
    const uint32_t taken = g_taken;
    if (taken != __atomic_load_n(&g_written, __ATOMIC_ACQUIRE)) {
        entry = g_ring[taken % kRingEntries];
        __atomic_store_n(&g_taken, taken + 1u, __ATOMIC_RELEASE);
        return true;
    }
    return !__atomic_load_n(&g_interrupts, __ATOMIC_ACQUIRE) && !g_nub && g_port.receive(entry);
}

void start_interrupts(const char *node) noexcept {
    if (g_wake.enable()) {
        __atomic_store_n(&g_interrupts, true, __ATOMIC_RELEASE);
        g_nub = take_interrupt(node, 0, pad_interrupt, nullptr);
    }
    if (g_nub) {
        g_port.interrupts(true);
        return;
    }
    __atomic_store_n(&g_interrupts, false, __ATOMIC_RELEASE);
    klog("[MT6893-PAD] no interrupt: polling\n");
}

/* The handler does not run any more when this returns. */
void stop_interrupts(const char *why) noexcept {
    g_port.interrupts(false);
    __atomic_store_n(&g_interrupts, false, __ATOMIC_RELEASE);
    give_back_interrupt(g_nub, 0);
    g_nub = nullptr;
    klog("[MT6893-PAD] %s after %u interrupts: polling\n", why,
         __atomic_load_n(&g_interrupt_count, __ATOMIC_RELAXED));
}

/* --- HID devices ------------------------------------------------------------------------------------------------- */

constexpr uint32_t kHidInstanceBytes = 0x400u, kHidStateOffset = 0x380u; /* behind IOHIDDevice's own fields */
constexpr const char *kHidClass = "MalumMt6893PadHID";
constexpr uint32_t kVendor = 0x2022u, kProduct = 0x3001u; /* what the vendor's system reports for this pad */

struct HidDevice {
    const char *name;
    const uint8_t *descriptor;
    uint32_t descriptor_bytes, report_bytes, usage;
    void *object;
    IOBufferMemoryDescriptor *buffer;
    uint8_t *report;
};

HidDevice g_mouse = {"Retroid Pocket Gamepad Pointer",
                     kMouseDescriptor,
                     sizeof(kMouseDescriptor),
                     sizeof(MouseReport),
                     0x02u,
                     nullptr,
                     nullptr,
                     nullptr};
HidDevice g_keyboard = {"Retroid Pocket Gamepad Keys",
                        kKeyboardDescriptor,
                        sizeof(kKeyboardDescriptor),
                        sizeof(KeyboardReport),
                        0x06u,
                        nullptr,
                        nullptr,
                        nullptr};
CustomMetaClass g_hid_meta;
uint64_t *g_hid_vptr;

const HidDevice &device_of(const void *self) noexcept {
    return **reinterpret_cast<HidDevice *const *>(static_cast<const uint8_t *>(self) + kHidStateOffset);
}

const OSMetaClass *hid_meta_class(const void *) noexcept {
    return g_hid_meta.as_meta();
}
OSObject *hid_no_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void hid_keep(void *) noexcept {}
OSObject *hid_transport(const void *) noexcept {
    return kpi_OSString_withCString("Built-In");
}
OSObject *hid_manufacturer(const void *) noexcept {
    return kpi_OSString_withCString("Project Malum");
}
OSObject *hid_product(const void *self) noexcept {
    return kpi_OSString_withCString(device_of(self).name);
}
OSObject *hid_vendor_id(const void *) noexcept {
    return kpi_OSNumber_withNumber(kVendor, 32u);
}
OSObject *hid_product_id(const void *) noexcept {
    return kpi_OSNumber_withNumber(kProduct, 32u);
}
OSObject *hid_usage_page(const void *) noexcept {
    return kpi_OSNumber_withNumber(0x01u, 32u);
}
OSObject *hid_usage(const void *self) noexcept {
    return kpi_OSNumber_withNumber(device_of(self).usage, 32u);
}

IOReturn hid_descriptor(const void *self, IOMemoryDescriptor **out) noexcept {
    const HidDevice &d = device_of(self);
    if (!out) return kIOReturnBadArgument;
    IOBufferMemoryDescriptor *buffer =
        kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, d.descriptor_bytes, 1u);
    if (!buffer) return kIOReturnNoMemory;
    void *bytes = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buffer);
    if (!bytes) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(buffer));
        return kIOReturnNoMemory;
    }
    mem_copy(bytes, d.descriptor, d.descriptor_bytes);
    *out = reinterpret_cast<IOMemoryDescriptor *>(buffer);
    return kIOReturnSuccess;
}

bool register_class() noexcept {
    if (kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOHIDDevice) > kHidStateOffset) return false;
    void *module = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok = g_hid_meta.init(kHidClass, &kpi_gMetaClass_IOHIDDevice, kHidInstanceBytes, hid_no_alloc);
    if (module) kpi_OSMetaClass_postModLoad(module);
    uint64_t *vptr = ok ? clone_vtable(kpi_vtable_IOHIDDevice, kpi::kVtableSlotsIOHIDDevice) : nullptr;
    if (!vptr) return false;
    set_vslot(vptr, kpi::kSlotDtorD1, hid_keep);
    set_vslot(vptr, kpi::kSlotDtorD0, hid_keep);
    set_vslot(vptr, kpi::kSlotGetMetaClass, hid_meta_class);
    set_vslot(vptr, kpi::kSlotHidNewTransportString, hid_transport);
    set_vslot(vptr, kpi::kSlotHidNewManufacturerString, hid_manufacturer);
    set_vslot(vptr, kpi::kSlotHidNewProductString, hid_product);
    set_vslot(vptr, kpi::kSlotHidNewVendorIDNumber, hid_vendor_id);
    set_vslot(vptr, kpi::kSlotHidNewProductIDNumber, hid_product_id);
    set_vslot(vptr, kpi::kSlotHidNewPrimaryUsagePageNumber, hid_usage_page);
    set_vslot(vptr, kpi::kSlotHidNewPrimaryUsageNumber, hid_usage);
    set_vslot(vptr, kpi::kSlotHidNewReportDescriptor, hid_descriptor);
    g_hid_vptr = vptr;
    return true;
}

/* The devices live as long as the system: nothing takes the pad away. */
bool publish(HidDevice &d, IOService *provider) noexcept {
    d.buffer = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, d.report_bytes, 1u);
    d.report =
        d.buffer ? static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(d.buffer)) : nullptr;
    void *object = d.report ? kpi_IOMallocData(kHidInstanceBytes) : nullptr;
    if (!object) return false;
    mem_zero(d.report, d.report_bytes);
    mem_zero(object, kHidInstanceBytes);
    *reinterpret_cast<HidDevice **>(static_cast<uint8_t *>(object) + kHidStateOffset) = &d;
    kpi_IOHIDDevice_ctor(object, g_hid_meta.as_meta());
    install_vptr(object, g_hid_vptr);
    kpi_OSMetaClass_instanceConstructed(g_hid_meta.as_meta());
    if (!kpi_IOHIDDevice_init(object, nullptr)) return false;
    auto *service = static_cast<IOService *>(object);
    kpi_IORegistryEntry_setName(service, kHidClass, nullptr);
    kpi_IORegistryEntry_setPropStr(service, "IOClass", kHidClass);
    kpi_IORegistryEntry_setPropStr(service, "HIDDefaultBehavior", ""); /* events go to the window server */
    if (!kpi_IOService_attach(service, provider)) return false;
    if (!kpi_IOHIDDevice_start(object, provider)) {
        kpi_IOService_detach(service, provider);
        return false;
    }
    kpi_IOService_registerService(service, 0u);
    d.object = object;
    return true;
}

IOReturn deliver(const HidDevice &d, const void *report) noexcept {
    mem_copy(d.report, report, d.report_bytes);
    return kpi_IOHIDDevice_handleReport(d.object, reinterpret_cast<IOMemoryDescriptor *>(d.buffer), 0u, 0u);
}

/* --- The thread -------------------------------------------------------------------------------------------------- */

/* The event drivers that Apple's HID family has put on the two devices: without one, reports go nowhere. */
void print_event_drivers() noexcept {
    OSDictionary *matching = kpi_IOService_serviceMatching("IOHIDEventService", nullptr);
    if (!matching) return;
    if (void *iterator = kpi_IOService_getMatchingServices(matching)) {
        auto *object = static_cast<OSObject *>(iterator);
        if (const OSObject *it = kpi_OSMetaClassBase_metaCast(object, "OSCollectionIterator")) {
            while (OSObject *entry = kpi_OSCollectionIterator_getNextObject(const_cast<OSObject *>(it))) {
                OSObject *product = kpi_IORegistryEntry_copyProperty(entry, "Product");
                if (!product) continue;
                if (const OSObject *text = kpi_OSMetaClassBase_metaCast(product, "OSString"))
                    klog("[MT6893-PAD] TEST: event driver for \"%s\"\n", kpi_OSString_getCStringNoCopy(text));
                kpi_OSObject_release(product);
            }
        }
        kpi_OSObject_release(object);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(matching));
}

/* malum_pad_log=1: what is pressed and what macOS gets, and every 10 s what has not been tried yet. */
class TestLog {
  public:
    bool on = false;

    void update(const Mapper &m, IOReturn result) noexcept {
        if (!on) return;
        if (result != kIOReturnSuccess && errors_++ < 5u)
            klog("[MT6893-PAD] TEST: handleReport %#x\n", static_cast<uint32_t>(result));
        const MouseReport &mouse = m.mouse();
        for (const Control &c : kControls) {
            const uint32_t bit = 1u << c.bit;
            if (((m.held() ^ held_) & bit) == 0u || !line()) continue;
            const KeyboardReport &k = m.keyboard();
            klog("[MT6893-PAD] TEST: %s %s; mouse buttons %u, modifiers %#x, keys %#x %#x %#x\n", c.name,
                 (m.held() & bit) != 0u ? "down" : "up", mouse.buttons, k.modifiers, k.keys[0], k.keys[1],
                 k.keys[2]);
        }
        held_ = m.held();
        tried_ |= held_;
        x_ += mouse.x;
        y_ += mouse.y;
        wheel_ += mouse.wheel;
        pan_ += mouse.pan;
    }

    void tick(uint64_t now) noexcept {
        if (!on) return;
        if (now - moved_at_ >= 1000000u) {
            moved_at_ = now;
            if ((x_ != 0 || y_ != 0) && line())
                klog("[MT6893-PAD] TEST: pointer %s %d, %s %d\n", x_ < 0 ? "left" : "right",
                     x_ < 0 ? -x_ : x_, y_ < 0 ? "up" : "down", y_ < 0 ? -y_ : y_);
            if ((wheel_ != 0 || pan_ != 0) && line())
                klog("[MT6893-PAD] TEST: scroll %s %d, %s %d\n", wheel_ > 0 ? "up" : "down",
                     wheel_ < 0 ? -wheel_ : wheel_, pan_ < 0 ? "left" : "right", pan_ < 0 ? -pan_ : pan_);
            x_ = y_ = wheel_ = pan_ = 0;
        }
        if (now - asked_at_ < 10000000u) return;
        if (asked_at_ != 0u && !listed_) {
            listed_ = true;
            print_event_drivers();
        }
        asked_at_ = now;
        uint32_t left = 0u;
        for (const Control &c : kControls)
            left += (tried_ >> c.bit & 1u) == 0u;
        if (left == 0u && done_) return;
        done_ = left == 0u;
        klog("\n#### GAMEPAD TEST #### %s\n", done_ ? "all buttons seen, now the sticks" : "please press:");
        for (const Control &c : kControls)
            if ((tried_ >> c.bit & 1u) == 0u) klog("   %s\n", c.name);
    }

  private:
    bool line() noexcept { return lines_ < 300u && ++lines_ != 0u; }

    uint32_t held_ = 0u, tried_ = 0u, lines_ = 0u, errors_ = 0u;
    int32_t x_ = 0, y_ = 0, wheel_ = 0, pan_ = 0;
    uint64_t moved_at_ = 0u, asked_at_ = 0u;
    bool done_ = false, listed_ = false;
};

constinit FrameParser g_parser;
constinit Mapper g_mapper;
constinit TestLog g_test;
uint32_t g_reports, g_refused, g_line_errors;

bool same(const void *a, const void *b, size_t bytes) noexcept {
    const auto *x = static_cast<const uint8_t *>(a), *y = static_cast<const uint8_t *>(b);
    for (size_t i = 0u; i < bytes; ++i)
        if (x[i] != y[i]) return false;
    return true;
}

/* Sends what macOS does not know yet. A movement is news every time. */
void deliver_changes() noexcept {
    const MouseReport &m = g_mapper.mouse();
    const KeyboardReport &k = g_mapper.keyboard();
    IOReturn result = kIOReturnSuccess;
    if (m.x != 0 || m.y != 0 || m.wheel != 0 || m.pan != 0 || m.buttons != g_mouse.report[0])
        result = deliver(g_mouse, &m);
    if (!same(g_keyboard.report, &k, sizeof(k))) {
        const IOReturn keys = deliver(g_keyboard, &k);
        if (result == kIOReturnSuccess) result = keys;
    }
    g_test.update(g_mapper, result);
    if (mt6893_guide::enabled()) {
        static uint32_t s_held;
        const uint32_t held = g_mapper.held();
        mt6893_guide::pad_report(held, held & ~s_held, k.keys, kKeySlots, m.x, m.y, m.wheel, m.pan);
        s_held = held;
    }
}

void command(const uint8_t *payload, uint32_t length) noexcept {
    static uint8_t s_sequence;
    uint8_t frame[32];
    if (++s_sequence == 0u) s_sequence = 1u;
    const uint32_t bytes = build_command(s_sequence, payload, length, frame, sizeof(frame));
    if (bytes == 0u || !g_port.send(frame, bytes)) klog("[MT6893-PAD] a command could not be sent\n");
}

void set_up_pad(uint64_t now) noexcept {
    static uint64_t s_last;
    if (s_last != 0u && now - s_last < 100000u) return; /* it says "ready" until it has understood */
    s_last = now;
    command(kSetUpReports, sizeof(kSetUpReports));
    command(kScreenOn, sizeof(kScreenOn));
}

/* True for an input report. */
bool handle(const Frame &frame, uint64_t now) noexcept {
    static uint64_t s_last;
    if (frame.command == kCommandControl && frame.length != 0u) {
        if (frame.payload[0] == kReady) set_up_pad(now);
        if (frame.payload[0] == kFlashSize) command(kAcknowledge, sizeof(kAcknowledge));
        if (frame.payload[0] == kScreenQuestion) command(kScreenOn, sizeof(kScreenOn));
        return false;
    }
    if (frame.command != kCommandInput) return false;
    Report report = {};
    if (!decode_report(frame, report)) {
        ++g_refused;
        return false;
    }
    const uint64_t elapsed = now - s_last;
    s_last = now;
    g_mapper.update(report, elapsed > ~0u ? ~0u : static_cast<uint32_t>(elapsed));
    deliver_changes();
    ++g_reports;
    return true;
}

void print_counts(uint32_t seconds) noexcept {
    const ParserStats &s = g_parser.stats();
    klog("[MT6893-PAD] after %u s: %u reports, %u interrupts%s; lost or damaged: %u line errors, %u spliced, "
         "%u bad sums, "
         "%u bad lengths, %u refused, %u bytes skipped, %u ring overflows\n",
         seconds, g_reports, __atomic_load_n(&g_interrupt_count, __ATOMIC_RELAXED), g_nub ? "" : " (polling)",
         g_line_errors, s.spliced, s.bad_checksum, s.bad_length, g_refused, s.skipped,
         __atomic_load_n(&g_ring_overflows, __ATOMIC_RELAXED));
}

[[noreturn]] void run() noexcept {
    constexpr uint32_t kNapUs = 100000u, kPollMs = 2u, kMaxMissed = 3u;
    constexpr uint64_t kSilentUs = 250000u, kAskAgainUs = 2000000u;
    const uint64_t start = now_usec();
    uint64_t last_report = start, asked = start, count_at = 10000000u;
    uint32_t missed = 0u;
    bool silent = true;
    set_up_pad(start);
    for (;;) {
        const uint32_t ticket = g_wake.ticket();
        uint16_t entry = 0u;
        while (take(entry)) {
            if ((entry & (Port::kLost | Port::kBad)) != 0u) {
                ++g_line_errors;
                g_parser.reset();
                if ((entry & Port::kBad) != 0u) continue;
            }
            g_parser.push(static_cast<uint8_t>(entry));
            Frame frame;
            while (g_parser.next(frame)) {
                const uint64_t now = now_usec();
                if (!handle(frame, now)) continue;
                if (silent && g_reports == 1u) klog("[MT6893-PAD] the pad reports\n");
                silent = false;
                last_report = now;
            }
        }
        const uint64_t now = now_usec();
        if (!silent && now - last_report > kSilentUs) { /* never leave a key or a button held */
            silent = true;
            g_mapper.release();
            deliver_changes();
        }
        if (now - last_report > kAskAgainUs && now - asked > kAskAgainUs) {
            if (asked == start) klog("[MT6893-PAD] no reports yet: asking again every 2 s\n");
            asked = now;
            set_up_pad(now);
        }
        g_test.tick(now);
        if (now - start >= count_at) {
            print_counts(static_cast<uint32_t>((now - start) / 1000000u));
            count_at = count_at == 10000000u ? 60000000u : g_test.on ? count_at + 60000000u : ~0ull;
        }

        if (g_nub && !__atomic_load_n(&g_interrupts, __ATOMIC_ACQUIRE))
            stop_interrupts("the interrupt does not stop");
        if (!g_nub) {
            kpi_IOSleep(kPollMs);
        } else if (g_wake.sleep(ticket, kNapUs)) {
            missed = 0u;
        } else {
            missed = g_port.waiting() ? missed + 1u : 0u;
            if (missed >= kMaxMissed) stop_interrupts("the interrupt does not come");
        }
    }
}

struct Node {
    const char *path;
    bool test;
};
constexpr Node kNodes[] = {{"/arm-io/mt6893-pad", false}, {"/arm-io/mt6893-pad-test", true}};
const Node *g_node;
IOService *g_provider; /* the device tree node */

IOService *find(const char *path) noexcept {
    IORegistryEntry *entry = kpi_IOBSDRegistryEntryForDeviceTree(path);
    if (!entry) return nullptr;
    const OSObject *service =
        kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(entry), "IOService");
    if (!service) kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
    return reinterpret_cast<IOService *>(const_cast<OSObject *>(service));
}

int number_arg(const char *name, int fallback) noexcept {
    int value = 0; /* not text: the kernel stores "=0" as the number 0 */
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) != 0 ? value : fallback;
}

void thread(void *) noexcept {
    uint32_t quarters = 0u;
    if (!quarter_turns(number_arg("malum_rotate", 0), quarters))
        klog("[MT6893-PAD] malum_rotate takes 0, 90, 180 or 270: using 0\n");
    g_mapper = Mapper(quarters);
    g_test.on = number_arg("malum_pad_log", 0) != 0 && !mt6893_guide::enabled();
    if (g_node->test == false) klog("[MT6893-PAD] switching on the UART\n"); /* the last line if that hangs */
    if (!g_port.open(g_node->test)) return;
    if (!register_class() || !publish(g_mouse, g_provider) || !publish(g_keyboard, g_provider)) {
        klog("[MT6893-PAD] could not publish the HID devices\n");
        return;
    }
    klog("[MT6893-PAD] pointer and keys published, picture turned by %u degrees\n", quarters * 90u);
    start_interrupts(g_node->path);
    run();
}

} // namespace

void start() noexcept {
    for (const Node &node : kNodes) {
        g_provider = find(node.path);
        if (!g_provider) continue;
        g_node = &node;
        if (number_arg("malum_pad", 1) == 0) {
            klog("[MT6893-PAD] off (malum_pad=0)\n");
            return;
        }
        if (!kpi_IOCreateThread(thread, nullptr)) klog("[MT6893-PAD] no thread\n");
        return;
    }
    klog("[MT6893-PAD] off: not in the device tree\n");
}

} // namespace malum::mt6893_pad
