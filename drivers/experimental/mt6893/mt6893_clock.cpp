// SPDX-License-Identifier: MIT
/* The CPU clocks of the Retroid Pocket 4 Pro.
 *
 * A small processor in the chip (MCUPM) sets clocks and voltages. Linux started it and gave it the table that Linux uses
 * itself; both stay over kexec. A request is the number of a row in that table, one word for each cluster, and this file
 * never writes anything else. So no clock and no voltage can result that Linux does not use on the same device.
 * After a start without Linux mt6893_clock_start.cpp has given it the chip maker's table, and only the rows up to its
 * voltage limit are asked for.
 *
 * Boot-args: malum_cpu=1 lets every cluster go up row by row, as long as mt6893_clock_policy.hpp sees no reason against it.
 * malum_cpu_mhz=2000 is the fastest that any cluster may get. malum_cpu=2 does the same without a clock firmware and
 * writes nothing (QEMU). Needs malum_safety=1 without malum_fan_max.
 *
 * Whatever does not fit ends it for good, with the start rows: a table or a guard word that changes, a firmware that does
 * not do what it was asked, a thread that stands still.
 *
 * Sources of the hardware facts: mt6893_clock_start.cpp. */

#include <stddef.h>
#include <stdint.h>

#include "../../../boards/experimental/retroid-pocket-4-pro/boot/cores.h"
#include "../../../boards/experimental/retroid-pocket-4-pro/boot/crash_report.h"
#include "malum_platform.hpp"
#include "mt6893_backlight.hpp"
#include "mt6893_clock.hpp"
#include "mt6893_clock_policy.hpp"
#include "mt6893_clock_start.hpp"
#include "mt6893_safety.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_clock {
namespace {

constexpr size_t kSramSize = 0x1400u, kPageSize = 0x1000u;
constexpr uint32_t kEveryMs = 50u;
constexpr uint32_t kAnswerMs = 500u;   /* the firmware takes a few ms */
constexpr uint64_t kAliveUs = 500000u; /* check() */
constexpr uint32_t kLogMs = 1000u, kStateMs = 60000u;
constexpr uint32_t kGuardAt[] = {0u, 4u, 8u, 12u, 0x2A0u};
constexpr uint32_t kGuard[] = {0x55AA55AAu, 0xAA55AA55u, 0x55AA55AAu, 0xAA55AA55u, 0x55AA55AAu};

struct Driver {
    MmioRegion sram, page; /* the page: cores.h */
    MmioRegion kept; /* crash_report.h */
    bool keeps;
    bool simulated;
    uint32_t clusters; /* the ones whose cores macOS runs */
    uint32_t allowed;  /* atomic */
    Table table;
    uint32_t most_volt; /* steps; 0: Linux started the firmware, and its table is the limit */
    uint32_t start[kClusters], top[kClusters];
    uint32_t asked[kClusters]; /* atomic */
    uint32_t ready, latched;   /* atomic */
    uint64_t alive_us;         /* atomic */
    uint32_t why, at_top, settled_ms;
    Governor governor;
} constinit g{}; /* nothing in the kernel runs constructors */

template <class T> T get(const T &v) noexcept {
    return __atomic_load_n(&v, __ATOMIC_ACQUIRE);
}
template <class T, class V> void put(T &v, V value) noexcept {
    __atomic_store_n(&v, static_cast<T>(value), __ATOMIC_SEQ_CST);
}

uint32_t argument(const char *name, uint32_t fallback) noexcept {
    int value = 0; /* a number is stored as 32 bits, whatever the buffer */
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) ? static_cast<uint32_t>(value) : fallback;
}

/* For read_log.py, also after a panic. */
void note() noexcept {
    const uint64_t rows =
        CORE_ROWS(get(g.asked[0]), get(g.asked[1]), get(g.asked[2]), get(g.latched));
    g.page.wr64(8u * CH_ROWS, rows);
    if (g.keeps) g.kept.wr64(CR_ROWS, rows);
}

void ask(uint32_t cluster, uint32_t row) noexcept {
    put(g.asked[cluster], row);
    if (!g.simulated) g.sram.wr32(CLOCK_WANTED(cluster), row);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory"); /* the request is out before anybody looks at g.latched again */
#endif
}

/* Null, or what Linux's driver would not have left like this. */
const char *read_table(Table &t) noexcept {
    for (uint32_t i = 0u; i < 5u; ++i)
        if (g.sram.rd32(kGuardAt[i]) != kGuard[i]) return "a guard word is wrong";
    for (uint32_t c = 0u; c < kClusters; ++c)
        for (uint32_t r = 0u; r < kRows; ++r)
            t.word[c][r] = g.sram.rd32(CLOCK_TABLE(c) + 4u * r);
    for (uint32_t c = 0u; c < kClusters; ++c)
        if (!t.good(c)) return "the table is not one of Linux's";
    return nullptr;
}

/* Does the firmware still run a cluster faster than the start rows, whatever it was asked for? */
bool still_fast() noexcept {
    for (uint32_t c = 0u; !g.simulated && c < kClusters; ++c)
        if ((g.clusters >> c & 1u) != 0u && g.sram.rd32(CLOCK_NOW(c)) < g.start[c]) return true;
    return false;
}

/* Null, or why the firmware can no longer be relied on. */
const char *look(uint32_t now_ms) noexcept {
    if (g.simulated) return nullptr;
    for (uint32_t i = 0u; i < 5u; ++i)
        if (g.sram.rd32(kGuardAt[i]) != kGuard[i]) return "a guard word has changed";
    if (g.most_volt != 0u)
        if (const char *wrong =
                mt6893_clock_start::wrong_supplies(g.governor.settled_ms(now_ms) >= kAnswerMs))
            return wrong;
    for (uint32_t c = 0u; c < kClusters; ++c) {
        if ((g.clusters >> c & 1u) == 0u) continue;
        const uint32_t row = get(g.asked[c]);
        if (g.sram.rd32(CLOCK_TABLE(c) + 4u * row) != g.table.word[c][row]) return "the table has changed";
        const bool others = g.sram.rd32(CLOCK_WANTED(c)) != row;
        const bool late = g.governor.settled_ms(now_ms) >= kAnswerMs && g.sram.rd32(CLOCK_NOW(c)) != row;
        /* to_start_rows() may have come in between, from another thread: then the request is new, and the firmware has had no time
         * for it. It sets g.latched before it asks, so whoever sees its request sees that, too. */
        if ((others || late) && get(g.latched) == 0u)
            return others ? "somebody else asks for clocks" : "the firmware does not follow";
    }
    return nullptr;
}

void print(Why why, const mt6893_safety::Reading &r) noexcept {
    klog("[MT6893-CPU] %u %u %u MHz: %s. chip %d, board %d, fan %u, %d mV %d mA, %u ms old\n",
         g.table.mhz(0u, get(g.asked[0])), g.table.mhz(1u, get(g.asked[1])), g.table.mhz(2u, get(g.asked[2])),
         name(why), r.soc_mc, r.board_mc, r.duty, r.mv, r.ma, r.now_ms - r.at_ms);
}

/* The bus follows the A78, so the supply that it shares with the A55 has to rise with them. Nobody has seen that yet. */
bool only_a78_fast(uint32_t now_ms) noexcept {
    if (g.most_volt == 0u || g.governor.settled_ms(now_ms) < kAnswerMs || get(g.asked[0]) < g.start[0])
        return false;
    for (uint32_t c = 1u; c < kClusters; ++c)
        if ((g.clusters >> c & 1u) != 0u && g.top[c] < g.start[c] && get(g.asked[c]) == g.top[c]) return true;
    return false;
}

void run(void *) noexcept {
    bool shown = false;
    uint32_t printed_ms = 0u;
    Why printed = Why::NotAllowed;
    bool pending = true;
    for (;;) {
        put(g.alive_us, now_usec());
        const mt6893_safety::Reading r = mt6893_safety::last_reading();
        const uint32_t allowed = get(g.allowed) & g.clusters;
        mt6893_safety::clocks_up(allowed != 0u);
        const Why why = g.governor.step(r, allowed);
        for (uint32_t c = 0u; c < kClusters; ++c) {
            const uint32_t row = g.governor.row(c);
            /* Not after to_start_rows(): in a panic this core may be stopped before it can take the row back. */
            if (get(g.latched) != 0u) break;
            if ((g.clusters >> c & 1u) == 0u || row == get(g.asked[c])) continue;
            ask(c, row);
            pending = true;
        }
        note();
        const char *wrong = look(r.now_ms);
        if (wrong) klog("[MT6893-CPU] GIVES UP: %s\n", wrong);
        if (wrong) to_start_rows();
        if (get(g.latched) != 0u) {
            /* Somebody else's to_start_rows() may have come between ask()'s two steps: the register then has the row
             * from here, but g.asked has the start row. */
            for (uint32_t c = 0u; !g.simulated && c < kClusters; ++c)
                if ((g.clusters >> c & 1u) != 0u && g.sram.rd32(CLOCK_WANTED(c)) < g.start[c])
                    ask(c, g.start[c]);
            break;
        }
        if (!shown && only_a78_fast(r.now_ms)) {
            mt6893_clock_start::print_shared_supply();
            shown = true;
        }
        put(g.why, static_cast<uint32_t>(why));
        put(g.at_top, g.governor.at_top(allowed));
        put(g.settled_ms, g.governor.settled_ms(r.now_ms));
        if (why != printed) pending = true;
        if ((pending && r.now_ms - printed_ms >= kLogMs) || r.now_ms - printed_ms >= kStateMs) {
            print(why, r);
            printed = why;
            printed_ms = r.now_ms;
            pending = false;
        }
        kpi_IOSleep(kEveryMs);
    }
    klog("[MT6893-CPU] start rows until the next start\n");
    /* The chip may still have to go below them. */
    for (;;) {
        put(g.alive_us, now_usec());
        const mt6893_safety::Reading r = mt6893_safety::last_reading();
        mt6893_safety::clocks_up(still_fast());
        for (uint32_t c = 0u; c < kClusters; ++c) {
            if ((g.clusters >> c & 1u) == 0u) continue;
            const uint32_t row = get(g.asked[c]);
            if (r.soc_ok && r.soc_mc >= kSlowestMc && row != kSlowest)
                ask(c, kSlowest);
            else if (trusted(r, 3000u) && r.soc_mc < kDownMc && row > g.start[c])
                ask(c, g.start[c]);
        }
        note();
        kpi_IOSleep(200u);
    }
}

/* A table for malum_cpu=2, with the ends of the real one. */
void pretend_table() noexcept {
    constexpr uint32_t least[kClusters] = {500u, 437u, 659u};
    for (uint32_t c = 0u; c < kClusters; ++c)
        for (uint32_t r = 0u; r < kRows; ++r)
            g.table.word[c][r] =
                (160u - 4u * r) << 16 | (kTopMhz[c] - (kTopMhz[c] - least[c]) * r / kSlowest);
}

const char *prepare() noexcept {
    if (!g.page.map(CORES_PA, kPageSize) || g.page.rd64(8u * CH_MAGIC) != CORES_MAGIC)
        return "the loader left no record of the cores";
    g.keeps = g.kept.map(CR_PA, CR_SIZE) && cr_like(g.kept.rd64(CR_MAGIC), CR_MAGIC_VALUE);
    const auto cores = g.simulated ? 0xFFu : static_cast<uint32_t>(g.page.rd64(8u * CH_MASK));
    if (g.simulated) {
        pretend_table();
    } else {
        using mt6893_clock_start::Outcome;
        const Outcome begun = mt6893_clock_start::outcome();
        if (begun == Outcome::Refused || begun == Outcome::Failed) return mt6893_clock_start::why();
        if (begun == Outcome::Started) g.most_volt = mt6893_clock_start::most_steps();
        const uint64_t sram = g.page.rd64(8u * CH_CSRAM_PA);
        if (sram == 0u || !g.sram.map(sram, kSramSize)) return "there is no clock firmware";
        const char *wrong = read_table(g.table);
        if (wrong) return wrong;
    }
    const uint32_t limit = argument("malum_cpu_mhz", 2600u);
    uint32_t top[kClusters];
    for (uint32_t core = 0u; core < CORES_MAX; ++core)
        if ((cores >> core & 1u) != 0u) g.clusters |= 1u << core_cluster(core);
    if (!g.simulated) {
        /* Linux told the firmware that a cluster is off once its last core had stopped. The loader takes that back, but only
         * for a cluster that it was given a clock for (pack.py --mhz); the first core's was never off. */
        const uint32_t on =
            g.most_volt != 0u ? (1u << kClusters) - 1u /* mt6893_clock_start.cpp has announced all */
                              : static_cast<uint32_t>(g.page.rd64(8u * CH_CLUSTERS)) |
                                    1u << core_cluster(static_cast<uint32_t>(g.page.rd64(8u * CH_BOOT)) & 7u);
        const uint32_t left = g.clusters & ~on;
        for (uint32_t c = 0u; c < kClusters; ++c)
            if ((left >> c & 1u) != 0u && g.table.mhz(c, g.sram.rd32(CLOCK_NOW(c)) & kSlowest) > kCalmMhz)
                return "a cluster runs fast and is not announced to the firmware: nobody could slow it down";
        if (left != 0u)
            klog("[MT6893-CPU] clusters %#x are not announced to the firmware: they stay as they are\n",
                 left);
        g.clusters &= on;
    }
    for (uint32_t c = 0u; c < kClusters; ++c) {
        /* The loader waited for the firmware to answer; a cluster whose mark is still there never got one. */
        if (!g.simulated && (g.clusters >> c & 1u) != 0u && g.sram.rd32(CLOCK_POWER(c)) != 0u)
            return "a cluster is not announced to the firmware";
        g.start[c] = g.simulated ? g.table.row(c, 1370u) : g.sram.rd32(CLOCK_WANTED(c));
        if (g.start[c] >= kRows) return "a request is no row";
        /* Rows that Linux picked for a busy moment are no place to fall back to. */
        const uint32_t calm = g.table.row(c, kCalmMhz);
        if (g.start[c] < calm) g.start[c] = calm;
        g.asked[c] = g.simulated ? g.start[c] : g.sram.rd32(CLOCK_WANTED(c));
        top[c] = (g.clusters >> c & 1u) != 0u ? g.table.row(c, limit) : g.start[c];
        while (g.most_volt != 0u && top[c] < kSlowest && g.table.word[c][top[c]] >> 16 > g.most_volt)
            ++top[c];
        g.top[c] = top[c];
    }
    g.governor.begin(g.start, top, 0u);
    return nullptr;
}

bool given_up() noexcept {
    return get(g.latched) != 0u;
}

constexpr mt6893_safety::ClockDriver kDriver = {check, to_start_rows, still_fast, given_up};

} // namespace

void to_start_rows() noexcept {
    put(g.latched, 1u);
    if (get(g.ready) == 0u) return;
    for (uint32_t c = 0u; c < kClusters; ++c)
        if ((g.clusters >> c & 1u) != 0u && get(g.asked[c]) < g.start[c]) ask(c, g.start[c]);
    note();
}

bool check(uint64_t now_us) noexcept {
    if (get(g.ready) == 0u) return true;
    const uint64_t alive = get(g.alive_us);
    if (now_us <= alive || now_us - alive <= kAliveUs) return true;
    if (get(g.latched) == 0u) klog("[MT6893-CPU] THE CLOCKS' THREAD STANDS STILL: start rows\n");
    to_start_rows();
    return still_fast(); /* the fast readings and the fan have to stay until it is not */
}

State state() noexcept {
    State s = {};
    s.runs = get(g.ready) != 0u && get(g.latched) == 0u;
    if (get(g.ready) == 0u) return s;
    s.simulated = g.simulated;
    s.at_top = get(g.at_top) != 0u;
    s.why = get(g.why);
    s.settled_ms = get(g.settled_ms);
    for (uint32_t c = 0u; c < kClusters; ++c)
        s.mhz[c] = g.table.mhz(c, get(g.asked[c]));
    return s;
}

bool now_mhz(uint32_t (&mhz)[3]) noexcept {
    if (get(g.ready) == 0u || g.simulated) return false;
    for (uint32_t c = 0u; c < kClusters; ++c) {
        const uint32_t row = g.sram.rd32(CLOCK_NOW(c));
        if (row >= kRows) return false;
        mhz[c] = g.table.mhz(c, row);
    }
    return true;
}

void allow(uint32_t clusters) noexcept {
    put(g.allowed, clusters);
}

void start() noexcept {
    const uint32_t mode = argument("malum_cpu", 0u);
    if (mode == 0u) return;
    g.simulated = mode == 2u;
    put(g.allowed, (1u << kClusters) - 1u);
    const char *why = prepare();
    if (why) {
        klog("[MT6893-CPU] the clocks stay as they are: %s\n", why);
        return;
    }
    klog("[MT6893-CPU] start at %u %u %u MHz%s\n", g.table.mhz(0u, g.start[0]), g.table.mhz(1u, g.start[1]),
         g.table.mhz(2u, g.start[2]), g.simulated ? ", SIMULATED" : "");
    put(g.alive_us, now_usec());
    put(g.ready, 1u);
    mt6893_safety::set_clock_driver(&kDriver);
    if (!kpi_IOCreateThread(run, nullptr)) {
        klog("[MT6893-CPU] no thread\n");
        to_start_rows();
    }
}

} // namespace malum::mt6893_clock

/* Every panic passes through here, on its way into panic_trap_to_debugger() (build_mt6893_kext.py, hook_calls()). After
 * it no thread watches the temperatures any more, and the watchdog may take half a minute to reset the device. */
extern "C" void malum_mt6893_panicked() {
    malum::mt6893_backlight::panicked();
    malum::mt6893_clock::to_start_rows();
    malum::mt6893_safety::panicked();
}
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
__asm__(".pushsection .text.malum_hooks,\"ax\"\n"
        ".p2align 2\n"
        ".globl malum_mt6893_panic_hook\n"
        "malum_mt6893_panic_hook:\n"
        "  stp  x29, x30, [sp, #-96]!\n"
        "  mov  x29, sp\n"
        "  stp  x0, x1, [sp, #16]\n"
        "  stp  x2, x3, [sp, #32]\n"
        "  stp  x4, x5, [sp, #48]\n"
        "  stp  x6, x7, [sp, #64]\n"
        "  str  x8, [sp, #80]\n"
        "  bl   malum_mt6893_panicked\n"
        "  ldp  x0, x1, [sp, #16]\n"
        "  ldp  x2, x3, [sp, #32]\n"
        "  ldp  x4, x5, [sp, #48]\n"
        "  ldp  x6, x7, [sp, #64]\n"
        "  ldr  x8, [sp, #80]\n"
        "  ldp  x29, x30, [sp], #96\n"
        "  b    kpi_panic_trap\n"
        ".popsection\n");
#endif
