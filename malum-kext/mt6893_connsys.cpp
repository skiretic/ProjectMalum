/* The MT6893's radio subsystem in the kext: the private files that the loader left in memory, and the first tests.
 *
 * Boot argument malum_connsys: absent or 0 leaves the subsystem alone, 1 reads its state, 2 also takes it from the
 * firmware and stops its DMA, 3 also asks the running firmware what it can do, 4 also listens for networks. 5 is another
 * test: it switches the subsystem off and starts it from nothing, malum_connsys_rounds times (default 1), for which the
 * image needs pack.py --radio-files. Needs the device tree node of malum-boot/mt6893/pack.py. A test runs once, in a
 * thread of its own, so a slow chip does not hold up the start. */

#include "mt6893_connsys_kernel.hpp"
#include "mt6893_wifi_coldtest.hpp"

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
    RailVoltages volts;
    bool wifi_good;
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
    if (const mt6893_radio::Bytes v = g_files.package.find(File::Rails); v.count == 8u) {
        const auto one = [&](unsigned i) {
            return static_cast<uint16_t>(mt6893_wifi::le16(v.data + i * 2u));
        };
        g_files.volts = {true, one(0u), one(1u), one(2u), one(3u)};
    }
    g_bus.set_rails(g_files.volts);
    const char *const wrong = g_files.wifi.open(g_files.package);
    g_files.wifi_good = wrong == nullptr;
    klog("[MT6893-CONNSYS] radio files: %u bytes, rail voltages %s, Wi-Fi: %s\n", bytes,
         g_files.volts.known ? "present" : "missing", wrong ? wrong : "complete");
    return nullptr;
}

template <class T, class... A> T *make(A &&...a) noexcept { /* too large for a kernel stack */
    void *const memory = kpi_IOMallocData(sizeof(T));
    return memory ? new (memory) T(a...) : nullptr;
}

void test_thread(void *argument) noexcept {
    const auto depth = static_cast<Depth>(reinterpret_cast<uintptr_t>(argument));
    if (depth == Depth::ColdStart) {
        uint32_t rounds = 1u;
        (void)kpi_PE_parse_boot_argn("malum_connsys_rounds", &rounds, sizeof(rounds));
        if (auto *const test = make<mt6893_wifi::ColdTest<KernelBus>>(g_bus, g_files.volts)) {
            (void)test->run(g_files.wifi, rounds);
            kpi_IOFreeData(test, sizeof(*test));
        }
    } else if (auto *const test = make<mt6893_wifi::Takeover<KernelBus>>(g_bus)) {
        (void)test->run(depth);
        kpi_IOFreeData(test, sizeof(*test));
    }
    klog("[MT6893-CONNSYS] test over\n");
    kpi_IOExitThread();
}

} // namespace

void start() noexcept {
    uint32_t depth = 0u;
    if (!kpi_PE_parse_boot_argn("malum_connsys", &depth, sizeof(depth)) || depth == 0u) return;
    IORegistryEntry *const node = find_node();
    if (!node) {
        klog("[MT6893-CONNSYS] off: no " MT6893_CONNSYS_NODE " in the device tree\n");
        return;
    }
    const char *const no_files = take_files(node);
    if (no_files) klog("[MT6893-CONNSYS] radio files: %s\n", no_files);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
    if (depth > static_cast<uint32_t>(Depth::ColdStart)) {
        klog("[MT6893-CONNSYS] off: malum_connsys=%u is not known\n", depth);
        return;
    }
    if (depth == static_cast<uint32_t>(Depth::ColdStart) && !(g_files.wifi_good && g_files.volts.known)) {
        klog("[MT6893-CONNSYS] off: a cold start needs the radio files and the rail voltages\n");
        return;
    }
    if (!g_bus.map()) {
        klog("[MT6893-CONNSYS] could not map the registers\n");
        return;
    }
    klog("[MT6893-CONNSYS] test %u\n", depth);
    if (!kpi_IOCreateThread(test_thread, reinterpret_cast<void *>(static_cast<uintptr_t>(depth))))
        klog("[MT6893-CONNSYS] no thread\n");
}

} // namespace malum::mt6893_connsys
