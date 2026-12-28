/* None of this target's drivers has a way back from a sleep: the fan, the watchdog, storage and the panel would each need
 * one. With a battery macOS sleeps by itself after a minute, and the setting against it is on the disk. So the kernel holds two
 * of its own power assertions. A shutdown and a restart are not a sleep and still work. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_awake.hpp"
#include "vma2_kpi.hpp"

/* build_mt6893_kext.py, EXTRA_KPI */
extern "C" {
malum::IOService *kpi_IOService_getPMRootDomain();
uint64_t kpi_IOPMrootDomain_createPMAssertion(malum::IOService *, uint64_t, uint32_t, malum::IOService *,
                                              const char *);
uint32_t kpi_IOPMrootDomain_getPMAssertionLevel(malum::IOService *, uint64_t);
}

namespace malum::mt6893_awake {
namespace {
/* IOPM.h: kIOPMDriverAssertionCPUBit, ...PreventSystemIdleSleepBit, ...PreventDisplaySleepBit, ...LevelOn */
constexpr uint64_t kSystem = 0x01u, kIdle = 0x02u, kDisplay = 0x40u;
constexpr uint32_t kOn = 255u;
bool g_held = false;
} // namespace

bool hold() noexcept {
    int allowed = 0;
    if (kpi_PE_parse_boot_argn("malum_sleep", &allowed, sizeof(allowed)) && allowed == 1) {
        klog("[MT6893-AWAKE] sleep is allowed\n");
        return true;
    }
    if (g_held) return true;
    IOService *const root = kpi_IOService_getPMRootDomain();
    if (!root) {
        klog("[MT6893-AWAKE] no root domain: SLEEP IS NOT PREVENTED\n");
        return false;
    }
    constexpr uint64_t kAll = kSystem | kIdle | kDisplay;
    const uint64_t id =
        kpi_IOPMrootDomain_createPMAssertion(root, kAll, kOn, nullptr, "malum.mt6893.no-sleep-yet");
    /* The level is set on the root domain's own thread. */
    for (uint32_t i = 0u; i < 100u && !g_held; ++i) {
        g_held = id != 0u && kpi_IOPMrootDomain_getPMAssertionLevel(root, kAll) == kOn;
        if (!g_held) kpi_IOSleep(10u);
    }
    klog("[MT6893-AWAKE] %s\n", g_held ? "no sleep" : "SLEEP IS NOT PREVENTED");
    return g_held;
}

} // namespace malum::mt6893_awake
