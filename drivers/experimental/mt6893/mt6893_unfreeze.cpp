// SPDX-License-Identifier: MIT
/* Watches the desktop. mt6893_unfreeze_policy.hpp decides, and says why; here is what it sees and what it can do.
 *
 * It is a thread of the kernel, so it goes on when WindowServer, launchd or the GPU does not. If the kernel itself
 * stops, the watchdog resets the device (cave.S).
 *
 * Boot-args: malum_unfreeze (mt6893_unfreeze.hpp). malum_unfreeze_sim=N, for tests: 60 s after WindowServer has come it pretends
 * a fault, whatever the display does. 1: no picture gets onto the panel, 2: no answer to the pointer, each until WindowServer
 * has been ended. 3: the frames stop. 4: as 1, and the new WindowServer shows nothing. The answer to it is real. */

#include "mt6893_unfreeze.hpp"

#include "../../../boards/experimental/retroid-pocket-4-pro/boot/crash_report.h"
#include "malum_platform.hpp"
#include "mt6893_display.hpp"
#include "mt6893_safety.hpp"
#include "mt6893_unfreeze_policy.hpp"
#include "vma2_kpi.hpp"

extern "C" {
int kpi_reboot_kernel(int howto, const char *message); /* build_mt6893_kext.py, FOUND_BY_STRINGS */
void kpi_proc_signal(int pid, int signal);             /* and EXTRA_KPI */
int kpi_get_system_inshutdown();
}

namespace malum::mt6893_unfreeze {
namespace {

constexpr int kKill = 9, kRebootNormal = 0;
constexpr uint32_t kRestartMs = 120000u; /* for programs to end and file systems to be unmounted */
constexpr uint32_t kSimAfterMs = 60000u, kCores = 8u;

struct State {
    int32_t pid; /* atomic, as the counters: WindowServer's */
    uint32_t open, clients;
    uint64_t swaps, moves;
    uint32_t mode, sim;
    Moves touch, mouse; /* each only its driver's thread */
    MmioRegion page;    /* crash_report.h */
    uint32_t busy[kCores], idle[kCores];
} g;

template <class T> T get(const T &from) noexcept {
    return __atomic_load_n(&from, __ATOMIC_ACQUIRE);
}
template <class T> void more(T &to) noexcept {
    (void)__atomic_add_fetch(&to, T{1}, __ATOMIC_ACQ_REL);
}

bool is_window_server(int32_t pid) noexcept {
    constexpr char kName[] = "WindowServer";
    char name[20] = {};
    if (pid <= 1) return false;
    kpi_proc_name(pid, name, sizeof(name) - 1);
    for (uint32_t i = 0u; i < sizeof(kName); ++i)
        if (name[i] != kName[i]) return false;
    return true;
}

/* Percent of all cores since the last call. */
uint32_t busy() noexcept {
    constexpr int kCpuLoad = 2; /* PROCESSOR_CPU_LOAD_INFO: user, system, idle, nice */
    const int cores = kpi_ml_get_cpu_count();
    uint64_t busy = 0u, all = 0u;
    for (uint32_t i = 0u; static_cast<int>(i) < cores && i < kCores; ++i) {
        int ticks[4] = {};
        uint32_t count = 4u;
        void *host = nullptr, *const cpu = kpi_cpu_to_processor(static_cast<int>(i));
        if (!cpu || kpi_processor_info(cpu, kCpuLoad, &host, ticks, &count) != 0) continue;
        const uint32_t b = static_cast<uint32_t>(ticks[0]) + static_cast<uint32_t>(ticks[1]);
        const auto idle = static_cast<uint32_t>(ticks[2]);
        busy += b - g.busy[i];
        all += (b - g.busy[i]) + (idle - g.idle[i]);
        g.busy[i] = b;
        g.idle[i] = idle;
    }
    return all == 0u ? 0u : static_cast<uint32_t>(busy * 100u / all);
}

void pretend(Sample &s) noexcept {
    static uint64_t since;
    static uint32_t clients;
    static Sample first;
    if (since == 0u && s.client) {
        since = s.now_ms;
        clients = s.clients;
    }
    if (g.sim == 0u || since == 0u || s.now_ms - since < kSimAfterMs) {
        first = s;
        return;
    }
    const bool again = s.clients != clients;
    if (again && g.sim < 3u) return;
    s.on = true;
    if (g.sim == 3u) {
        s.frames = first.frames;
    } else if (g.sim == 2u) {
        s.pointer = true;
        s.swaps = first.swaps;
        s.moves = s.now_ms;
    } else {
        s.waiting = true;
        s.pictures = first.pictures;
        if (g.sim > 3u) s.swaps = first.swaps;
    }
}

Sample look() noexcept {
    const mt6893_display::Life life = mt6893_display::life();
    Sample s;
    s.now_ms = now_usec() / 1000u;
    s.on = life.on;
    s.client = get(g.open) != 0u;
    s.waiting = life.waiting;
    s.pointer = life.pointer;
    s.stopping = kpi_get_system_inshutdown() != 0;
    s.busy = busy();
    s.frames = life.frames;
    s.pictures = life.pictures;
    s.swaps = get(g.swaps);
    s.moves = get(g.moves);
    s.clients = get(g.clients);
    pretend(s);
    return s;
}

/* For the report after the next start, also if that comes in order. */
void note(Why why) noexcept {
    if (g.page.valid()) g.page.wr64(CR_FREEZE, CR_FROZEN + static_cast<uint32_t>(why));
}

void restart_thread(void *) noexcept {
    const int rc = kpi_reboot_kernel(kRebootNormal, "the desktop stands still");
    klog("[MT6893-UNFREEZE] the restart was refused (%d)\n", rc);
}

/* Returns only if nothing helps. */
void restart_mac(Why why) noexcept {
    const uint64_t before = g.page.valid() ? g.page.rd64(CR_RESTARTS) : kRestarts;
    if (before >= kRestarts) {
        klog("[MT6893-UNFREEZE] %s. Restarted %llu times in a row already: IT STAYS LIKE THIS\n", text(why),
             before);
        return;
    }
    g.page.wr64(CR_RESTARTS, before + 1u);
    note(why);
    klog("[MT6893-UNFREEZE] STANDS STILL: %s. Restarting the Mac\n", text(why));
    if (!kpi_IOCreateThread(restart_thread, nullptr)) klog("[MT6893-UNFREEZE] no thread\n");
    kpi_IOSleep(kRestartMs);
    klog("[MT6893-UNFREEZE] the restart does not come to an end: the watchdog has to\n");
    mt6893_safety::end_run(0u);
}

void end_window_server(Why why) noexcept {
    const int32_t pid = get(g.pid);
    note(why);
    klog("[MT6893-UNFREEZE] STANDS STILL: %s. Ending WindowServer (%d)\n", text(why), pid);
    if (is_window_server(pid)) kpi_proc_signal(pid, kKill); /* else it is gone, and a new one is expected */
}

void watch(void *) noexcept {
    Policy policy;
    bool counted = false;
    (void)busy();
    for (;;) {
        kpi_IOSleep(kStepMs);
        const Answer answer = policy.step(look());
        if (policy.good() && !counted) {
            counted = true;
            if (g.page.valid()) g.page.wr64(CR_RESTARTS, 0u);
        }
        if (answer.step == Step::Nothing) continue;
        if (answer.step == Step::Recovered) {
            klog("[MT6893-UNFREEZE] the new WindowServer shows its desktop\n");
        } else if (g.mode < 2u) {
            klog("[MT6893-UNFREEZE] only a message: %s. Would %s\n", text(answer.why),
                 answer.step == Step::RestartMac ? "restart the Mac" : "end WindowServer");
            policy.forget();
            kpi_IOSleep(kGapMs * 12u); /* a minute until the next one */
        } else if (answer.step == Step::EndWindowServer) {
            end_window_server(answer.why);
        } else {
            restart_mac(answer.why);
            return;
        }
    }
}

uint32_t argument(const char *name) noexcept {
    int value = 0; /* a number is stored as 32 bits, whatever the buffer */
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) && value > 0 ? static_cast<uint32_t>(value)
                                                                            : 0u;
}

} // namespace

int32_t opened() noexcept {
    const int32_t pid = kpi_proc_pid(kpi_current_proc());
    if (!is_window_server(pid)) return 0;
    if (__atomic_exchange_n(&g.pid, pid, __ATOMIC_ACQ_REL) != pid) {
        __atomic_store_n(&g.open, 0u, __ATOMIC_RELEASE);
        more(g.clients);
    }
    more(g.open);
    return pid;
}
void closed(int32_t pid) noexcept {
    if (pid == 0 || pid != get(g.pid) || get(g.open) == 0u) return;
    (void)__atomic_sub_fetch(&g.open, 1u, __ATOMIC_ACQ_REL);
}
void swapped() noexcept {
    more(g.swaps);
}
void pointer_to(uint32_t x, uint32_t y) noexcept {
    if (g.touch.to(static_cast<int32_t>(x), static_cast<int32_t>(y))) more(g.moves);
}
void pointer_by(int32_t dx, int32_t dy) noexcept {
    if (g.mouse.by(dx, dy)) more(g.moves);
}

void start() noexcept {
    g.mode = argument("malum_unfreeze");
    g.sim = argument("malum_unfreeze_sim");
    if (g.mode == 0u) return;
    if (!mt6893_display::running()) {
        klog("[MT6893-UNFREEZE] off: no display for WindowServer\n");
        return;
    }
    if (g.page.map(CR_PA, CR_SIZE) && !cr_like(g.page.rd64(CR_MAGIC), CR_MAGIC_VALUE)) g.page = {};
    klog("[MT6893-UNFREEZE] watching the desktop%s%s; restarts in a row: %llu\n",
         g.mode < 2u ? ", messages only" : "", g.sim != 0u ? ", WITH A SIMULATED FAULT" : "",
         g.page.valid() ? g.page.rd64(CR_RESTARTS) : 0u);
    if (!kpi_IOCreateThread(watch, nullptr)) klog("[MT6893-UNFREEZE] no thread\n");
}

} // namespace malum::mt6893_unfreeze
