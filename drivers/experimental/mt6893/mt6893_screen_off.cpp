// SPDX-License-Identifier: MIT
/* The Retroid Pocket 4 Pro with its display switched off by macOS, but awake: the Mac's own sleep is not used (mt6893_awake.cpp).
 *
 * Ten seconds after the display went off, the parts that malum_screen_off names rest. Radio, storage, charging, the watchdog and the
 * safety layer are none of them: the layer looks as often as its own rules say, which is once a second at the start rows, and its limits
 * do not know about the screen. When the display comes on, or the power key is pressed, screen() and hurry() undo everything themselves;
 * the thread here only decides when to rest, and prints.
 *
 * Boot-arg: malum_screen_off, a sum of the parts in mt6893_screen_off.hpp; 15 is all of them, 16 only measures. */

#include "mt6893_screen_off.hpp"

#include "irq_kernel.hpp"
#include "irq_wait.hpp"
#include "malum_platform.hpp"
#include "mt6893_clock.hpp"
#include "mt6893_display.hpp"
#include "mt6893_gpu_clock.hpp"
#include "mt6893_safety.hpp"
#include "mt6893_screen_off_policy.hpp"

namespace malum::mt6893_screen_off {
namespace {

constexpr uint32_t kCores = 8u, kAllClusters = 7u;
constexpr int kCpuLoad = 2; /* PROCESSOR_CPU_LOAD_INFO: user, system, idle, nice */
constexpr uint32_t kReportMs = 300000u;
constexpr uint32_t kStaleMs = 5000u;

uint32_t g_parts, g_screen_on = 1u, g_hurries; /* atomic */
DeviceInterrupt g_wake;

uint32_t argument(const char *name) noexcept {
    int value = 0;
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) ? static_cast<uint32_t>(value) : 0u;
}
uint32_t now_ms() noexcept {
    return static_cast<uint32_t>(now_usec() / 1000u);
}

/* All that screen() and hurry() have to do. Whoever starts a rest looks at what they changed afterwards, so one of the two sees the
 * other. */
void awake() noexcept {
    __atomic_store_n(&g_resting, 0u, __ATOMIC_SEQ_CST);
    if ((__atomic_load_n(&g_parts, __ATOMIC_ACQUIRE) & kClocks) != 0u) mt6893_clock::allow(kAllClusters);
    mt6893_display::rest(false);
    mt6893_gpu::clock_wake(); /* its thread then looks at g_resting */
}

/* Ticks in which any core worked. */
uint32_t busy_ticks() noexcept {
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < kCores; ++i) {
        int ticks[4] = {};
        uint32_t count = 4u;
        void *host = nullptr;
        void *cpu = kpi_cpu_to_processor(static_cast<int>(i));
        if (cpu && kpi_processor_info(cpu, kCpuLoad, &host, ticks, &count) == 0)
            sum += static_cast<uint32_t>(ticks[0]) + static_cast<uint32_t>(ticks[1]) +
                   static_cast<uint32_t>(ticks[3]);
    }
    return sum;
}

struct Meter {
    uint32_t from_ms = 0u;
    int32_t from_uah = 0;
    void begin() noexcept {
        from_ms = now_ms();
        from_uah = mt6893_safety::last_reading().charge_uah;
    }
    void print(const char *what) const noexcept {
        const mt6893_safety::Reading r = mt6893_safety::last_reading();
        const uint32_t ms = now_ms() - from_ms;
        const int32_t uah = r.charge_uah - from_uah;
        klog("[MT6893-SCREEN] %s: %u s in the dark, %d uAh into the battery, %d mA on average; now %d mV, "
             "chip %d, board %d, fan %u/255%s\n",
             what, ms / 1000u, uah, mean_ma(uah, ms), r.mv, r.soc_mc, r.board_mc, r.duty,
             r.now_ms - r.at_ms > kStaleMs ? ", OLD READING" : "");
    }
};

void thread(void *) noexcept {
    Policy policy;
    Meter meter;
    uint32_t hurries = 0u, looked_ms = now_ms(), ticks = busy_ticks(), reported_ms = 0u;
    bool resting = false, slow = false;
    for (;;) {
        const uint32_t ticket = g_wake.ticket();
        const uint32_t asked = __atomic_load_n(&g_hurries, __ATOMIC_SEQ_CST);
        const bool on = __atomic_load_n(&g_screen_on, __ATOMIC_SEQ_CST) != 0u;
        const uint32_t now = now_ms();
        if (asked != hurries) {
            hurries = asked;
            policy.hurry(now);
        }
        const uint32_t worked = busy_ticks();
        const Decision d = policy.step(now, on, busy_thousandths(worked - ticks, now - looked_ms));
        ticks = worked;
        looked_ms = now;
        const uint32_t parts = __atomic_load_n(&g_parts, __ATOMIC_ACQUIRE);
        if (d.resting && !resting) {
            meter.begin();
            reported_ms = now;
            klog("[MT6893-SCREEN] the screen is off: parts %#x rest\n", parts & kParts);
        }
        if (d.resting) {
            const uint32_t rest = d.slow ? parts & kParts : parts & kParts & ~static_cast<uint32_t>(kClocks);
            if (d.slow != slow && resting && (parts & kClocks) != 0u)
                klog("[MT6893-SCREEN] %s\n",
                     d.slow ? "no more work: start rows" : "work in the dark: the clocks may go up");
            __atomic_store_n(&g_resting, rest, __ATOMIC_SEQ_CST);
            if ((parts & kClocks) != 0u) mt6893_clock::allow((rest & kClocks) != 0u ? 0u : kAllClusters);
            mt6893_display::rest((rest & kFrames) != 0u);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (__atomic_load_n(&g_screen_on, __ATOMIC_SEQ_CST) != 0u ||
                __atomic_load_n(&g_hurries, __ATOMIC_SEQ_CST) != asked)
                awake();
            if (now - reported_ms >= kReportMs) {
                reported_ms = now;
                meter.print("still off");
            }
        } else if (resting) {
            awake(); /* it is, by now */
            meter.print(on ? "the screen is on" : "somebody wants the screen");
        }
        resting = d.resting;
        slow = d.slow;
        (void)g_wake.sleep(ticket, on ? 60000000u : kLookMs * 1000u);
    }
}

} // namespace

void screen(bool on) noexcept {
    if (__atomic_load_n(&g_parts, __ATOMIC_ACQUIRE) == 0u) return;
    __atomic_store_n(&g_screen_on, on ? 1u : 0u, __ATOMIC_SEQ_CST);
    if (on) awake();
    g_wake.signal();
}

void hurry() noexcept {
    if (__atomic_load_n(&g_parts, __ATOMIC_ACQUIRE) == 0u) return;
    (void)__atomic_fetch_add(&g_hurries, 1u, __ATOMIC_SEQ_CST);
    awake();
    g_wake.signal();
}

void start() noexcept {
    uint32_t parts = argument("malum_screen_off") & (kParts | kMeasure);
    if (parts == 0u) return;
    if ((parts & kClocks) != 0u && argument("malum_load") != 0u) {
        klog("[MT6893-SCREEN] malum_load decides about the clocks\n");
        parts = (parts & ~static_cast<uint32_t>(kClocks)) | kMeasure;
    }
    if (!g_wake.enable()) return;
    __atomic_store_n(&g_screen_on, mt6893_display::is_on() ? 1u : 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_parts, parts, __ATOMIC_RELEASE);
    if (!kpi_IOCreateThread(thread, nullptr)) {
        __atomic_store_n(&g_parts, 0u, __ATOMIC_RELEASE);
        klog("[MT6893-SCREEN] no thread\n");
        return;
    }
    klog("[MT6893-SCREEN] with the screen off for %u s, parts %#x rest%s\n", kAfterMs / 1000u, parts & kParts,
         (parts & kMeasure) != 0u ? ", and the battery is measured" : "");
}

} // namespace malum::mt6893_screen_off
