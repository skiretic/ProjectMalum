// SPDX-License-Identifier: MIT
/* Deterministic fake-clock + real-thread native/TSAN tests for Task CG:
 * independent offline edge-case audit of CD (009721fd) fairness guard:
 *   1. Sleeping oldest Bulk read must not false-gate BgWrite waiters.
 *   2. Promoted younger BgWrite must yield to older waiting BgWrite.
 *   3. Admitting the oldest waiter must preserve the next-oldest waiter's exact timestamp.
 *   4. Controller pace reset must not corrupt active intrusive wait lists.
 *   5. Multi-BG-writer stress and FG-saturation promotion order. In virtual time (virtual_threads.hpp) for all that
 *      is about time or order, and with real threads for races, where only the work done counts.
 *   6. Offline wakes with real threads.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "nvme_io_slots.hpp"
#include "nvme_tail_chunk.hpp"
#include "virtual_threads.hpp"

namespace slots = malum::nvme::slots;
namespace tail = malum::nvme::tail;

namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kIoSlots = 63u;
constexpr int kThreadUnint = 0;
constexpr int kThreadWaiting = -1;
constexpr int kThreadAwakened = 0;

std::atomic<int> g_failures{0};
const char *g_case = "";

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            g_failures.fetch_add(1, std::memory_order_relaxed);                                              \
        }                                                                                                    \
    } while (0)

std::atomic<bool> g_use_fake_clock{false};
std::atomic<uint64_t> g_fake_now_us{100000ULL};
VirtualThreads *g_virtual = nullptr; /* set: threads and clock are virtual */
uint64_t g_preempt_ns = 0ULL; /* a virtual thread may lose the CPU this long before it takes the lock */

uint64_t now_usec() noexcept {
    if (g_virtual) return g_virtual->now_ns() / 1000u;
    if (g_use_fake_clock.load(std::memory_order_acquire)) {
        return g_fake_now_us.load(std::memory_order_acquire);
    }
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

struct IOLock {
    std::mutex m;
};
void kpi_IOLockLock(IOLock *l) noexcept {
    if (g_virtual) g_virtual->maybe_preempt(g_preempt_ns);
    l->m.lock(); /* a virtual thread never sleeps with it, so there it is free */
}
void kpi_IOLockUnlock(IOLock *l) noexcept {
    l->m.unlock();
}

namespace platform {
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lk) noexcept : l(lk) { kpi_IOLockLock(l); }
    ~ScopedIoLock() { kpi_IOLockUnlock(l); }
};
} // namespace platform

std::mutex g_sleep_m;
std::condition_variable g_sleep_cv;
std::atomic<uint64_t> g_sleep_gen{0ULL};
std::atomic<uint64_t> g_wake_one_calls{0ULL};
std::atomic<uint64_t> g_wake_all_calls{0ULL};
thread_local uint64_t t_prepared_gen = 0ULL;
thread_local uint64_t t_deadline_ns = 0ULL;

void kpi_clock_get_uptime(uint64_t *out) noexcept {
    if (g_virtual) {
        *out = g_virtual->now_ns();
        return;
    }
    if (g_use_fake_clock.load(std::memory_order_acquire)) {
        *out = g_fake_now_us.load(std::memory_order_acquire) * 1000ULL;
        return;
    }
    *out = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs_out) noexcept {
    *abs_out = ns;
}
int kpi_assert_wait_deadline(void *event, int, uint64_t deadline) noexcept {
    if (g_virtual) {
        g_virtual->prepare(event, deadline);
        return kThreadWaiting;
    }
    t_prepared_gen = g_sleep_gen.load(std::memory_order_acquire);
    t_deadline_ns = deadline;
    return kThreadWaiting;
}
int kpi_thread_block(void *) noexcept {
    if (g_virtual) {
        (void)g_virtual->block();
        return kThreadAwakened;
    }
    std::unique_lock<std::mutex> ul(g_sleep_m);
    const uint64_t gen = t_prepared_gen;
    uint64_t now_ns = 0ULL;
    kpi_clock_get_uptime(&now_ns);
    if (t_deadline_ns > now_ns) {
        g_sleep_cv.wait_for(ul, std::chrono::nanoseconds(t_deadline_ns - now_ns),
                            [gen]() { return g_sleep_gen.load(std::memory_order_acquire) != gen; });
    }
    return kThreadAwakened;
}
int kpi_thread_wakeup_prim(void *event, bool one_thread, int) noexcept {
    if (one_thread)
        g_wake_one_calls.fetch_add(1ULL, std::memory_order_relaxed);
    else
        g_wake_all_calls.fetch_add(1ULL, std::memory_order_relaxed);
    if (g_virtual) {
        g_virtual->wake(event, one_thread);
        return 0;
    }
    {
        std::lock_guard<std::mutex> lg(g_sleep_m);
        g_sleep_gen.fetch_add(1ULL, std::memory_order_release);
    }
    g_sleep_cv.notify_all();
    return 0;
}

struct NvmeDriver {
    bool online = true;
    IOLock *lock = nullptr;
    slots::Table<kIoSlots> io{};
    uint32_t io_free_waiters = 0u;
    uint8_t tail_slot_class[kIoSlots]{};
    uint32_t tail_fg_reads_in_flight = 0u;
    uint32_t tail_fg_in_flight = 0u;
    uint32_t tail_bg_in_flight = 0u;
    uint32_t tail_bg_writes_in_flight = 0u;
    uint32_t tail_fg_waiters = 0u;
    uint32_t tail_fg_read_waiters = 0u;
    uint32_t tail_bg_waiters = 0u;
    uint32_t tail_bg_other_waiters = 0u;
    uint64_t tail_last_fg_read_us = 0ULL;
    uint64_t tail_oldest_bg_wait_us = 0ULL;
    uint64_t tail_slot_start_us[kIoSlots]{};
    uint64_t tail_oldest_fg_read_start_us = 0ULL;
    tail::Config tail_cfg{};
    tail::PaceState tail_pace{};
    uint64_t tail_fg_read_signals = 0ULL;
    uint64_t tail_bg_throttled = 0ULL;
    uint64_t tail_bg_promoted = 0ULL;
    uint64_t tail_bg_paced = 0ULL;
};

#include "nvme_cg_real.inc"

void init_driver(NvmeDriver &d, IOLock &lk, uint32_t bg_chunk_kb = 256u, uint32_t pace_us = 0u) noexcept {
    d = NvmeDriver{};
    d.lock = &lk;
    d.online = true;
    d.tail_cfg = tail::Config{};
    d.tail_cfg.bg_chunk_bytes = bg_chunk_kb * 1024u;
    d.tail_cfg.hw_slots = kIoSlots;
    d.tail_cfg.bg_pace_us = pace_us;
    d.tail_pace.reset(d.tail_cfg.bg_credit_bytes);
}

void sync_oldest(NvmeDriver &d) noexcept {
    d.tail_oldest_bg_wait_us = tail::min_nonzero_u64(
        d.tail_pace.bg_write_wait_head ? d.tail_pace.bg_write_wait_head->wait_start_us : 0ULL,
        d.tail_pace.bg_other_wait_head ? d.tail_pace.bg_other_wait_head->wait_start_us : 0ULL);
}

void test_fake_clock_sleeping_bulk_does_not_false_gate_bg_write() {
    g_case = "fake_clock_sleeping_bulk_no_false_gate";
    g_use_fake_clock.store(true, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk);

    g_fake_now_us.store(100000ULL, std::memory_order_release);
    int fg = -1;
    {
        platform::ScopedIoLock g(d.lock);
        fg = try_acquire_slot_locked(d, tail::SlotClass::FgSmallRead, false, 0ULL, 100000ULL);
        CHECK(fg >= 0);

        tail::BgWaitNode r0{100000ULL, nullptr, nullptr};
        tail::BgWaitNode b1{104900ULL, nullptr, nullptr};
        tail::BgWaitNode b2{104950ULL, nullptr, nullptr};
        tail::bg_wait_insert(d.tail_pace.bg_other_wait_head, &r0);
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b1);
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b2);
        d.tail_bg_waiters = 3u;
        d.tail_bg_other_waiters = 1u;
        sync_oldest(d);

        // At t=105000, R0 is 5000us old, but B1 (100us) and B2 (50us) are NOT fair-yield due.
        const tail::State st0 = tail_state_locked(d, 105000ULL);
        CHECK(st0.oldest_bg_wait_us == 100000ULL);
        CHECK(st0.oldest_bg_write_wait_us == 104900ULL);
        CHECK(!tail::is_bg_fair_yield_due(d.tail_cfg, st0));

        // B1 wakes, unlinks, and must be admitted immediately (no false gate!).
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b1);
        --d.tail_bg_waiters;
        sync_oldest(d);
        int b1_slot = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 104900ULL, 105000ULL);
        CHECK(b1_slot >= 0);
        CHECK(d.tail_oldest_bg_wait_us == 100000ULL);
        CHECK(d.tail_pace.bg_write_wait_head == &b2);

        // Release B1 at t=110000: now R0 is 10000us overdue AND B2 (104950) is 5050us fair-yield due.
        kpi_IOLockUnlock(d.lock);
        g_fake_now_us.store(110000ULL, std::memory_order_release);
        release_slot(d, b1_slot, 256u * 1024u);
        kpi_IOLockLock(d.lock);

        // Fresh/newer BgWrite (0 or 104990) must yield to B2 (104950).
        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 0ULL, 110000ULL) == -1);
        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 104990ULL, 110000ULL) == -1);

        // B2 itself wakes, unlinks, and is admitted.
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b2);
        --d.tail_bg_waiters;
        sync_oldest(d);
        int b2_slot = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 104950ULL, 110000ULL);
        CHECK(b2_slot >= 0);
        // R0 is still sleeping and overdue (100000)!
        CHECK(d.tail_oldest_bg_wait_us == 100000ULL);
        CHECK(tail::is_bg_age_promoted(d.tail_cfg, d.tail_oldest_bg_wait_us, 110000ULL));

        // Clean up R0 & slots
        tail::bg_wait_remove(d.tail_pace.bg_other_wait_head, &r0);
        --d.tail_bg_waiters;
        --d.tail_bg_other_waiters;
        sync_oldest(d);
        CHECK(d.tail_oldest_bg_wait_us == 0ULL);

        kpi_IOLockUnlock(d.lock);
        release_slot(d, b2_slot, 256u * 1024u);
        release_slot(d, fg, 4096u);
        kpi_IOLockLock(d.lock);
    }
    g_use_fake_clock.store(false, std::memory_order_release);
}

void test_fake_clock_promoted_younger_yields_to_older_bg_write() {
    g_case = "fake_clock_promoted_younger_yields";
    g_use_fake_clock.store(true, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk);

    g_fake_now_us.store(100000ULL, std::memory_order_release);
    {
        platform::ScopedIoLock g(d.lock);
        int fg = try_acquire_slot_locked(d, tail::SlotClass::FgSmallRead, false, 0ULL, 100000ULL);
        CHECK(fg >= 0);

        tail::BgWaitNode b1{100000ULL, nullptr, nullptr};
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b1);
        d.tail_bg_waiters = 1u;
        sync_oldest(d);

        // At t=115000, both B1 (age=15000) and B2 (104000, age=11000) are promoted.
        // B2 must yield to older B1 under active FG!
        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 104000ULL, 115000ULL) == -1);
        CHECK(d.tail_bg_promoted == 0ULL);

        // Also under FG saturation (62/63 slots held, fg_waiters=2, bg_in_flight=0):
        std::vector<int> fg_fill;
        for (int k = 0; k < 61; ++k) {
            int s = try_acquire_slot_locked(d, tail::SlotClass::FgSmallRead, false, 0ULL, 115000ULL);
            CHECK(s >= 0);
            fg_fill.push_back(s);
        }
        d.tail_fg_waiters = 2u;
        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 104000ULL, 115000ULL) == -1);
        CHECK(d.tail_bg_promoted == 0ULL);

        // Now B1 wakes, unlinks, and promotes immediately!
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b1);
        d.tail_bg_waiters = 0u;
        sync_oldest(d);
        int b1_slot = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 100000ULL, 115000ULL);
        CHECK(b1_slot >= 0);
        CHECK(d.tail_bg_promoted == 1ULL);

        d.tail_fg_waiters = 0u;
        kpi_IOLockUnlock(d.lock);
        release_slot(d, b1_slot, 256u * 1024u);
        for (int s : fg_fill)
            release_slot(d, s, 4096u);
        release_slot(d, fg, 4096u);
        kpi_IOLockLock(d.lock);
    }
    g_use_fake_clock.store(false, std::memory_order_release);
}

void test_fake_clock_oldest_preserved_after_admission() {
    g_case = "fake_clock_oldest_preserved_after_admit";
    g_use_fake_clock.store(true, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk);

    g_fake_now_us.store(100000ULL, std::memory_order_release);
    {
        platform::ScopedIoLock g(d.lock);
        int fg = try_acquire_slot_locked(d, tail::SlotClass::FgSmallRead, false, 0ULL, 100000ULL);
        CHECK(fg >= 0);

        tail::BgWaitNode b1{100000ULL, nullptr, nullptr};
        tail::BgWaitNode b2{100100ULL, nullptr, nullptr};
        tail::BgWaitNode b3{100200ULL, nullptr, nullptr};
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b1);
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b2);
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b3);
        d.tail_bg_waiters = 3u;
        sync_oldest(d);

        // At t=105000, B1 wakes, unlinks, and is admitted -> B2 (100100) is IMMEDIATELY oldest!
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b1);
        --d.tail_bg_waiters;
        sync_oldest(d);
        int b1_slot = try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 100000ULL, 105000ULL);
        CHECK(b1_slot >= 0);
        CHECK(d.tail_oldest_bg_wait_us == 100100ULL);
        CHECK(tail_state_locked(d, 105000ULL).oldest_bg_write_wait_us == 100100ULL);

        // A brand-new B4 (105050) sleeps -> must NOT overwrite oldest (100100)!
        tail::BgWaitNode b4{105050ULL, nullptr, nullptr};
        tail::bg_wait_insert(d.tail_pace.bg_write_wait_head, &b4);
        ++d.tail_bg_waiters;
        sync_oldest(d);
        CHECK(d.tail_oldest_bg_wait_us == 100100ULL);

        // B1 finishes at 105200 and loops back fresh (wait_start_us=0) -> MUST yield to B2 (age 5100us)!
        kpi_IOLockUnlock(d.lock);
        g_fake_now_us.store(105200ULL, std::memory_order_release);
        release_slot(d, b1_slot, 256u * 1024u);
        kpi_IOLockLock(d.lock);

        CHECK(try_acquire_slot_locked(d, tail::SlotClass::BgWrite, true, 0ULL, 105200ULL) == -1);

        // At t=110100 under FG waiters, choose_wake_target must immediately see B2 overdue -> BulkAll!
        d.tail_fg_waiters = 1u;
        CHECK(tail::choose_wake_target(d.tail_cfg, tail_state_locked(d, 110100ULL)) ==
              tail::WakeTarget::BulkAll);
        d.tail_fg_waiters = 0u;

        // Pace reset must NOT clobber active wait lists!
        reset_tail_pace_locked(d);
        CHECK(d.tail_pace.bg_write_wait_head == &b2);

        // Clean up
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b2);
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b3);
        tail::bg_wait_remove(d.tail_pace.bg_write_wait_head, &b4);
        d.tail_bg_waiters = 0u;
        sync_oldest(d);
        CHECK(d.tail_pace.bg_write_wait_head == nullptr && d.tail_oldest_bg_wait_us == 0ULL);

        kpi_IOLockUnlock(d.lock);
        release_slot(d, fg, 4096u);
        kpi_IOLockLock(d.lock);
    }
    g_use_fake_clock.store(false, std::memory_order_release);
}

void pause_us(uint32_t us) {
    if (g_virtual)
        g_virtual->sleep_ns(us * 1000ULL);
    else
        std::this_thread::sleep_for(std::chrono::microseconds(us));
}

/* Real threads, or virtual ones. */
struct Threads {
    std::vector<std::thread> real;
    std::vector<size_t> numbers;
    template <typename F> void start(F body) {
        if (g_virtual)
            numbers.push_back(g_virtual->start(body));
        else
            real.emplace_back(body);
    }
    void join() {
        for (auto n : numbers)
            g_virtual->join(n);
        for (auto &t : real)
            t.join();
    }
};

struct Mixed {
    uint64_t admitted[4];
    uint64_t max_wait_us;
    uint64_t overtaken; /* a BG writer got in although an older one was due (virtual threads only) */
};

/* 4 BG writers + 2 FG + 1 Bulk + 1 Flush: in virtual time for 160 ms, else until every BG writer got in 30 times.
 * How long that takes depends on the machine. One that never gets in is found by the time limit in the .py. */
Mixed run_mixed() {
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> max_bg_wait_us{0ULL}, overtaken{0ULL};
    std::atomic<uint64_t> bg_cnt[4]{{0}, {0}, {0}, {0}};
    auto rec = [&](uint64_t w) {
        uint64_t cur = max_bg_wait_us.load(std::memory_order_relaxed);
        while (w > cur && !max_bg_wait_us.compare_exchange_weak(cur, w, std::memory_order_relaxed)) {
        }
    };

    Threads ts;
    for (int f = 0; f < 2; ++f) {
        ts.start([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                int s = acquire_slot(d, tail::SlotClass::FgSmallRead, false);
                if (s < 0) break;
                pause_us(60);
                release_slot(d, s, 4096u);
            }
        });
    }
    ts.start([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::FgPriority, false);
            if (s < 0) break;
            pause_us(100);
            release_slot(d, s, 0u);
            pause_us(300);
        }
    });
    ts.start([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            int s = acquire_slot(d, tail::SlotClass::Bulk, false);
            if (s < 0) break;
            pause_us(120);
            release_slot(d, s, 256u * 1024u);
        }
    });
    for (int b = 0; b < 4; ++b) {
        ts.start([&, b]() {
            while (!stop.load(std::memory_order_acquire)) {
                uint64_t t0 = now_usec();
                int s = acquire_slot(d, tail::SlotClass::BgWrite, true);
                if (s < 0) break;
                const uint64_t now = now_usec();
                if (g_virtual) { /* no other thread has run since this one got in */
                    const tail::BgWaitNode *older = d.tail_pace.bg_write_wait_head;
                    if (older && older->wait_start_us < t0 &&
                        now - older->wait_start_us >= tail::bg_fair_yield_us(d.tail_cfg) &&
                        tail::fg_read_active(d.tail_cfg, tail_state_locked(d, now)))
                        ++overtaken;
                }
                rec(now - t0);
                bg_cnt[b].fetch_add(1ULL, std::memory_order_relaxed);
                pause_us(250);
                release_slot(d, s, 256u * 1024u);
            }
        });
    }
    if (g_virtual) {
        pause_us(160000);
    } else {
        for (auto &c : bg_cnt)
            while (c.load(std::memory_order_relaxed) < 30ULL)
                pause_us(200);
    }
    stop.store(true, std::memory_order_release);
    ts.join();

    CHECK(d.tail_bg_waiters == 0u && d.tail_bg_other_waiters == 0u);
    CHECK(d.tail_pace.bg_write_wait_head == nullptr && d.tail_pace.bg_other_wait_head == nullptr);
    CHECK(d.tail_oldest_bg_wait_us == 0ULL);
    return {{bg_cnt[0].load(), bg_cnt[1].load(), bg_cnt[2].load(), bg_cnt[3].load()},
            max_bg_wait_us.load(),
            overtaken.load()};
}

struct Saturated {
    int first;
    uint64_t wait_us[3];
    uint64_t promoted;
};

/* FG-reserve saturation (55 FG slots held -> free_slots == 8 == fg_reserve)
 * with 3 staggered BG writers (B1 @ 0ms, B2 @ 2ms, B3 @ 4ms). */
Saturated run_saturated() {
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk);
    std::vector<int> fg_held;
    for (int i = 0; i < 55; ++i) {
        int s = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(s >= 0);
        fg_held.push_back(s);
    }
    std::atomic<int> first_admitted{-1};
    std::atomic<uint64_t> wait_us[3]{{0}, {0}, {0}};
    Threads bg;
    for (int idx = 0; idx < 3; ++idx) {
        bg.start([&, idx]() {
            if (idx > 0) pause_us(static_cast<uint32_t>(idx) * 2000u);
            uint64_t t0 = now_usec();
            int s = acquire_slot(d, tail::SlotClass::BgWrite, true);
            CHECK(s >= 0);
            if (s >= 0) {
                int expected = -1;
                first_admitted.compare_exchange_strong(expected, idx, std::memory_order_acq_rel);
                wait_us[idx].store(now_usec() - t0, std::memory_order_relaxed);
                pause_us(300);
                release_slot(d, s, 256u * 1024u);
            }
        });
    }
    bg.join();
    for (int s : fg_held)
        release_slot(d, s, 4096u);
    CHECK(d.tail_pace.bg_write_wait_head == nullptr && d.tail_oldest_bg_wait_us == 0ULL);
    return {
        first_admitted.load(), {wait_us[0].load(), wait_us[1].load(), wait_us[2].load()}, d.tail_bg_promoted};
}

void test_virtual_time_multi_bg_and_saturation_order() {
    g_case = "virtual_time_multi_bg_and_saturation";
    g_use_fake_clock.store(false, std::memory_order_release);
    /* How late threads run: hardly, as on an idle machine, up to 5 ms, as on one with too much to do. There the
     * driver can't keep its times, but the order must be right all the same. */
    for (uint64_t late_us : {0ULL, 50ULL, 1000ULL, 5000ULL}) {
        uint64_t least = ~0ULL, longest = 0ULL;
        for (uint64_t seed = 1; seed <= 10; ++seed) {
            Mixed m;
            Saturated s;
            {
                VirtualThreads threads(seed, late_us * 1000u);
                g_virtual = &threads;
                g_preempt_ns = late_us * 100u;
                m = run_mixed();
                g_virtual = nullptr;
            }
            {
                VirtualThreads threads(seed, late_us * 1000u);
                g_virtual = &threads;
                s = run_saturated();
                g_virtual = nullptr;
            }
            CHECK(m.overtaken == 0ULL);
            for (uint64_t n : m.admitted)
                if (n < least) least = n;
            if (m.max_wait_us > longest) longest = m.max_wait_us;
            if (late_us <= 50u) {
                for (uint64_t n : m.admitted)
                    CHECK(n >= 30ULL);
                CHECK(m.max_wait_us < 16700ULL);
                CHECK(s.first == 0); /* B1 must promote first! */
                CHECK(s.wait_us[0] >= 9000ULL && s.wait_us[0] < 16700ULL);
            }
        }
        std::printf("  CG_VIRTUAL late=%lluus: least=%llu max_wait_us=%llu\n", (unsigned long long)late_us,
                    (unsigned long long)least, (unsigned long long)longest);
    }
}

void test_real_thread_multi_bg_and_saturation() {
    g_case = "real_thread_multi_bg_and_saturation";
    g_use_fake_clock.store(false, std::memory_order_release);
    const Mixed m = run_mixed();
    std::printf("  CG_4BG_MIXED: cnt=%llu/%llu/%llu/%llu max_wait_us=%llu\n",
                (unsigned long long)m.admitted[0], (unsigned long long)m.admitted[1],
                (unsigned long long)m.admitted[2], (unsigned long long)m.admitted[3],
                (unsigned long long)m.max_wait_us);
    const Saturated s = run_saturated();
    std::printf("  CG_FG_SAT_ORDER: first=%d waits_us=%llu/%llu/%llu promo=%llu\n", s.first,
                (unsigned long long)s.wait_us[0], (unsigned long long)s.wait_us[1],
                (unsigned long long)s.wait_us[2], (unsigned long long)s.promoted);
}

void test_real_thread_offline_wake_mixed_waiters() {
    g_case = "real_thread_offline_wake";
    g_use_fake_clock.store(false, std::memory_order_release);
    IOLock lk;
    NvmeDriver d;
    init_driver(d, lk);

    std::vector<int> held;
    for (uint32_t i = 0; i < kIoSlots; ++i) {
        int s = try_acquire_slot(d, tail::SlotClass::FgSmallRead, false);
        CHECK(s >= 0);
        held.push_back(s);
    }
    std::atomic<int> exited_neg1{0};
    std::vector<std::thread> waiters;
    for (int i = 0; i < 2; ++i)
        waiters.emplace_back([&]() {
            if (acquire_slot(d, tail::SlotClass::FgSmallRead, false) == -1) ++exited_neg1;
        });
    for (int i = 0; i < 2; ++i)
        waiters.emplace_back([&]() {
            if (acquire_slot(d, tail::SlotClass::Bulk, false) == -1) ++exited_neg1;
        });
    for (int i = 0; i < 4; ++i)
        waiters.emplace_back([&]() {
            if (acquire_slot(d, tail::SlotClass::BgWrite, true) == -1) ++exited_neg1;
        });

    uint64_t deadline = now_usec() + 100000ULL;
    while (now_usec() < deadline) {
        kpi_IOLockLock(d.lock);
        uint32_t w = d.tail_fg_waiters + d.tail_bg_waiters;
        kpi_IOLockUnlock(d.lock);
        if (w == 8u) break;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    uint64_t t_off = now_usec();
    kpi_IOLockLock(d.lock);
    d.online = false;
    wake_offline_waiters_locked(d);
    kpi_IOLockUnlock(d.lock);
    for (auto &t : waiters)
        t.join();
    uint64_t wake_us = now_usec() - t_off;
    for (int s : held)
        release_slot(d, s, 4096u);

    CHECK(exited_neg1.load() == 8);
    CHECK(d.tail_fg_waiters == 0u && d.tail_bg_waiters == 0u && d.tail_bg_other_waiters == 0u);
    CHECK(d.tail_pace.bg_write_wait_head == nullptr && d.tail_pace.bg_other_wait_head == nullptr);
    CHECK(d.tail_oldest_bg_wait_us == 0ULL);
    std::printf("  CG_OFFLINE_WAKE: exited=%d/8 wake_us=%llu\n", exited_neg1.load(),
                (unsigned long long)wake_us);
}

} // namespace

int main() {
    test_fake_clock_sleeping_bulk_does_not_false_gate_bg_write();
    test_fake_clock_promoted_younger_yields_to_older_bg_write();
    test_fake_clock_oldest_preserved_after_admission();
    test_virtual_time_multi_bg_and_saturation_order();
    test_real_thread_multi_bg_and_saturation();
    test_real_thread_offline_wake_mixed_waiters();
    if (g_failures.load() != 0) {
        std::fprintf(stderr, "nvme_cg_fairness_edge_audit: %d FAILURES\n", g_failures.load());
        return 1;
    }
    std::printf("nvme_cg_fairness_edge_audit: OK\n");
    return 0;
}
