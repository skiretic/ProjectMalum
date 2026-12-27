/* Keeps every core of the Retroid Pocket 4 Pro busy for a while, to see whether fan and safety layer hold the temperature.
 *
 * malum_load=300 starts 20 s after the kernel, with eight threads (malum_load_threads) that multiply, load and store without
 * a pause, for 300 s. They have a low priority: whatever else wants to run, does, and they fill what is left of each core. The
 * kext may not use the vector unit, so this is less than the worst that a program could do.
 *
 * Every 5 s the log gets the temperatures, for another half minute after the end, and every 30 s how much each core has done.
 * The load needs malum_safety=1 with the whole fan, and ends by itself when must_end() says so. */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_load.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_load {
namespace {

constexpr uint32_t kStartMs = 20000u, kLogMs = 5000u, kWorkMs = 30000u, kCoolMs = 30000u;
constexpr uint32_t kThreadsMax = 16u, kRounds = 20000u;

uint32_t g_seconds, g_threads;
uint32_t g_run;     /* atomic */
uint32_t g_working; /* atomic: threads that have not ended yet */
uint64_t g_work[8]; /* atomic: bursts by core */

uint32_t argument(const char *name, uint32_t fallback) noexcept {
    int value = 0; /* a number is stored as 32 bits, whatever the buffer */
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) ? static_cast<uint32_t>(value) : fallback;
}

/* Four chains of multiplications, and loads and stores that stay in the first-level cache. About 100 us. */
uint64_t burst(uint64_t (&data)[64], uint64_t seed) noexcept {
    uint64_t a = seed | 1u, b = seed + 3u, c = seed + 5u, d = seed + 7u;
    for (uint32_t i = 0u; i < kRounds; ++i) {
        uint64_t *at = data + (i & 15u) * 4u;
        a = a * 0x9E3779B97F4A7C15ULL + at[0];
        b = b * 0xC2B2AE3D27D4EB4FULL + at[1];
        c = c * 0x165667B19E3779F9ULL + at[2];
        d = d * 0x27D4EB2F165667C5ULL + at[3];
        at[0] = a;
        at[1] = b;
        at[2] = c;
        at[3] = d;
    }
    return a ^ b ^ c ^ d;
}

uint32_t this_core() noexcept {
    uint64_t mpidr = 0u;
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
#endif
    return core_of(mpidr);
}

void work(void *) noexcept {
    constexpr uint32_t kPrecedence = 3u; /* THREAD_PRECEDENCE_POLICY */
    const auto importance = static_cast<uint32_t>(-60);
    const int refused = kpi_thread_policy_set(kpi_current_thread(), kPrecedence, &importance, 1u);
    if (refused == 0) {
        uint64_t data[64] = {}, seed = 1u;
        while (__atomic_load_n(&g_run, __ATOMIC_ACQUIRE) != 0u) {
            seed = burst(data, seed);
            __atomic_fetch_add(&g_work[this_core()], 1u, __ATOMIC_RELAXED);
        }
    } else {
        klog("[MT6893-LOAD] a thread keeps its high priority (%d): not used\n", refused);
    }
    __atomic_fetch_sub(&g_working, 1u, __ATOMIC_RELEASE);
}

int32_t degrees(int32_t mc) noexcept {
    return mc == mt6893_safety::kNoReading ? -1 : (mc + 500) / 1000;
}

void print(const mt6893_safety::Reading &r, uint32_t seconds, bool loaded) noexcept {
    const int32_t *c = r.cpu_mc;
    klog("[MT6893-LOAD] %u s%s: chip %d.%d C, A78 %d %d %d %d, A55 %d %d %d %d, board %d.%d, fan %u, %d mV "
         "%d mA\n",
         seconds, loaded ? "" : " idle", r.soc_mc / 1000, r.soc_mc % 1000 / 100, degrees(c[0]), degrees(c[1]),
         degrees(c[2]), degrees(c[3]), degrees(c[4]), degrees(c[5]), degrees(c[6]), degrees(c[7]),
         r.board_mc / 1000, r.board_mc % 1000 / 100, r.duty, r.mv, r.ma);
}

void print_work(uint64_t (&before)[8], uint32_t ms) noexcept {
    uint32_t rate[8];
    for (uint32_t i = 0u; i < 8u; ++i) {
        const uint64_t now = __atomic_load_n(&g_work[i], __ATOMIC_RELAXED);
        rate[i] = ms == 0u ? 0u : static_cast<uint32_t>((now - before[i]) * 1000u / ms);
        before[i] = now;
    }
    klog("[MT6893-LOAD] rounds a second by core: %u %u %u %u, %u %u %u %u\n", rate[0], rate[1], rate[2],
         rate[3], rate[4], rate[5], rate[6], rate[7]);
}

void conduct(void *) noexcept {
    kpi_IOSleep(kStartMs);
    const uint64_t start = now_usec();
    const auto elapsed = [start] { return static_cast<uint32_t>((now_usec() - start) / 1000u); };
    mt6893_safety::Reading r = mt6893_safety::last_reading();
    const char *why = must_end(r, r.now_ms);
    if (why) {
        klog("[MT6893-LOAD] not started: %s\n", why);
        return;
    }
    klog("[MT6893-LOAD] %u threads for %u s\n", g_threads, g_seconds);
    __atomic_store_n(&g_run, 1u, __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < g_threads; ++i) {
        __atomic_fetch_add(&g_working, 1u, __ATOMIC_ACQ_REL);
        if (!kpi_IOCreateThread(work, nullptr)) __atomic_fetch_sub(&g_working, 1u, __ATOMIC_ACQ_REL);
    }
    uint64_t before[8] = {};
    int32_t hottest = 0, board = 0;
    uint32_t log_at = 0u, work_at = kWorkMs, work_from = 0u, fan = 0u;
    while (!why && elapsed() < g_seconds * 1000u) {
        r = mt6893_safety::last_reading();
        why = must_end(r, r.now_ms);
        if (r.soc_mc > hottest) hottest = r.soc_mc;
        if (r.board_mc > board) board = r.board_mc;
        if (r.duty > fan) fan = r.duty;
        const uint32_t now = elapsed();
        if (now >= log_at) {
            print(r, now / 1000u, true);
            log_at += kLogMs;
        }
        if (now >= work_at) {
            print_work(before, now - work_from);
            work_from = now;
            work_at += kWorkMs;
        }
        kpi_IOSleep(250u);
    }
    const uint32_t ran = elapsed();
    __atomic_store_n(&g_run, 0u, __ATOMIC_RELEASE);
    klog("[MT6893-LOAD] %s after %u s: chip at most %d.%d C, board %d.%d C, fan %u/255%s%s\n",
         why ? "ENDED EARLY" : "done", ran / 1000u, hottest / 1000, hottest % 1000 / 100, board / 1000,
         board % 1000 / 100, fan, why ? ": " : "", why ? why : "");
    for (uint32_t waited = 0u; waited < kCoolMs; waited += kLogMs) {
        kpi_IOSleep(kLogMs);
        print(mt6893_safety::last_reading(), elapsed() / 1000u, false);
    }
    klog("[MT6893-LOAD] end, %u threads still running\n", __atomic_load_n(&g_working, __ATOMIC_ACQUIRE));
}

} // namespace

void start() noexcept {
    g_seconds = argument("malum_load", 0u);
    if (g_seconds == 0u) return;
    if (g_seconds > kSecondsMax) g_seconds = kSecondsMax;
    g_threads = argument("malum_load_threads", 8u);
    if (g_threads == 0u || g_threads > kThreadsMax) g_threads = 8u;
    if (!kpi_IOCreateThread(conduct, nullptr)) klog("[MT6893-LOAD] no thread\n");
}

} // namespace malum::mt6893_load
