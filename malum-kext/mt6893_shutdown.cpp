/* Halt, restart and emergency power off on the MT6893.
 *
 * inject_el1_shim.py replaces halt_all_cpus(), the last step of every halt and restart, with a PSCI call, and
 * build_mt6893_kext.py puts malum_halt_hook() in front of it. It runs when all file systems are unmounted and the
 * drivers are still alive. Every device that writes to memory or to a disk by itself has to be stopped there: a driver
 * adds its own function to stop_devices().
 *
 * With a cable plugged in the power chip starts the device again, into the bootloader and then Linux. */

#include <stdint.h>

#include "../malum-boot/mt6893/ramlog.h"
#include "malum_platform.hpp"
#include "mt6893_charge.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_load_log.hpp"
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
namespace malum::mt6893_ufs {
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

namespace malum::mt6893_gpu {
bool quiesce(uint32_t wait_ms) noexcept;
}

namespace malum::mt6893_shutdown {
namespace {

constexpr uint32_t kConsoleMs = 500u; /* another thread writes out the console, and it is behind by now */
constexpr uint32_t kStepMs = 8000u;   /* no step below takes this long, whatever hangs */
constexpr uint32_t kStepsMs = 20000u; /* nor all of them together */
constexpr int kRebootHalt = 0x08;     /* RB_HALT */

const char *g_why = nullptr;
uint64_t g_deadline_us = 0u;
uint64_t g_step_us = 0u; /* when the last step of stop_devices() began */
bool g_asked = false, g_stopping = false, g_stopped = false;
bool g_cut = false; /* atomic */
const char *g_cut_why = nullptr;
constexpr uint32_t kLastWordsMs = 50u;

constexpr uint64_t kLogPhys = 0x2000E0000ULL; /* pack.py LOG_PA */
constexpr uint64_t kLogMagic = 0x474F4C3339383654ULL;

/* For whoever starts the next system (start/store.h): this one came to a good end. Memory survives a restart. */
void mark_good_end() noexcept {
    MmioRegion log;
    if (log.map(kLogPhys, 0x1000u) && log.rd64(RL_MAGIC) == kLogMagic) log.wr64(RL_END, RL_END_GOOD);
}

/* The deadline passed while the orderly stop was in stop_devices(): let it go on for as long as it gets anywhere. The other
 * thread cuts the power itself when it is done. */
void wait_for_the_other() noexcept {
    const uint64_t start = now_usec();
    while (!__atomic_load_n(&g_stopped, __ATOMIC_ACQUIRE)) {
        const uint64_t step = __atomic_load_n(&g_step_us, __ATOMIC_ACQUIRE), now = now_usec();
        if (now - (step > start ? step : start) >= kStepMs * 1000ULL || now - start >= kStepsMs * 1000ULL) {
            klog("[MT6893-STOP] stopping the devices hangs\n");
            return;
        }
        kpi_IOSleep(10u);
    }
}

/* Every step ends within a time limit of its own, well below kStepMs. */
template <class Stop> bool step(Stop stop) noexcept {
    __atomic_store_n(&g_step_us, now_usec(), __ATOMIC_RELEASE);
    return stop();
}

/* Storage first: it holds what cannot be had again. Each step has a time limit, so that a stuck device delays the end but
 * does not prevent it. The display only reads memory and may go on. */
void stop_devices() noexcept {
    if (__atomic_exchange_n(&g_stopping, true, __ATOMIC_ACQ_REL)) {
        wait_for_the_other();
        return;
    }
    const uint64_t start = now_usec();
    const bool card = step([] { return mt6893_msdc::quiesce(4000u); });
    const bool ufs = step([] { return mt6893_ufs::quiesce(4000u); });
#ifdef MALUM_WIFI
    if (!step([] { return mt6893_wifi::quiesce_wifi(); })) klog("[MT6893-STOP] Wi-Fi's DMA DOES NOT STOP\n");
#endif
#ifdef MALUM_BLUETOOTH
    if (!step([] { return mt6893_connsys::quiesce_bluetooth(); }))
        klog("[MT6893-STOP] Bluetooth's DMA DOES NOT STOP\n");
#endif
    const bool usb = step([] { return mt6893_usb::quiesce(); });
    const bool gpu = step([] { return mt6893_gpu::quiesce(500u); });
    const bool amplifiers = step([] { return mt6893_safety::amplifiers_off(200u); });
    if (!step([] { return mt6893_charge::quiesce(200u); })) klog("[MT6893-STOP] the input limit STAYS UP\n");
    const bool touch = step([] { return mt6893_touch::quiesce(200u); });
    klog("[MT6893-STOP] microSD %s, UFS %s, USB %s, GPU %s, amplifiers %s, touchscreen %s, after %llu ms\n",
         card ? "idle" : "NOT IDLE", ufs ? "idle" : "NOT IDLE", usb ? "stopped" : "NOT STOPPED",
         gpu ? "stopped" : "NOT STOPPED", amplifiers ? "off" : "NOT CONFIRMED OFF", touch ? "stopped" : "NOT STOPPED",
         (now_usec() - start) / 1000u);
    /* Not after an emergency: a cable starts the device again, and macOS should not come back by itself then. */
    if (card && ufs && !__atomic_load_n(&g_asked, __ATOMIC_ACQUIRE)) mark_good_end();
    if (!__atomic_load_n(&g_asked, __ATOMIC_ACQUIRE)) load_log::print_kept();
    kpi_IOSleep(kConsoleMs);
    __atomic_store_n(&g_stopped, true, __ATOMIC_RELEASE);
}

void orderly_thread(void *) {
    const int rc = kpi_reboot_kernel(kRebootHalt, g_why);
    klog("[MT6893-STOP] the halt was refused (%d): cutting the power at the deadline\n", rc);
}

void last_words(void *) {
    klog("[MT6893-STOP] CUTTING THE POWER NOW: %s\n", g_cut_why);
}

} // namespace

void power_off(const char *why, uint32_t grace_ms, bool orderly) noexcept {
    mt6893_safety::take_clocks_back();
    if (__atomic_exchange_n(&g_asked, true, __ATOMIC_ACQ_REL)) return;
    klog("[MT6893-STOP] POWER OFF: %s. %u s for an orderly stop\n", why, grace_ms / 1000u);
    g_why = why;
    __atomic_store_n(&g_deadline_us, now_usec() + grace_ms * 1000ULL, __ATOMIC_RELEASE);
    if (orderly && !kpi_IOCreateThread(orderly_thread, nullptr))
        klog("[MT6893-STOP] no thread for an orderly stop\n");
}

void cut_power(const char *why) noexcept {
    mt6893_safety::take_clocks_back();
    __atomic_store_n(&g_cut, true, __ATOMIC_RELEASE);
    /* Another thread writes it: somebody may hold the console, and this must not wait for them. */
    g_cut_why = why;
    (void)kpi_IOCreateThread(last_words, nullptr);
    kpi_IOSleep(kLastWordsMs);
    kpi_halt_all_cpus(0);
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
    mt6893_safety::take_clocks_back(); /* first, and also with interrupts off */
    uint64_t daif = 0u;
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
#endif
    if ((daif & 0x80u) != 0u) return; /* interrupts are off: not a thread that may wait */
    if (__atomic_load_n(&mt6893_shutdown::g_cut, __ATOMIC_ACQUIRE)) return;
    klog("[MT6893-STOP] %s\n", reboot ? "restart" : "halt");
    mt6893_shutdown::stop_devices();
}
