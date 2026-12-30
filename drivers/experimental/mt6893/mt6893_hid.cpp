// SPDX-License-Identifier: MIT
/* HID devices for the built-in controls (mt6893_hid.hpp, which also says after whose code this is written). */

#include "mt6893_hid.hpp"

#include "mt6893_orientation.hpp"
#include "mt6893_registry.hpp"

namespace malum::mt6893_hid {
namespace {

constexpr uint32_t kHidInstanceBytes = 0x400u, kHidStateOffset = 0x380u; /* behind IOHIDDevice's own fields */
constexpr const char *kHidClass = "MalumMt6893InputHID";
constexpr uint32_t kVendor = 0x2022u,
                   kProduct = 0x3001u; /* what the vendor's system reports for its gamepad */

CustomMetaClass g_hid_meta;
uint64_t *g_hid_vptr;

const Device &device_of(const void *self) noexcept {
    return **reinterpret_cast<Device *const *>(static_cast<const uint8_t *>(self) + kHidStateOffset);
}

const OSMetaClass *hid_meta_class(const void *) noexcept {
    return g_hid_meta.as_meta();
}
OSObject *hid_no_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void hid_keep(void *) noexcept {}
OSObject *hid_transport(const void *self) noexcept {
    return kpi_OSString_withCString(device_of(self).transport);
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
OSObject *hid_location(const void *self) noexcept {
    const uint32_t location = device_of(self).location;
    return location != 0u ? kpi_OSNumber_withNumber(location, 32u) : nullptr;
}
OSObject *hid_usage_page(const void *self) noexcept {
    return kpi_OSNumber_withNumber(device_of(self).usage_page, 32u);
}
OSObject *hid_usage(const void *self) noexcept {
    return kpi_OSNumber_withNumber(device_of(self).usage, 32u);
}

IOReturn hid_descriptor(const void *self, IOMemoryDescriptor **out) noexcept {
    const Device &d = device_of(self);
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

/* `options` has the report's number in its low byte. The caller learns the length from the buffer. */
IOReturn hid_get_report(void *self, IOMemoryDescriptor *report, uint32_t type, uint32_t options) noexcept {
    constexpr uint32_t kFeature = 2u;
    const Device &d = device_of(self);
    if (!d.feature || type != kFeature) return kIOReturnUnsupported;
    uint8_t bytes[32] = {};
    const uint32_t length = d.feature(static_cast<uint8_t>(options), bytes, sizeof(bytes));
    if (length == 0u) return kIOReturnUnsupported;
    const OSObject *buffer = report ? kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(report),
                                                                   "IOBufferMemoryDescriptor")
                                    : nullptr;
    if (!buffer || kpi_IOMemoryDescriptor_getLength(report) < length) return kIOReturnBadArgument;
    if (kpi_IOMemoryDescriptor_writeBytes(report, 0u, bytes, length) != length) return kIOReturnIOError;
    kpi_IOBufferMemoryDescriptor_setLength(reinterpret_cast<IOBufferMemoryDescriptor *>(report), length);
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
    set_vslot(vptr, kpi::kSlotHidNewLocationIDNumber, hid_location);
    set_vslot(vptr, kpi::kSlotHidNewPrimaryUsagePageNumber, hid_usage_page);
    set_vslot(vptr, kpi::kSlotHidNewPrimaryUsageNumber, hid_usage);
    set_vslot(vptr, kpi::kSlotHidNewReportDescriptor, hid_descriptor);
    set_vslot(vptr, kpi::kSlotHidGetReport, hid_get_report);
    g_hid_vptr = vptr;
    return true;
}

/* The drivers' threads may come here at the same time. */
bool ensure_class() noexcept {
    enum : uint32_t { kNone, kBusy, kReady, kFailed };
    static uint32_t s_state;
    uint32_t state = kNone;
    if (__atomic_compare_exchange_n(&s_state, &state, kBusy, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        state = register_class() ? kReady : kFailed;
        __atomic_store_n(&s_state, state, __ATOMIC_RELEASE);
    }
    while (state == kBusy) {
        kpi_IOSleep(1u);
        state = __atomic_load_n(&s_state, __ATOMIC_ACQUIRE);
    }
    return state == kReady;
}

bool has_property(const OSObject *entry, const char *key) noexcept {
    OSObject *property = kpi_IORegistryEntry_copyProperty(entry, key);
    if (property) kpi_OSObject_release(property);
    return property != nullptr;
}

} // namespace

bool publish(Device &d, IOService *provider) noexcept {
    if (!ensure_class()) return false;
    d.buffer = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, d.report_bytes, 1u);
    d.report =
        d.buffer ? static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(d.buffer)) : nullptr;
    void *object = d.report ? kpi_IOMallocData(kHidInstanceBytes) : nullptr;
    if (!object) return false;
    mem_zero(d.report, d.report_bytes);
    mem_zero(object, kHidInstanceBytes);
    *reinterpret_cast<Device **>(static_cast<uint8_t *>(object) + kHidStateOffset) = &d;
    kpi_IOHIDDevice_ctor(object, g_hid_meta.as_meta());
    install_vptr(object, g_hid_vptr);
    kpi_OSMetaClass_instanceConstructed(g_hid_meta.as_meta());
    if (!kpi_IOHIDDevice_init(object, nullptr)) return false;
    auto *service = static_cast<IOService *>(object);
    kpi_IORegistryEntry_setName(service, kHidClass, nullptr);
    kpi_IORegistryEntry_setPropStr(service, "IOClass", kHidClass);
    kpi_IORegistryEntry_setPropStr(service, "HIDDefaultBehavior", ""); /* events go to the window server */
    provider = registry::provider_for(provider, "input device");
    if (!provider || !kpi_IOService_attach(service, provider)) return false;
    if (!kpi_IOHIDDevice_start(object, provider)) {
        kpi_IOService_detach(service, provider);
        return false;
    }
    kpi_IOService_registerService(service, 0u);
    d.object = object;
    return true;
}

IOReturn deliver(const Device &d, const void *report) noexcept {
    mem_copy(d.report, report, d.report_bytes);
    return kpi_IOHIDDevice_handleReport(d.object, reinterpret_cast<IOMemoryDescriptor *>(d.buffer), 0u, 0u);
}

IOReturn deliver(const Device &d, const void *report, uint32_t bytes) noexcept {
    if (bytes > d.report_bytes) return kIOReturnBadArgument;
    mem_copy(d.report, report, bytes);
    kpi_IOBufferMemoryDescriptor_setLength(d.buffer, bytes);
    return kpi_IOHIDDevice_handleReport(d.object, reinterpret_cast<IOMemoryDescriptor *>(d.buffer), 0u, 0u);
}

IOReturn deliver_change(const Device &d, const void *report) noexcept {
    const auto *now = static_cast<const uint8_t *>(report);
    for (uint32_t i = 0u; i < d.report_bytes; ++i)
        if (now[i] != d.report[i]) return deliver(d, report);
    return kIOReturnSuccess;
}

void print_event_drivers(const char *tag) noexcept {
    /* The dictionaries that Apple's driver makes for what it has recognised in a descriptor. */
    static constexpr const char *kKinds[] = {"RelativePointer", "Scroll", "Keyboard", "Digitizer"};
    OSDictionary *matching = kpi_IOService_serviceMatching("IOHIDEventService", nullptr);
    if (!matching) return;
    if (void *iterator = kpi_IOService_getMatchingServices(matching)) {
        auto *object = static_cast<OSObject *>(iterator);
        if (const OSObject *it = kpi_OSMetaClassBase_metaCast(object, "OSCollectionIterator")) {
            while (OSObject *entry = kpi_OSCollectionIterator_getNextObject(const_cast<OSObject *>(it))) {
                OSObject *product = kpi_IORegistryEntry_copyProperty(entry, "Product");
                if (!product) continue;
                if (const OSObject *text = kpi_OSMetaClassBase_metaCast(product, "OSString")) {
                    klog("[%s] TEST: event driver for \"%s\"\n", tag, kpi_OSString_getCStringNoCopy(text));
                    for (const char *kind : kKinds)
                        if (has_property(entry, kind)) klog("[%s] TEST:   as %s\n", tag, kind);
                }
                kpi_OSObject_release(product);
            }
        }
        kpi_OSObject_release(object);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(matching));
}

IOService *find_node(const char *path) noexcept {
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

uint32_t picture_quarters() noexcept {
    uint32_t quarters = 0u;
    if (!mt6893_orientation::quarter_turns(number_arg("malum_rotate", 0), quarters))
        klog("[MT6893-HID] malum_rotate takes 0, 90, 180 or 270: using 0\n");
    return quarters;
}

} // namespace malum::mt6893_hid
