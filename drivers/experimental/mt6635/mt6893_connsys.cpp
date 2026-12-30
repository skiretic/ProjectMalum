// SPDX-License-Identifier: MIT
/* The MT6893's radio subsystem in the kext: the private files that the loader left in memory, and the first tests.
 *
 * Boot argument malum_connsys: absent or 0 leaves the subsystem alone, 1 reads its state, 2 also takes it from the
 * firmware and stops its DMA, 3 also asks the running firmware what it can do, 4 also listens for networks. 5 is another
 * test: it switches the subsystem off and starts it from nothing, malum_connsys_rounds times (default 1). 6 does the same
 * with Bluetooth. Both need pack.py --radio-files. 7 starts only what both radios share, without firmware, reads it back and
 * switches it off again. malum_wifi=1 and malum_bluetooth=1 are no tests but macOS's Wi-Fi interface and Bluetooth port; they
 * need the files too, and a kext built with --wifi or --bluetooth. Needs the device tree node of
 * boards/experimental/retroid-pocket-4-pro/boot/pack.py. A test runs once, in a thread of its own, so a slow chip does not
 * hold up the start. */

#include "mt6893_connsys_kernel.hpp"
#include "mt6893_bluetooth_test.hpp"
#include "mt6893_powertest.hpp"
#include "mt6893_wifi_coldtest.hpp"
#ifdef MALUM_WIFI
#include "mt6893_wifi_radio.hpp"
#endif
#ifdef MALUM_BLUETOOTH
#include "bt_hci_port.hpp"
#include "mt6893_bluetooth_radio.hpp"
#endif

inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}

#ifdef MALUM_BLUETOOTH
namespace malum::mt6893_audio {
void widen_rt_limits() noexcept;
}
#endif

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
    } else if (depth == Depth::Power) {
        if (auto *const test = make<PowerTest<KernelBus>>(g_bus)) {
            (void)test->run(rounds);
            kpi_IOFreeData(test, sizeof(*test));
        }
    } else if (auto *const test = make<mt6893_wifi::Takeover<KernelBus>>(g_bus)) {
        (void)test->run(depth);
        kpi_IOFreeData(test, sizeof(*test));
    }
    klog("[MT6893-CONNSYS] test over\n");
    kpi_IOExitThread();
}

#if defined(MALUM_WIFI) || defined(MALUM_BLUETOOTH)
/* What both radios need. The first one that starts switches off what Linux left. */
class Shared {
  public:
    explicit Shared(IOLock *lock) noexcept : lock_(lock), power_(g_bus) {}
    IOLock *mutex() noexcept { return lock_; }
    void lock() noexcept { kpi_IOLockLock(lock_); }
    void unlock() noexcept { kpi_IOLockUnlock(lock_); }
    Power<KernelBus> &power() noexcept { return power_; }
    bool prepare() noexcept {
        if (!clean_) clean_ = switch_off_linux(g_bus, power_);
        return clean_;
    }
    /* Wi-Fi first: then a Bluetooth that does not start finds it running and leaves it alone. */
    void wait_for_wifi(bool wanted) noexcept { wifi_ = wanted; }
    void no_wifi() noexcept { __atomic_store_n(&wifi_, false, __ATOMIC_RELEASE); }
    void wait_for_turn() noexcept {
#ifdef MALUM_WIFI
        for (unsigned i = 0u;
             i < 300u && __atomic_load_n(&wifi_, __ATOMIC_ACQUIRE) && !mt6893_wifi::wifi_tried(); ++i)
            kpi_IOSleep(100u);
        no_wifi();
#endif
    }

  private:
    IOLock *const lock_;
    Power<KernelBus> power_;
    bool clean_ = false, wifi_ = false;
};
Shared *g_shared;
#endif

#ifdef MALUM_WIFI
void wifi_thread(void *) noexcept {
    g_shared->lock();
    const bool ready = g_shared->prepare();
    g_shared->unlock();
    if (!ready || !mt6893_wifi::register_wifi(g_bus, g_shared->power(), g_shared->mutex(), g_files.wifi)) {
        klog("[MT6893-CONNSYS] no Wi-Fi\n");
        g_shared->no_wifi();
    }
    kpi_IOExitThread();
}
#endif

#ifdef MALUM_BLUETOOTH
bt::HciRadio *g_bluetooth; /* stays for good */

/* Its worker thread starts the radio and then shows the port. */
void register_bluetooth() noexcept {
    mt6893_audio::widen_rt_limits(); /* CoreAudio encodes for a Bluetooth speaker in such a thread */
    auto *const radio =
        make<mt6893_bluetooth::HciDevice<KernelBus, Shared>>(g_bus, *g_shared, g_files.bluetooth);
    if (!radio || !bt::register_hci_port(*radio, "MalumMT6893BluetoothUART")) {
        klog("[MT6893-CONNSYS] no Bluetooth\n");
        return;
    }
    __atomic_store_n(&g_bluetooth, radio, __ATOMIC_RELEASE);
}
#endif

struct Wanted {
    uint32_t test;
    bool wifi, bluetooth;
};
/* A test has the chip for itself. */
Wanted wanted() noexcept {
    Wanted w{};
    if (kpi_PE_parse_boot_argn("malum_connsys", &w.test, sizeof(w.test)) && w.test != 0u) return w;
    w.test = 0u;
    [[maybe_unused]] uint32_t on = 0u;
#ifdef MALUM_WIFI
    w.wifi = kpi_PE_parse_boot_argn("malum_wifi", &on, sizeof(on)) && on == 1u;
#endif
#ifdef MALUM_BLUETOOTH
    w.bluetooth = kpi_PE_parse_boot_argn("malum_bluetooth", &on, sizeof(on)) && on == 1u;
#endif
    return w;
}

} // namespace

void start() noexcept {
    const Wanted want = wanted();
    const uint32_t depth = want.test;
    if (depth == 0u && !want.wifi && !want.bluetooth) return;
    IORegistryEntry *const node = find_node();
    if (!node) {
        klog("[MT6893-CONNSYS] off: no " MT6893_CONNSYS_NODE " in the device tree\n");
        return;
    }
    const char *const no_files = take_files(node);
    if (no_files) klog("[MT6893-CONNSYS] radio files: %s\n", no_files);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
    if (depth > static_cast<uint32_t>(Depth::Power)) {
        klog("[MT6893-CONNSYS] off: malum_connsys=%u is not known\n", depth);
        return;
    }
    const bool wifi = want.wifi || depth == static_cast<uint32_t>(Depth::ColdStart);
    const bool bluetooth = want.bluetooth || depth == static_cast<uint32_t>(Depth::Bluetooth);
    if ((wifi && !g_files.wifi_good) || (bluetooth && !g_files.bluetooth_good)) {
        klog("[MT6893-CONNSYS] off: a cold start needs the radio files\n");
        return;
    }
    if (!g_bus.map()) {
        klog("[MT6893-CONNSYS] could not map the registers\n");
        return;
    }
#if defined(MALUM_WIFI) || defined(MALUM_BLUETOOTH)
    if (depth == 0u) {
        IOLock *const lock = kpi_IOLockAlloc();
        g_shared = lock ? make<Shared>(lock) : nullptr;
        if (!g_shared) {
            klog("[MT6893-CONNSYS] out of memory\n");
            return;
        }
#ifdef MALUM_WIFI
        g_shared->wait_for_wifi(want.wifi);
        if (want.wifi && !kpi_IOCreateThread(wifi_thread, nullptr)) {
            klog("[MT6893-CONNSYS] no thread\n");
            g_shared->no_wifi();
        }
#endif
#ifdef MALUM_BLUETOOTH
        if (want.bluetooth) register_bluetooth();
#endif
        return;
    }
#endif
    klog("[MT6893-CONNSYS] test %u\n", depth);
    if (!kpi_IOCreateThread(test_thread, reinterpret_cast<void *>(static_cast<uintptr_t>(depth))))
        klog("[MT6893-CONNSYS] no thread\n");
}

#ifdef MALUM_BLUETOOTH
bool quiesce_bluetooth() noexcept {
    bt::HciRadio *const radio = __atomic_load_n(&g_bluetooth, __ATOMIC_ACQUIRE);
    return !radio || radio->quiesce();
}
#endif

} // namespace malum::mt6893_connsys
