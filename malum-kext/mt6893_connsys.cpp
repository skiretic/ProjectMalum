/* The MT6893's radio subsystem in the kext: the private files that the loader left in memory, and the first tests.
 *
 * Boot argument malum_connsys: absent or 0 leaves the subsystem alone, 1 reads its state, 2 also takes it from the
 * firmware and stops its DMA, 3 also asks the running firmware what it can do, 4 also listens for networks. 5 is another
 * test: it switches the subsystem off and starts it from nothing, malum_connsys_rounds times (default 1). 6 does the same
 * with Bluetooth. Both need pack.py --radio-files. malum_wifi=1 is no test but macOS's Wi-Fi interface; it needs the files
 * too, and a kext built with --wifi. Needs the device tree node of malum-boot/mt6893/pack.py. A test runs once, in a
 * thread of its own, so a slow chip does not hold up the start. */

#include "mt6893_connsys_kernel.hpp"
#include "mt6893_bluetooth_test.hpp"
#include "mt6893_wifi_coldtest.hpp"
#ifdef MALUM_WIFI
#include "mt6893_wifi_radio.hpp"
#endif

inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}

namespace malum::mt6893_connsys {
namespace {

#define MT6893_CONNSYS_NODE "/arm-io/mt6893-connsys"

using mt6893_radio::File;
using mt6893_wifi::Depth;

KernelBus g_bus;

/* The files stay in this copy for good: each start of a radio needs them. */
struct Files {
    mt6893_radio::Package package;
    mt6893_wifi::WifiFiles wifi;
    mt6893_bluetooth::Files bluetooth;
    bool wifi_good, bluetooth_good;
};
Files g_files;

IORegistryEntry *find_node() noexcept {
    const IORegistryPlane *plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    return plane ? kpi_IORegistryEntry_fromPath(MT6893_CONNSYS_NODE, plane, nullptr, nullptr, nullptr)
                 : nullptr;
}

/* The property radio-files: physical address and size. Null, or what is wrong. */
const char *take_files(IORegistryEntry *node) noexcept {
    uint64_t place[2] = {};
    OSObject *const property = kpi_IORegistryEntry_copyProperty(node, "radio-files");
    if (!property) return "the image has none";
    const bool sized = kpi_OSData_getLength(property) == sizeof(place);
    if (sized) mem_copy(place, kpi_OSData_getBytesNoCopy(property), sizeof(place));
    kpi_OSObject_release(property);
    if (!sized || place[1] == 0u || place[1] > mt6893_radio::kPackageMax ||
        (place[0] & (kHostPageSize - 1u)) != 0u)
        return "bad property";

    const auto bytes = static_cast<uint32_t>(place[1]), rounded = (bytes + 7u) & ~7u;
    const uintptr_t mapped = kpi_ml_io_map(place[0], rounded);
    auto *const copy = static_cast<uint8_t *>(kpi_IOMallocData(rounded));
    if (mapped == 0u || !copy) return "out of memory";
    for (uint32_t i = 0u; i < rounded; i += 8u)
        *reinterpret_cast<uint64_t *>(copy + i) = *reinterpret_cast<const volatile uint64_t *>(mapped + i);
    if (!g_files.package.open({copy, bytes})) {
        kpi_IOFreeData(copy, rounded);
        return "damaged";
    }
    const char *const wrong = g_files.wifi.open(g_files.package);
    g_files.wifi_good = wrong == nullptr;
    const char *const lacks = g_files.bluetooth.open(g_files.package);
    g_files.bluetooth_good = lacks == nullptr;
    klog("[MT6893-CONNSYS] radio files: %u bytes, Wi-Fi: %s, Bluetooth: %s\n", bytes,
         wrong ? wrong : "complete", lacks ? lacks : "complete");
    return nullptr;
}

template <class T, class... A> T *make(A &&...a) noexcept { /* too large for a kernel stack */
    void *const memory = kpi_IOMallocData(sizeof(T));
    return memory ? new (memory) T(a...) : nullptr;
}

void test_thread(void *argument) noexcept {
    const auto depth = static_cast<Depth>(reinterpret_cast<uintptr_t>(argument));
    uint32_t rounds = 1u;
    (void)kpi_PE_parse_boot_argn("malum_connsys_rounds", &rounds, sizeof(rounds));
    if (depth == Depth::ColdStart) {
        if (auto *const test = make<mt6893_wifi::ColdTest<KernelBus>>(g_bus)) {
            (void)test->run(g_files.wifi, rounds);
            kpi_IOFreeData(test, sizeof(*test));
        }
    } else if (depth == Depth::Bluetooth) {
        if (auto *const test = make<mt6893_bluetooth::StartTest<KernelBus>>(g_bus)) {
            (void)test->run(g_files.bluetooth, rounds);
            kpi_IOFreeData(test, sizeof(*test));
        }
    } else if (auto *const test = make<mt6893_wifi::Takeover<KernelBus>>(g_bus)) {
        (void)test->run(depth);
        kpi_IOFreeData(test, sizeof(*test));
    }
    klog("[MT6893-CONNSYS] test over\n");
    kpi_IOExitThread();
}

#ifdef MALUM_WIFI
void wifi_thread(void *) noexcept {
    static Power<KernelBus> power(g_bus); /* for both radios, under this lock */
    IOLock *const lock = kpi_IOLockAlloc();
    if (!lock || !switch_off_linux(g_bus, power) ||
        !mt6893_wifi::register_wifi(g_bus, power, lock, g_files.wifi))
        klog("[MT6893-CONNSYS] no Wi-Fi\n");
    kpi_IOExitThread();
}
#endif

/* 0 if there is nothing to do. */
uint32_t wanted(bool &wifi) noexcept {
    uint32_t depth = 0u, on = 0u;
    (void)kpi_PE_parse_boot_argn("malum_connsys", &depth, sizeof(depth));
#ifdef MALUM_WIFI
    (void)kpi_PE_parse_boot_argn("malum_wifi", &on, sizeof(on));
#endif
    wifi = on == 1u && depth == 0u; /* a test has the chip for itself */
    return wifi ? static_cast<uint32_t>(Depth::ColdStart) : depth;
}

} // namespace

void start() noexcept {
    bool wifi = false;
    const uint32_t depth = wanted(wifi);
    if (depth == 0u) return;
    IORegistryEntry *const node = find_node();
    if (!node) {
        klog("[MT6893-CONNSYS] off: no " MT6893_CONNSYS_NODE " in the device tree\n");
        return;
    }
    const char *const no_files = take_files(node);
    if (no_files) klog("[MT6893-CONNSYS] radio files: %s\n", no_files);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
    if (depth > static_cast<uint32_t>(Depth::Bluetooth)) {
        klog("[MT6893-CONNSYS] off: malum_connsys=%u is not known\n", depth);
        return;
    }
    if ((depth == static_cast<uint32_t>(Depth::ColdStart) && !g_files.wifi_good) ||
        (depth == static_cast<uint32_t>(Depth::Bluetooth) && !g_files.bluetooth_good)) {
        klog("[MT6893-CONNSYS] off: a cold start needs the radio files\n");
        return;
    }
    if (!g_bus.map()) {
        klog("[MT6893-CONNSYS] could not map the registers\n");
        return;
    }
#ifdef MALUM_WIFI
    if (wifi) {
        if (!kpi_IOCreateThread(wifi_thread, nullptr)) klog("[MT6893-CONNSYS] no thread\n");
        return;
    }
#endif
    klog("[MT6893-CONNSYS] test %u\n", depth);
    if (!kpi_IOCreateThread(test_thread, reinterpret_cast<void *>(static_cast<uintptr_t>(depth))))
        klog("[MT6893-CONNSYS] no thread\n");
}

} // namespace malum::mt6893_connsys
