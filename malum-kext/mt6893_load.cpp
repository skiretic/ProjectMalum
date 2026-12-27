/* Keeps every core of the Retroid Pocket 4 Pro busy for a while, to see whether fan, safety layer and clocks hold the
 * temperature, and whether the cores still count right.
 *
 * malum_load=300 starts 20 s after the kernel, with eight threads (malum_load_threads) that work without a pause, for 300 s.
 * They have a low priority: whatever else wants to run, does, and they fill what is left of each core. Each round is half
 * integers, half vectors, with a result that is known: the first round's, at the start rows. A different one ends the test.
 *
 * malum_load_plan, with malum_cpu=1:
 *   1  the clusters one after the other: up to the top, 60 s there, back
 *   2  all clusters up, until something says "no further"
 *   3  all clusters up, for the whole time (also without a plan)
 *   4  1, then 2, then 3 for 300 s: about eleven minutes, malum_load=720
 *   5  which limit gives the most work: each cluster alone at the top for 15 s, then all of them for 210 s with each of
 *      kLimits, always from the start rows. About 13 minutes, malum_load=800. The results come at the very end.
 *
 * Every 5 s the log gets the temperatures, for another half minute after the end, and every 30 s how much each core has done
 * and its clock. The load needs malum_safety=1 with the whole fan, and ends by itself when must_end() says so, and when a
 * core's clock is not the one that the clock firmware was asked for. */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_clock.hpp"
#include "mt6893_clock_policy.hpp"
#include "mt6893_load.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_load {
namespace {

constexpr uint32_t kStartMs = 20000u, kLogMs = 5000u, kWorkMs = 30000u, kCoolMs = 30000u;
constexpr uint32_t kThreadsMax = 16u, kRounds = 10000u, kVectorRounds = 6000u, kAdditions = 32768u;
constexpr uint32_t kNoBatteryMs = 5000u; /* one reading that fails is harmless */
constexpr uint32_t kAtTopMs = 60000u,
                   kUpMs = 60000u; /* plan 1: there, and the most that the way up may take */
/* A row is there for at least two seconds, and each one is checked: wait after a change, then so many wrong
 * comparisons in a row, a quarter of a second apart. */
constexpr uint32_t kClockMs = 600u, kWrongMax = 4u;

uint32_t g_seconds, g_threads;
uint32_t g_run;      /* atomic */
uint32_t g_working;  /* atomic: threads that have not ended yet */
uint64_t g_work[8];  /* atomic: bursts by core */
uint32_t g_khz[8];   /* atomic: the fastest that a core was measured at since somebody took the number */
uint64_t g_known[2]; /* atomic: what a burst has to give, 0: nobody knows yet */
uint32_t g_wrong;    /* atomic: bursts that gave something else */
uint32_t g_plan;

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

void measure_clock() noexcept {
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
    const uint32_t core = this_core();
    uint64_t from, to, hz, x = 0u, n = kAdditions / 64u;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    __asm__ volatile("isb\n mrs %0, cntvct_el0\n"
                     "1: .rept 64\n add %2, %2, #1\n .endr\n subs %3, %3, #1\n b.ne 1b\n"
                     "isb\n mrs %1, cntvct_el0"
                     : "=&r"(from), "=&r"(to), "+r"(x), "+r"(n)::"cc");
    if (this_core() != core) return;
    const uint32_t now = khz(kAdditions, to - from, hz); /* an interrupt in between only makes it slower */
    if (now > __atomic_load_n(&g_khz[core], __ATOMIC_RELAXED))
        __atomic_store_n(&g_khz[core], now, __ATOMIC_RELAXED);
#endif
}

/* All threads have to give the same. The first one sets it, at the start rows: nothing goes up before that. */
void compare(uint32_t which, uint64_t result) noexcept {
    uint64_t known = 0u;
    if (__atomic_compare_exchange_n(&g_known[which], &known, result, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE) ||
        known == result)
        return;
    const uint32_t before = __atomic_fetch_add(&g_wrong, 1u, __ATOMIC_ACQ_REL);
    if (before < 8u)
        klog("[MT6893-LOAD] WRONG RESULT on core %u, %s: %#llx, not %#llx\n", this_core(),
             which == 0u ? "integers" : "vectors", result, known);
}

void work(void *) noexcept {
    constexpr uint32_t kPrecedence = 3u; /* THREAD_PRECEDENCE_POLICY */
    const auto importance = static_cast<uint32_t>(-60);
    const int refused = kpi_thread_policy_set(kpi_current_thread(), kPrecedence, &importance, 1u);
    if (refused == 0) {
        while (__atomic_load_n(&g_run, __ATOMIC_ACQUIRE) != 0u) {
            uint64_t data[64] = {};
            compare(0u, burst(data, 1u));
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
            alignas(64) uint64_t vectors[sizeof(Vectors) / 8u];
            vectors_begin(vectors);
            vectors_run(vectors, kVectorRounds);
            compare(1u, vectors_sum(vectors));
#endif
            measure_clock();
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

/* What each core's clock was since the last call, against what the firmware was asked for. */
class Clocks {
  public:
    const char *look(const mt6893_clock::State &s) noexcept {
        for (uint32_t i = 0u; i < 8u; ++i)
            khz_[i] = __atomic_exchange_n(&g_khz[i], 0u, __ATOMIC_ACQ_REL);
        if (!s.runs || s.simulated || s.settled_ms < kClockMs) {
            wrong_ = 0u;
            return nullptr;
        }
        bool wrong = false;
        for (uint32_t i = 0u; i < 8u; ++i) /* 0: no thread was there */
            wrong = wrong || (khz_[i] != 0u && !same_clock(khz_[i], s.mhz[i < 4u ? 0u : i < 7u ? 1u : 2u]));
        wrong_ = wrong ? wrong_ + 1u : 0u;
        return wrong_ >= kWrongMax ? "A CLOCK IS NOT THE ONE ASKED FOR" : nullptr;
    }
    void print() const noexcept {
        klog("[MT6893-LOAD] measured MHz by core: %u %u %u %u, %u %u %u %u\n", khz_[0] / 1000u,
             khz_[1] / 1000u, khz_[2] / 1000u, khz_[3] / 1000u, khz_[4] / 1000u, khz_[5] / 1000u,
             khz_[6] / 1000u, khz_[7] / 1000u);
    }

  private:
    uint32_t khz_[8] = {}, wrong_ = 0u;
};

/* Plan 5. */
class Comparison {
  public:
    bool step(const mt6893_clock::State &s, const mt6893_safety::Reading &r, uint32_t now) noexcept {
        if (now - rest_ < kRestMs || __atomic_load_n(&g_known[0], __ATOMIC_ACQUIRE) == 0u) {
            mt6893_clock::allow(0u);
            from_ = now;
            for (uint32_t i = 0u; i < 3u; ++i)
                begun_[i] = late_[i] = rounds(i);
            return true;
        }
        return part_ < 3u ? alone(s, r, now) : together(s, r, now);
    }
    void print() const noexcept {
        for (uint32_t c = 0u; c < 3u; ++c)
            klog("[MT6893-LOAD] RESULT cluster %u alone: %u MHz%s, chip %d C, %d mA\n", c, alone_[c].mhz,
                 alone_[c].top ? ", held for 15 s" : ", NOT THE TOP", degrees(alone_[c].mc), alone_[c].ma);
        for (uint32_t i = 0u; i < kLegs; ++i) {
            const Leg &l = legs_[i];
            if (l.looks == 0u) continue;
            const auto mean = [&l](uint64_t sum) { return static_cast<uint32_t>(sum / l.looks); };
            klog("[MT6893-LOAD] RESULT limit %d, %u s: A55 %llu, 3 A78 %llu, A78 %llu rounds; the last %u s: "
                 "%llu, "
                 "%llu, %llu\n",
                 kLimits[i] / 1000, l.ms / 1000u, l.rounds[0], l.rounds[1], l.rounds[2], kLateMs / 1000u,
                 l.late[0], l.late[1], l.late[2]);
            klog("[MT6893-LOAD] RESULT limit %d: mean %u %u %u MHz, least %u %u %u after 60 s, %u changes, "
                 "mean "
                 "%u mA, A78 up to %d C, A55 %d, board %d to %d\n",
                 kLimits[i] / 1000, mean(l.mhz[0]), mean(l.mhz[1]), mean(l.mhz[2]), l.least[0], l.least[1],
                 l.least[2], l.changes, mean(l.ma), degrees(l.big), degrees(l.little), degrees(l.board_from),
                 degrees(l.board));
        }
    }

  private:
    static constexpr uint32_t kRestMs = 5000u, kAloneMs = 15000u, kLegMs = 210000u, kLateMs = 120000u;
    static constexpr uint32_t kSettledMs = 3000u, kLegs = 3u;
    /* 0: as without malum_cpu_c. */
    static constexpr int32_t kLimits[kLegs] = {0, 82000, 84000};
    struct Alone {
        uint32_t mhz;
        bool top;
        int32_t mc, ma;
    };
    struct Leg {
        uint32_t looks, ms, changes, least[3], last[3];
        uint64_t rounds[3], late[3], mhz[3], ma;
        int32_t big, little, board_from, board;
    };
    static uint64_t rounds(uint32_t cluster) noexcept {
        uint64_t n = 0u;
        for (uint32_t i = cluster == 0u   ? 0u
                          : cluster == 1u ? 4u
                                          : 7u;
             i < (cluster == 0u   ? 4u
                  : cluster == 1u ? 7u
                                  : 8u);
             ++i)
            n += __atomic_load_n(&g_work[i], __ATOMIC_RELAXED);
        return n;
    }
    void next(uint32_t now) noexcept {
        ++part_;
        rest_ = now;
        top_ = 0u;
        mt6893_clock::allow(0u);
    }
    bool alone(const mt6893_clock::State &s, const mt6893_safety::Reading &r, uint32_t now) noexcept {
        mt6893_clock::allow(1u << part_);
        Alone &a = alone_[part_];
        if (s.mhz[part_] > a.mhz) a.mhz = s.mhz[part_];
        if (r.soc_mc > a.mc) a.mc = r.soc_mc;
        if (-r.ma > a.ma) a.ma = -r.ma;
        const bool top = s.at_top && now - from_ > kSettledMs;
        if (!top) top_ = 0u;
        if (top && top_ == 0u) top_ = now;
        a.top = top && now - top_ >= kAloneMs;
        if (a.top || now - from_ >= 3u * kAloneMs) next(now);
        return true;
    }
    bool together(const mt6893_clock::State &s, const mt6893_safety::Reading &r, uint32_t now) noexcept {
        Leg &l = legs_[part_ - 3u];
        mt6893_clock::limit(kLimits[part_ - 3u]);
        mt6893_clock::allow(7u);
        l.ms = now - from_;
        for (uint32_t i = 0u; i < 3u; ++i) {
            if (l.ms <= kLegMs - kLateMs) late_[i] = rounds(i);
            l.rounds[i] = rounds(i) - begun_[i];
            l.late[i] = rounds(i) - late_[i];
            l.mhz[i] += s.mhz[i];
            if (l.looks != 0u && s.mhz[i] != l.last[i]) ++l.changes;
            l.last[i] = s.mhz[i];
            if (l.ms >= 60000u && (l.least[i] == 0u || s.mhz[i] < l.least[i])) l.least[i] = s.mhz[i];
        }
        if (l.looks++ == 0u) l.board_from = r.board_mc;
        if (r.ma < 0) l.ma += static_cast<uint32_t>(-r.ma);
        l.board = r.board_mc;
        for (uint32_t i = 0u; i < 8u; ++i) {
            int32_t &most = i < 4u ? l.big : l.little;
            if (r.cpu_mc[i] > most) most = r.cpu_mc[i];
        }
        if (l.ms < kLegMs) return true;
        next(now);
        return part_ < 3u + kLegs;
    }

    uint32_t part_ = 0u, rest_ = 0u, from_ = 0u, top_ = 0u;
    uint64_t begun_[3] = {}, late_[3] = {};
    Alone alone_[3] = {};
    Leg legs_[kLegs] = {};
};

/* Which clusters may go up now. Plan 4 is the plans 1 to 3, one after the other. */
class Plan {
  public:
    explicit Plan(uint32_t number) noexcept : all_(number == 4u), part_(number == 4u ? 1u : number) {}
    /* False: the plan is done. */
    bool step(const mt6893_clock::State &s, uint32_t now) noexcept {
        /* Known results first, and every core at its start row for a while; the same between two parts. */
        if (now - rest_ < kRestMs || __atomic_load_n(&g_known[0], __ATOMIC_ACQUIRE) == 0u) {
            mt6893_clock::allow(0u);
            from_ = now;
            return true;
        }
        const bool goes_on = part_ == 1u ? clusters(s, now) : part_ == 2u ? up(s, now) : hold(now);
        if (goes_on) return true;
        klog("[MT6893-LOAD] part %u is done\n", part_);
        if (!all_ || part_ >= 3u) return false;
        ++part_;
        rest_ = now;
        return true;
    }

  private:
    bool clusters(const mt6893_clock::State &s, uint32_t now) noexcept {
        mt6893_clock::allow(1u << cluster_);
        if (s.at_top && now - from_ > kSettledMs && !reached_) {
            reached_ = true;
            top_ = now;
            klog("[MT6893-LOAD] cluster %u is at the top, %u MHz\n", cluster_, s.mhz[cluster_]);
        }
        if (reached_ ? now - top_ < kAtTopMs : now - from_ < kUpMs) return true;
        klog("[MT6893-LOAD] cluster %u: %s\n", cluster_, reached_ ? "done" : "DID NOT REACH THE TOP");
        ++cluster_;
        reached_ = false;
        from_ = now;
        return cluster_ <= 2u;
    }
    bool up(const mt6893_clock::State &s, uint32_t now) noexcept {
        mt6893_clock::allow(7u);
        /* Warm, hot, or whatever else is not "up" or "hold". */
        const bool stopped = s.why > static_cast<uint32_t>(mt6893_clock::Why::Hold) &&
                             s.why != static_cast<uint32_t>(mt6893_clock::Why::NotAllowed) &&
                             now - from_ > kSettledMs;
        if (!stopped && !(s.at_top && s.settled_ms >= kAtTopMs) && now - from_ < 2u * kUpMs) return true;
        klog("[MT6893-LOAD] all cores went up to %u %u %u MHz: %s\n", s.mhz[0], s.mhz[1], s.mhz[2],
             stopped    ? mt6893_clock::name(static_cast<mt6893_clock::Why>(s.why))
             : s.at_top ? "the top"
                        : "no higher in two minutes");
        return false;
    }
    /* Plan 3 has no end of its own. */
    bool hold(uint32_t now) noexcept {
        mt6893_clock::allow(7u);
        return !all_ || now - from_ < kLongMs;
    }

    static constexpr uint32_t kRestMs = 5000u, kSettledMs = 3000u, kLongMs = 300000u;
    bool all_;
    uint32_t part_, cluster_ = 0u, rest_ = 0u, from_ = 0u, top_ = 0u;
    bool reached_ = false;
};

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
    const bool clocks_run = mt6893_clock::state().runs;
    klog("[MT6893-LOAD] %u threads for %u s, plan %u%s\n", g_threads, g_seconds, g_plan,
         clocks_run ? "" : ", the clocks stay as they are");
    __atomic_store_n(&g_run, 1u, __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < g_threads; ++i) {
        __atomic_fetch_add(&g_working, 1u, __ATOMIC_ACQ_REL);
        if (!kpi_IOCreateThread(work, nullptr)) __atomic_fetch_sub(&g_working, 1u, __ATOMIC_ACQ_REL);
    }
    uint64_t before[8] = {};
    Clocks clocks;
    Plan plan(g_plan);
    static Comparison comparison; /* too large for the stack */
    const uint32_t log_every = g_plan == 5u ? 3u * kLogMs : kLogMs;
    int32_t hottest = 0, board = 0, least_mv = INT32_MAX, most_ma = 0;
    uint32_t log_at = 0u, work_at = kWorkMs, work_from = 0u, fan = 0u, battery_ms = 0u;
    while (!why && elapsed() < g_seconds * 1000u) {
        r = mt6893_safety::last_reading();
        const mt6893_clock::State s = mt6893_clock::state();
        why = must_end(r, r.now_ms);
        const uint32_t now = elapsed();
        if (r.battery_ok) battery_ms = now;
        if (!why && now - battery_ms >= kNoBatteryMs) why = "the battery's current is missing";
        const char *const clock = clocks.look(s);
        if (!why) why = clock;
        if (!why && __atomic_load_n(&g_wrong, __ATOMIC_ACQUIRE) != 0u) why = "A CORE COUNTED WRONG";
        if (!why && clocks_run && !s.runs) why = "THE CLOCKS' DRIVER GAVE UP";
        if (r.soc_mc > hottest) hottest = r.soc_mc;
        if (r.board_mc > board) board = r.board_mc;
        if (r.duty > fan) fan = r.duty;
        if (r.mv < least_mv) least_mv = r.mv;
        if (-r.ma > most_ma) most_ma = -r.ma;
        if (now >= log_at || why) {
            print(r, now / 1000u, true);
            clocks.print();
            log_at += log_every;
        }
        if (now >= work_at) {
            print_work(before, now - work_from);
            work_from = now;
            work_at += kWorkMs;
        }
        if (clocks_run && !why && !(g_plan == 5u ? comparison.step(s, r, now) : plan.step(s, now))) break;
        kpi_IOSleep(250u);
    }
    const uint32_t ran = elapsed();
    /* The clocks go down first: less heat, and no jump in the current. */
    if (why && clocks_run)
        mt6893_clock::to_start_rows();
    else
        mt6893_clock::allow(0u);
    __atomic_store_n(&g_run, 0u, __ATOMIC_RELEASE);
    klog("[MT6893-LOAD] %s after %u s: chip at most %d.%d C, board %d.%d C, fan %u/255%s%s\n",
         why ? "ENDED EARLY" : "done", ran / 1000u, hottest / 1000, hottest % 1000 / 100, board / 1000,
         board % 1000 / 100, fan, why ? ": " : "", why ? why : "");
    klog("[MT6893-LOAD] battery at least %d mV, at most %d mA, %u wrong results\n", least_mv, most_ma,
         __atomic_load_n(&g_wrong, __ATOMIC_ACQUIRE));
    for (uint32_t waited = 0u; waited < kCoolMs; waited += kLogMs) {
        kpi_IOSleep(kLogMs);
        print(mt6893_safety::last_reading(), elapsed() / 1000u, false);
    }
    if (g_plan == 5u) comparison.print();
    klog("[MT6893-LOAD] end, %u threads still running\n", __atomic_load_n(&g_working, __ATOMIC_ACQUIRE));
}

} // namespace

void start() noexcept {
    g_seconds = argument("malum_load", 0u);
    if (g_seconds == 0u) return;
    if (g_seconds > kSecondsMax) g_seconds = kSecondsMax;
    g_threads = argument("malum_load_threads", 8u);
    g_plan = argument("malum_load_plan", 3u);
    if (g_threads == 0u || g_threads > kThreadsMax) g_threads = 8u;
    mt6893_clock::allow(0u); /* until the plan says so */
    if (!kpi_IOCreateThread(conduct, nullptr)) klog("[MT6893-LOAD] no thread\n");
}

} // namespace malum::mt6893_load
