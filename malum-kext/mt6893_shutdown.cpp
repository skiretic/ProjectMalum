/* Halt, restart and emergency power off on the MT6893.
 *
 * inject_el1_shim.py replaces halt_all_cpus(), the last step of every halt and restart, with a PSCI call, and
 * build_mt6893_kext.py puts malum_halt_hook() in front of it. It runs when all file systems are unmounted and the
 * drivers are still alive. Every device that writes to memory or to a disk by itself has to be stopped there: a driver
 * adds its own function to stop_devices().
 *
 * With a cable plugged in the power chip starts the device again, into the bootloader and then Linux. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_safety.hpp"
#include "mt6893_shutdown.hpp"
#include "mt6893_touch.hpp"
#include "vma2_kpi.hpp"

extern "C" {
/* Found by build_mt6893_kext.py by the strings that they use: XNU does not export them. */
int kpi_reboot_kernel(int howto, const char *message);
void kpi_halt_all_cpus(int reboot);
}

namespace malum::mt6893_msdc {
bool quiesce(uint32_t wait_ms) noexcept;
}
namespace malum::mt6893_usb {
bool quiesce() noexcept;
}
#ifdef MALUM_WIFI
namespace malum::mt6893_wifi {
bool quiesce_wifi() noexcept;
}
#endif
#ifdef MALUM_BLUETOOTH
namespace malum::mt6893_connsys {
bool quiesce_bluetooth() noexcept;
}
#endif

namespace malum::mt6893_shutdown {
namespace {

constexpr uint32_t kConsoleMs = 500u; /* another thread writes out the console, and it is behind by now */
constexpr int kRebootHalt = 0x08;     /* RB_HALT */

const char *g_why = nullptr;
uint64_t g_deadline_us = 0u;
bool g_asked = false, g_stopping = false, g_stopped = false;

/* Storage first: it holds what cannot be had again. Each step has a time limit, so that a stuck device delays the end but
 * does not prevent it. The display only reads memory and may go on. */
void stop_devices() noexcept {
    if (__atomic_exchange_n(&g_stopping, true, __ATOMIC_ACQ_REL)) {
        /* The deadline passed while the orderly stop was in here. */
        (void)platform::wait_us_until(6000000u, 1000u,
                                      [] { return __atomic_load_n(&g_stopped, __ATOMIC_ACQUIRE); });
        return;
    }
    const uint64_t start = now_usec();
    const bool card = mt6893_msdc::quiesce(4000u);
#ifdef MALUM_WIFI
    if (!mt6893_wifi::quiesce_wifi()) klog("[MT6893-STOP] Wi-Fi's DMA DOES NOT STOP\n");
#endif
#ifdef MALUM_BLUETOOTH
    if (!mt6893_connsys::quiesce_bluetooth()) klog("[MT6893-STOP] Bluetooth's DMA DOES NOT STOP\n");
#endif
    const bool usb = mt6893_usb::quiesce();
    const bool amplifiers = mt6893_safety::amplifiers_off(200u);
    const bool touch = mt6893_touch::quiesce(200u);
    klog("[MT6893-STOP] microSD %s, USB %s, amplifiers %s, touchscreen %s, after %llu ms\n",
         card ? "idle" : "NOT IDLE", usb ? "stopped" : "NOT STOPPED",
         amplifiers ? "off" : "NOT CONFIRMED OFF", touch ? "stopped" : "NOT STOPPED",
         (now_usec() - start) / 1000u);
    kpi_IOSleep(kConsoleMs);
    __atomic_store_n(&g_stopped, true, __ATOMIC_RELEASE);
}

void orderly_thread(void *) {
    const int rc = kpi_reboot_kernel(kRebootHalt, g_why);
    klog("[MT6893-STOP] the halt was refused (%d): cutting the power at the deadline\n", rc);
}

} // namespace

void power_off(const char *why, uint32_t grace_ms, bool orderly) noexcept {
    if (__atomic_exchange_n(&g_asked, true, __ATOMIC_ACQ_REL)) return;
    klog("[MT6893-STOP] POWER OFF: %s. %u s for an orderly stop\n", why, grace_ms / 1000u);
    g_why = why;
    __atomic_store_n(&g_deadline_us, now_usec() + grace_ms * 1000ULL, __ATOMIC_RELEASE);
    if (orderly && !kpi_IOCreateThread(orderly_thread, nullptr))
        klog("[MT6893-STOP] no thread for an orderly stop\n");
}

void check_deadline() noexcept {
    const uint64_t deadline = __atomic_load_n(&g_deadline_us, __ATOMIC_ACQUIRE);
    if (deadline == 0u || now_usec() < deadline) return;
    klog("[MT6893-STOP] the orderly stop did not end in time: cutting the power\n");
    kpi_halt_all_cpus(0); /* through malum_halt_hook() */
}

} // namespace malum::mt6893_shutdown

/* Called by the patched halt_all_cpus(reboot). */
extern "C" void malum_halt_hook(uint32_t reboot) {
    using namespace malum;
    uint64_t daif = 0u;
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
#endif
    if ((daif & 0x80u) != 0u) return; /* interrupts are off: not a thread that may wait */
    klog("[MT6893-STOP] %s\n", reboot ? "restart" : "halt");
    mt6893_shutdown::stop_devices();
}
