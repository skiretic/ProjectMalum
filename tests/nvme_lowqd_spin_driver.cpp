// SPDX-License-Identifier: MIT
/* Deterministic host test for Task Z predictive adaptive spin & early-yield policy
 * (`core/kext/nvme_lowqd_spin.hpp` and the actual `await_cqe` / `await_io` / reset / MSI-X wait
 * functions cut from `nvme_bcm2712.cpp`).
 */
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <list>
#include <mutex>
#include <thread>
#include <vector>

#include "irq_wait.hpp"
#include "nvme_io_slots.hpp"
#include "nvme_lowqd_spin.hpp"
#include "nvme_msix.hpp"
#include "nvme_tail_chunk.hpp"
#include "rp1_msi.hpp"

namespace rp1 = malum::rp1;
namespace msix = malum::nvme::msix;
namespace slots = malum::nvme::slots;
namespace lowqd = malum::nvme::lowqd;
namespace tail = malum::nvme::tail;

#include "virtual_threads.hpp"

namespace {
using Clock = std::chrono::steady_clock;

std::atomic<int> g_failures{0};
const char *g_case = "";
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

/* ---- Kernel stand-in (mirrors tests/nvme_irq_driver.cpp) ---- */
VirtualThreads *g_virtual = nullptr; /* set: threads and clock are virtual */
uint64_t g_preempt_ns = 0; /* the waiting thread may lose the CPU this long at each step to its sleep */
uint64_t now_ns() {
    if (g_virtual) return g_virtual->now_ns();
    return static_cast<uint64_t>(std::chrono::nanoseconds(Clock::now().time_since_epoch()).count());
}
uint64_t now_usec() {
    return now_ns() / 1000u;
}
constexpr int kThreadUnint = 0, kThreadWaiting = -1, kThreadAwakened = 0;

struct Waiter {
    void *event;
    uint64_t deadline;
    bool woken;
    std::condition_variable cv;
};
std::mutex g_queue_lock;
std::list<Waiter *> g_queue;
thread_local Waiter t_waiter;

/* I/O commands that the drive has got, and those of which it has told the driver, its interrupt handler included. A
 * wait that runs out although the drive had told of every command has lost its wake-up. That holds however slow the
 * machine is; with only one command at a time there is nothing else to wait for. */
std::atomic<unsigned> g_submitted{0}, g_told{0}, g_lost{0};
void wait_ran_out() {
    if (g_told.load() == g_submitted.load()) ++g_lost;
}

int kpi_assert_wait_deadline(void *event, int, uint64_t deadline) {
    if (g_virtual) {
        g_virtual->prepare(event, deadline);
        return kThreadWaiting;
    }
    std::lock_guard held(g_queue_lock);
    t_waiter.event = event;
    t_waiter.deadline = deadline;
    t_waiter.woken = false;
    g_queue.push_back(&t_waiter);
    return kThreadWaiting;
}
int kpi_thread_block(void *) {
    if (g_virtual) {
        if (!g_virtual->block()) wait_ran_out();
        return 0;
    }
    std::unique_lock held(g_queue_lock);
    const auto until = Clock::time_point(std::chrono::nanoseconds(t_waiter.deadline));
    if (!t_waiter.cv.wait_until(held, until, [] { return t_waiter.woken; })) wait_ran_out();
    g_queue.remove(&t_waiter);
    return 0;
}
int kpi_thread_wakeup_prim(void *event, bool one, int) {
    if (g_virtual) {
        g_virtual->wake(event, one);
        return 0;
    }
    std::lock_guard held(g_queue_lock);
    for (Waiter *w : g_queue) {
        if (w->event != event || w->woken) continue;
        w->woken = true;
        w->cv.notify_one();
        if (one) break;
    }
    return 0;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = now_ns();
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns;
}

struct IOLock {
    std::mutex m;
};
void kpi_IOLockLock(IOLock *l) {
    l->m.lock();
}
void kpi_IOLockUnlock(IOLock *l) {
    l->m.unlock();
}
template <typename... A> void klog(const char *, A...) {}
void mem_copy(void *to, const void *from, size_t n) {
    std::memcpy(to, from, n);
}
void mem_zero(void *to, size_t n) {
    std::memset(to, 0, n);
}

std::atomic<uint64_t> g_pauses{0};
void pause_io() {
    ++g_pauses;
    if (g_virtual)
        g_virtual->sleep_ns(1000u);
    else
        std::this_thread::yield();
}

/* The waiting thread may lose the CPU here, so that the interrupt comes at every point of its way to sleep. Not the
 * drive's thread: it holds the drive's lock. */
thread_local bool t_waits_for_drive = false;
void lose_cpu() {
    if (g_virtual && t_waits_for_drive) g_virtual->maybe_preempt(g_preempt_ns);
}

std::mutex g_simple;
struct KernelWait {
    bool init() { return true; }
    uint64_t now_us() const {
        lose_cpu();
        return now_usec();
    }
    void pause(uint64_t) const { pause_io(); }
    static bool may_sleep() { return true; }
    int lock() {
        lose_cpu();
        g_simple.lock();
        return 0;
    }
    void unlock(int) { g_simple.unlock(); }
    bool prepare(void *event, uint32_t us) {
        return kpi_assert_wait_deadline(event, 0, now_ns() + us * 1000ull) == kThreadWaiting;
    }
    void block() { kpi_thread_block(nullptr); }
    void wake(void *event) { kpi_thread_wakeup_prim(event, false, 0); }
};
using DeviceInterrupt = malum::InterruptWait<KernelWait>;

struct OSObject;
struct IOService;

namespace platform {
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lock) : l(lock) { l->m.lock(); }
    ~ScopedIoLock() { l->m.unlock(); }
};
struct UncachedDmaRegion {
    uint64_t phys;
    uintptr_t uncached_va;
    size_t size_bytes;
    alignas(64) uint8_t bytes[4096];
    void init() {
        uncached_va = reinterpret_cast<uintptr_t>(bytes);
        phys = uncached_va;
        size_bytes = sizeof bytes;
    }
    bool valid() const { return uncached_va != 0u; }
    template <typename T> T *as() const { return reinterpret_cast<T *>(uncached_va); }
};
uint64_t phys_to_bcm2712_dma(uint64_t pa) {
    return pa;
}
void dsb_st() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
void dsb_sy() {
    dsb_st();
}
void dsb_ld() {
    lose_cpu();
    dsb_st();
}
template <typename P> bool wait_us_until(uint64_t us, uint32_t, P &&done) {
    const uint64_t start = now_usec();
    while (!done()) {
        if (now_usec() - start >= us) return false;
        if (g_virtual)
            g_virtual->sleep_ns(1000u);
        else
            std::this_thread::yield();
    }
    return true;
}
} // namespace platform

constexpr uint32_t kCap = 0x70u, kTable = 0x3000u;
void nvme_interrupt(OSObject *, void *, IOService *, int) noexcept;

struct Drive {
    std::mutex m;
    std::condition_variable cv;
    uint32_t config[64]{}, table[4]{0u, 0u, 0u, 1u};
    uint64_t asq = 0, acq = 0, iosq = 0, iocq = 0;
    bool ready = false, io_interrupts = false, intms_all = false;
    uint16_t admin_tail = 0, admin_cq = 0, io_head = 0, io_tail = 0, io_cq = 0;
    uint8_t admin_phase = 1, io_phase = 1;
    bool silent = false;
    bool hung = false;
    unsigned delay_us = 60;
    std::atomic<unsigned> messages{0}, resets{0};
    struct Pending {
        uint16_t cid;
        uint64_t due;
    };
    std::vector<Pending> pending;
    unsigned posted = 0;
    bool stop = false;
    std::thread worker;
    size_t virtual_worker = 0;

    Drive() {
        config[0x04 / 4] = 0x00100406u;
        config[0x34 / 4] = 0x40u;
        config[0x40 / 4] = 0x00007001u;
        config[kCap / 4] = 0x001F0011u;
        config[kCap / 4 + 1] = kTable;
        g_submitted = g_told = g_lost = 0u;
        if (g_virtual)
            virtual_worker = g_virtual->start([this] { run(); });
        else
            worker = std::thread([this] { run(); });
    }
    ~Drive() {
        {
            std::lock_guard held(m);
            stop = true;
        }
        wake_worker();
        if (g_virtual)
            g_virtual->join(virtual_worker);
        else
            worker.join();
    }
    void wake_worker() {
        cv.notify_all();
        if (g_virtual) g_virtual->wake(this, false);
    }
    bool msix() const { return (config[kCap / 4] >> 30) == 2u; }
    void message() {
        if (silent || !msix() || (table[3] & 1u)) return;
        ++messages;
        nvme_interrupt(nullptr, nullptr, nullptr, 0);
        g_told = posted;
    }
    void run();
    uint32_t rd32(uint32_t off);
    void wr32(uint32_t off, uint32_t v);
    void admin();
} *g_drive = nullptr;

struct MmioRegion {
    uint32_t rd32(uint32_t off) const { return g_drive->rd32(off); }
    void wr32(uint32_t off, uint32_t v) const { g_drive->wr32(off, v); }
};
namespace pcie {
uint32_t ep_rd32(MmioRegion &, uint16_t off) {
    std::lock_guard held(g_drive->m);
    return g_drive->config[off / 4u];
}
void ep_wr32(MmioRegion &, uint16_t off, uint32_t v) {
    std::lock_guard held(g_drive->m);
    g_drive->config[off / 4u] = v;
}
} // namespace pcie

#include "nvme_irq_types.inc"

struct NvmeDriver {
    bool online, needs_reset, dma_exposed, dma_quarantined, dma_stop_pending;
    uint64_t dma_stop_next_us;
    IOLock *lock;
    MmioRegion rc, bar0;
    uint32_t db_stride_bytes, timeout_ms;
    QueuePair admin_q, io_q;
    slots::Table<kIoSlots> io;
    uint64_t io_progress_us;
    uint32_t io_pollers, io_poller_max;
    uint8_t io_sleeping[kIoSlots];
    uint32_t io_free_waiters;
    uint8_t tail_slot_class[kIoSlots];
    uint32_t tail_fg_reads_in_flight, tail_fg_in_flight, tail_bg_in_flight, tail_bg_writes_in_flight;
    uint32_t tail_fg_waiters, tail_fg_read_waiters, tail_bg_waiters, tail_bg_other_waiters;
    uint64_t tail_last_fg_read_us, tail_oldest_bg_wait_us;
    tail::Config tail_cfg;
    uint64_t tail_split_reqs, tail_split_chunks, tail_fg_read_signals, tail_bg_throttled, tail_bg_promoted,
        tail_bg_paced;
    uint64_t tail_slot_start_us[kIoSlots];
    uint64_t tail_oldest_fg_read_start_us;
    tail::PaceState tail_pace;
    lowqd::AdaptiveSpin lowqd_spin;
    bool irq_wanted, msix;
    ::msix::Place msix_place;
    struct {
        uint32_t count;
    } hmb;
    struct {
        bool online;
    } info;
    uint64_t io_errors;
    uint32_t resets;
};
DeviceInterrupt g_irq{};

bool enable_host_memory(NvmeDriver &, bool) {
    return true;
}
bool stop_controller_dma(NvmeDriver &) {
    return true;
}

#include "nvme_irq.inc"

uint32_t Drive::rd32(uint32_t off) {
    std::lock_guard held(m);
    if (off == kRegCapLo) return (1u << 24) | 0x3Fu;
    if (off == kRegCsts) return ready ? 1u : 0u;
    if (off >= kTable && off < kTable + 16u) return table[(off - kTable) / 4u];
    return 0u;
}
void Drive::wr32(uint32_t off, uint32_t v) {
    std::lock_guard held(m);
    if (off >= kTable && off < kTable + 16u) {
        table[(off - kTable) / 4u] = v;
    } else if (off == kRegIntms || off == kRegIntmc) {
        intms_all = off == kRegIntms;
    } else if (off == kRegCc) {
        if (!(v & 1u)) {
            pending.clear();
            if (ready) ++resets;
            intms_all = hung = false;
        } else {
            admin_tail = admin_cq = io_head = io_tail = io_cq = 0u;
            admin_phase = io_phase = 1u;
        }
        ready = (v & 1u) != 0u;
    } else if (off == kRegAsqLo) {
        asq = (asq & ~0xFFFFFFFFull) | v;
    } else if (off == kRegAsqHi) {
        asq = (asq & 0xFFFFFFFFull) | (uint64_t(v) << 32);
    } else if (off == kRegAcqLo) {
        acq = (acq & ~0xFFFFFFFFull) | v;
    } else if (off == kRegAcqHi) {
        acq = (acq & 0xFFFFFFFFull) | (uint64_t(v) << 32);
    } else if (off == kRegDoorbellBase) {
        admin();
    } else if (off == kRegDoorbellBase + 8u) {
        for (; io_tail != v; io_tail = static_cast<uint16_t>((io_tail + 1u) % kIoQDepth)) {
            const auto &c = reinterpret_cast<NvmeSqe *>(iosq)[io_tail];
            const unsigned dly = c.cdw15 ? c.cdw15 : delay_us;
            pending.push_back({c.cid, now_usec() + dly});
            ++g_submitted;
        }
        wake_worker();
    }
}
void Drive::admin() {
    auto *sq = reinterpret_cast<NvmeSqe *>(asq);
    auto *cq = reinterpret_cast<NvmeCqe *>(acq);
    const auto &c = sq[admin_tail];
    admin_tail = static_cast<uint16_t>((admin_tail + 1u) % kAdminQDepth);
    if (c.opc == kAdminCreateIoCq) {
        iocq = c.prp1;
        io_interrupts = (c.cdw11 & 2u) != 0u;
    } else if (c.opc == kAdminCreateIoSq) {
        iosq = c.prp1;
    }
    cq[admin_cq] = {0u, 0u, admin_tail, 0u, c.cid, admin_phase};
    if (++admin_cq >= kAdminQDepth) {
        admin_cq = 0u;
        admin_phase ^= 1u;
    }
    if (msix()) message();
}
void Drive::run() {
    for (;;) {
        uint64_t next_us = 0;
        {
            std::unique_lock held(m);
            if (!g_virtual && pending.empty() && !stop)
                cv.wait(held, [this] { return stop || !pending.empty(); });
            if (stop) return;
            const uint64_t now = now_usec();
            const unsigned before = posted;
            for (auto it = pending.begin(); !hung && it != pending.end();) {
                if (it->due > now) {
                    if (!next_us || it->due < next_us) next_us = it->due;
                    ++it;
                    continue;
                }
                auto *cq = reinterpret_cast<NvmeCqe *>(iocq);
                cq[io_cq] = {0u, 0u, io_head, 1u, it->cid, io_phase};
                if (++io_cq >= kIoQDepth) {
                    io_cq = 0u;
                    io_phase ^= 1u;
                }
                ++posted;
                it = pending.erase(it);
            }
            if (posted != before && io_interrupts) message();
        }
        if (g_virtual) {
            g_virtual->prepare(this, next_us ? next_us * 1000u : VirtualThreads::kForever);
            (void)g_virtual->block();
        } else if (next_us) {
            std::this_thread::yield();
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
    }
}

void init_driver(NvmeDriver &d, IOLock &lock, uint32_t lowqd_spin_us) {
    g_irq = {};
    mem_zero(&d, sizeof d);
    d.online = d.info.online = true;
    d.lock = &lock;
    d.db_stride_bytes = 4u;
    d.timeout_ms = 200u;
    d.io_poller_max = 1u;
    d.irq_wanted = true;
    d.admin_q.sq_dma.init();
    d.admin_q.cq_dma.init();
    d.admin_q.depth = kAdminQDepth;
    d.admin_q.qid = 0u;
    d.io_q.sq_dma.init();
    d.io_q.cq_dma.init();
    d.io_q.depth = kIoQDepth;
    d.io_q.qid = 1u;
    d.lowqd_spin.configure(lowqd_spin_us);
    CHECK(enable_controller_and_create_ioq(d));
    {
        platform::ScopedIoLock guard(d.lock);
        DriveConfig config{d.rc};
        d.msix_place = ::msix::find(config, kBar0Bytes);
        CHECK(d.msix_place.cap == kCap && d.msix_place.entry == kTable);
        CHECK(g_irq.enable());
        CHECK(start_msix_locked(d));
    }
}

/* ---- 1. Deterministic policy, Jacobson EWMA, preemption, and early-yield unit tests ---- */
void test_policy_matrix() {
    g_case = "policy_matrix";
    lowqd::AdaptiveSpin s{};

    /* Explicit OFF by default (0): identical to Boot2 20 us */
    s.configure(0u);
    CHECK(s.configured_us() == 0u);
    CHECK(!s.is_early_yield_only());
    CHECK(!s.eligible(true, 4096u, 1u, 1u, 0u));
    CHECK(s.spin_budget_us(true, 4096u, 1u, 1u, 0u) == lowqd::kBaseSpinUs);
    s.record_outcome(lowqd::kBaseSpinUs, true, 90u);
    CHECK(s.hits == 0u && s.misses == 0u && s.backoffs == 0u && s.early_yields == 0u);

    /* Pure early-yield mode (1..20 -> normalized to 1, returns 0 us spin on eligible low-QD reads) */
    for (uint32_t v : {1u, 10u, 20u}) {
        s.configure(v);
        CHECK(s.configured_us() == 1u);
        CHECK(s.is_early_yield_only());
        CHECK(s.spin_budget_us(true, 4096u, 1u, 1u, 0u) == lowqd::kEarlyYieldSpinUs);
        CHECK(s.early_yields == 1u);
        /* Ineligible ops still fall back to kBaseSpinUs (20 us) */
        CHECK(s.spin_budget_us(false, 4096u, 1u, 1u, 0u) == lowqd::kBaseSpinUs);
        CHECK(s.spin_budget_us(true, 65536u, 1u, 1u, 0u) == lowqd::kBaseSpinUs);
        CHECK(s.spin_budget_us(true, 4096u, 3u, 1u, 0u) == lowqd::kBaseSpinUs);
    }

    /* Supported adaptive opt-in values: 30 / 60 / 90 / 110 us; >120 capped at 120 */
    for (uint32_t v : {30u, 60u, 90u, 110u}) {
        s.configure(v);
        CHECK(s.configured_us() == v);
        CHECK(!s.is_early_yield_only());
        CHECK(s.spin_budget_us(true, 4096u, 1u, 1u, 0u) == v);
        CHECK(s.spin_budget_us(true, 16384u, 2u, 1u, 0u) == v);
    }
    s.configure(999u);
    CHECK(s.configured_us() == lowqd::kMaxSpinUs);
    CHECK(s.spin_budget_us(true, 4096u, 1u, 1u, 0u) == lowqd::kMaxSpinUs);

    /* Eligibility gates */
    s.configure(110u);
    CHECK(s.spin_budget_us(false, 4096u, 1u, 1u, 0u) == lowqd::kBaseSpinUs);
    CHECK(s.spin_budget_us(true, 0u, 1u, 1u, 0u) == lowqd::kBaseSpinUs);
    CHECK(s.spin_budget_us(true, 16385u, 1u, 1u, 0u) == lowqd::kBaseSpinUs);
    CHECK(s.spin_budget_us(true, 4096u, 0u, 1u, 0u) == lowqd::kBaseSpinUs);
    CHECK(s.spin_budget_us(true, 4096u, 3u, 1u, 0u) == lowqd::kBaseSpinUs);
    CHECK(s.spin_budget_us(true, 4096u, 1u, 2u, 0u) == lowqd::kBaseSpinUs);
    CHECK(s.spin_budget_us(true, 4096u, 1u, 1u, 1u) == lowqd::kBaseSpinUs);
}

void test_jacobson_budget_and_preemption() {
    g_case = "jacobson_and_preemption";
    lowqd::AdaptiveSpin s{};
    s.configure(110u);

    /* Warm SLC regime (~60 us +/- 2 us): Jacobson budget tightens well below 110 us */
    for (int i = 0; i < 20; ++i) {
        const uint32_t b = s.spin_budget_us(true, 4096u, 1u, 1u, 0u);
        CHECK(b >= lowqd::kMinAdaptiveSpinUs && b <= 110u);
        s.record_outcome(b, false, (i % 2 == 0) ? 58u : 62u);
    }
    const uint32_t slc_budget = s.spin_budget_us(true, 4096u, 1u, 1u, 0u);
    CHECK(slc_budget >= 75u && slc_budget <= 92u); /* tighter than static 110 us! */
    CHECK(s.hits == 20u && s.preempts == 0u && s.backoffs == 0u);

    /* Preemption event (non-sleeping wait overshoots used_spin_us + 40 us, modeling S2 Trial 1 Load 114):
     * must immediately trigger backoff and yield at 0 us spin instead of holding a core. */
    s.record_outcome(slc_budget, false, slc_budget + lowqd::kPreemptMarginUs + 15u);
    CHECK(s.preempts == 1u && s.backoffs == 1u && s.cooldown == lowqd::kMinCooldownOps);
    for (uint32_t k = 0; k < lowqd::kMinCooldownOps; ++k) {
        CHECK(s.spin_budget_us(true, 4096u, 1u, 1u, 0u) == lowqd::kEarlyYieldSpinUs);
    }
    CHECK(s.early_yields == lowqd::kMinCooldownOps);
    /* After cooldown, probe resumes */
    const uint32_t resumed = s.spin_budget_us(true, 4096u, 1u, 1u, 0u);
    CHECK(resumed >= lowqd::kMinAdaptiveSpinUs && resumed <= 110u);
}

void test_predictive_admission_and_hol_cpu_savings() {
    g_case = "predictive_admission_hol";
    lowqd::AdaptiveSpin s{};
    s.configure(110u);

    /* Seed with fast TLC reads (~80 us) */
    for (int i = 0; i < 8; ++i) {
        const uint32_t b = s.spin_budget_us(true, 4096u, 1u, 1u, 0u);
        s.record_outcome(b, false, 80u);
    }
    CHECK(s.hits == 8u);

    /* Sudden background-copy HoL burst (1000 ops of 1100 us reads):
     * First op suffers severe miss (> target + 100 us) -> immediate 1-miss backoff to 0 us early yield.
     * Continuous EWMA tracking during 0 us IRQ sleep keeps ewma_us > 110 us, so predictive admission
     * denies extended spins with ZERO wasted probes while HoL persists! */
    uint64_t wasted_spin_us = 0ULL;
    uint32_t extended_during_hol = 0u;
    for (int i = 0; i < 1000; ++i) {
        const uint32_t b = s.spin_budget_us(true, 4096u, 1u, 1u, 0u);
        if (b > lowqd::kBaseSpinUs) ++extended_during_hol;
        wasted_spin_us += b; /* op takes 1100 us, so full budget b is wasted before IRQ sleep */
        s.record_outcome(b, true, 1100u);
    }
    /* Compare: Boot2 OFF burns 20,000 us; Task O burns ~29,990 us; Task Z burns <= 110 us! */
    CHECK(extended_during_hol == 1u);
    CHECK(wasted_spin_us <= 110ULL);
    CHECK(s.early_yields == 999ULL);

    /* Recovery after HoL ends: reads return to ~82 us (via IRQ sleep while cooling down).
     * EWMA decays below 110 us during 0 us early-yield ops, and spinning cleanly resumes once cooldown ends. */
    bool resumed_spin = false;
    for (int i = 0; i < 160; ++i) {
        const uint32_t b = s.spin_budget_us(true, 4096u, 1u, 1u, 0u);
        if (b >= lowqd::kMinAdaptiveSpinUs) {
            resumed_spin = true;
            s.record_outcome(b, false, 78u);
            break;
        }
        s.record_outcome(b, true, 83u);
    }
    CHECK(resumed_spin);
}

/* ---- 2. await_io / MSI-X / wake-race / timeout / early-yield tests with the drive in a thread of its own. What
 * depends on microseconds is in virtual time: with real threads, a drive of 200 us is done before the driver ever
 * looks if the machine takes the CPU away for that long, and then there is no sleep to see. ---- */
struct Virtual {
    VirtualThreads threads;
    explicit Virtual(uint64_t seed = 1u, uint64_t preempt_ns = 0u) : threads(seed) {
        g_virtual = &threads;
        g_preempt_ns = preempt_ns;
        t_waits_for_drive = true;
    }
    ~Virtual() {
        t_waits_for_drive = false;
        g_virtual = nullptr;
    }
};

void test_live_modes_and_early_yield() {
    g_case = "live_modes_and_early_yield";
    Virtual time;
    Drive drive;
    g_drive = &drive;
    IOLock lock;
    NvmeDriver d{};

    /* Default OFF (0): 200us read sleeps on IRQ */
    init_driver(d, lock, 0u);
    drive.delay_us = 200u;
    const uint64_t sleeps0 = g_irq.stats().sleeps;
    int slot = acquire_slot(d);
    CHECK(slot >= 0);
    NvmeSqe cmd{};
    cmd.opc = kIoRead;
    CHECK(issue_io(d, slot, cmd));
    CHECK(await_io(d, slot, 500000ULL, 4096ULL));
    release_slot(d, slot);
    CHECK(g_irq.stats().sleeps > sleeps0);
    CHECK(d.lowqd_spin.hits == 0u && d.lowqd_spin.misses == 0u && d.lowqd_spin.early_yields == 0u);

    /* Pure early-yield mode (1): 200us read skips 20us spin (0 pauses in g_pauses) and sleeps immediately */
    d.lowqd_spin.configure(1u);
    const uint64_t pauses_before = g_pauses.load();
    const uint64_t sleeps_ey = g_irq.stats().sleeps;
    for (int iter = 0; iter < 5; ++iter) {
        slot = acquire_slot(d);
        CHECK(issue_io(d, slot, cmd));
        CHECK(await_io(d, slot, 500000ULL, 4096ULL));
        release_slot(d, slot);
    }
    CHECK(g_irq.stats().sleeps == sleeps_ey + 5u);
    CHECK(g_pauses.load() == pauses_before); /* ZERO busy-spin pauses! */
    CHECK(d.lowqd_spin.early_yields == 5u);

    /* Opt-in 110us adaptive: 35us QD1 4K read spins and avoids IRQ sleep */
    d.lowqd_spin.configure(110u);
    {
        std::lock_guard held(drive.m);
        drive.delay_us = 35u;
    }
    const uint64_t spun1 = g_irq.stats().spun;
    for (int iter = 0; iter < 8; ++iter) {
        slot = acquire_slot(d);
        CHECK(issue_io(d, slot, cmd));
        CHECK(await_io(d, slot, 500000ULL, 4096ULL));
        release_slot(d, slot);
    }
    CHECK(g_irq.stats().spun == spun1 + 8u);
    CHECK(d.lowqd_spin.hits == 8u);

    /* Slow 500us read (> 110 + 100 us severe miss) triggers immediate 1-miss backoff to 0 us early yield */
    d.lowqd_spin.configure(110u);
    drive.delay_us = 500u;
    slot = acquire_slot(d);
    CHECK(issue_io(d, slot, cmd));
    CHECK(await_io(d, slot, 500000ULL, 4096ULL));
    release_slot(d, slot);
    CHECK(d.lowqd_spin.misses == 1u && d.lowqd_spin.backoffs == 1u);
    CHECK(d.lowqd_spin.cooldown == lowqd::kMinCooldownOps);

    /* Next slow op yields at 0 us spin (0 pauses) */
    const uint64_t pauses_cd = g_pauses.load();
    slot = acquire_slot(d);
    CHECK(issue_io(d, slot, cmd));
    CHECK(await_io(d, slot, 500000ULL, 4096ULL));
    release_slot(d, slot);
    CHECK(g_pauses.load() == pauses_cd);
    CHECK(d.lowqd_spin.early_yields == 1u);

    g_drive = nullptr;
}

/* Sweeps delays around the 60 us spin->sleep boundary and the 0 us early-yield boundary: no wake-up may be lost.
 * Returns the slowest command, in microseconds. */
uint64_t sweep_wake_races() {
    Drive drive;
    g_drive = &drive;
    IOLock lock;
    NvmeDriver d{};
    init_driver(d, lock, 60u);
    uint64_t slowest = 0u;
    for (int iter = 0; iter < 300; ++iter) {
        if (iter == 200) d.lowqd_spin.configure(1u);
        {
            std::lock_guard held(drive.m);
            drive.delay_us = static_cast<unsigned>(iter < 200 ? 45 + iter % 50 : iter % 40);
        }
        const uint64_t t0 = now_usec();
        int slot = acquire_slot(d);
        CHECK(slot >= 0);
        NvmeSqe cmd{};
        cmd.opc = kIoRead;
        CHECK(issue_io(d, slot, cmd));
        CHECK(await_io(d, slot, 500000ULL, 4096ULL));
        release_slot(d, slot);
        const uint64_t dt = now_usec() - t0;
        if (dt > slowest) slowest = dt;
    }
    CHECK(g_lost.load() == 0u);
    if (g_virtual) CHECK(g_irq.enabled()); /* real threads: three interrupts that come late also end that */
    g_drive = nullptr;
    return slowest;
}

void test_wake_race_boundary() {
    g_case = "wake_race_boundary, virtual time";
    for (uint64_t seed = 1; seed <= 20; ++seed) {
        Virtual time(seed, 20000u);
        CHECK(sweep_wake_races() < 8000ULL); /* a lost wake-up costs a nap of 10 ms */
    }
    /* Real threads can meet at places where virtual ones don't. How long a command takes says nothing here. */
    g_case = "wake_race_boundary, real threads";
    (void)sweep_wake_races();
}

void test_poll_budget_cap_and_timeout_reset() {
    g_case = "poll_budget_and_timeout_reset";
    Virtual time;
    Drive drive;
    g_drive = &drive;
    IOLock lock;
    NvmeDriver d{};
    init_driver(d, lock, 110u);

    /* Per-I/O poll budget cap: slot A finishes in 30us, slot B finishes in 400us. */
    int slot_a = acquire_slot(d);
    int slot_b = acquire_slot(d);
    CHECK(slot_a >= 0 && slot_b >= 0);
    NvmeSqe cmd_a{}, cmd_b{};
    cmd_a.opc = kIoRead;
    cmd_a.cdw15 = 30u;
    cmd_b.opc = kIoRead;
    cmd_b.cdw15 = 400u;
    CHECK(issue_io(d, slot_a, cmd_a));
    CHECK(issue_io(d, slot_b, cmd_b));
    CHECK(await_io(d, slot_b, 500000ULL, 4096ULL));
    CHECK(await_io(d, slot_a, 500000ULL, 4096ULL));
    release_slot(d, slot_a);
    release_slot(d, slot_b);
    CHECK((d.lowqd_spin.hits + d.lowqd_spin.misses) <= 2u);

    /* Hung controller timeout -> reset recovery, slot aborted cleanly, no infinite spin */
    {
        std::lock_guard held(drive.m);
        drive.hung = true;
    }
    const unsigned resets_before = drive.resets.load();
    int slot_h = acquire_slot(d);
    CHECK(slot_h >= 0);
    NvmeSqe cmd_h{};
    cmd_h.opc = kIoRead;
    CHECK(issue_io(d, slot_h, cmd_h));
    CHECK(!await_io(d, slot_h, 30000ULL, 4096ULL));
    CHECK(d.io.slots[slot_h].status == slots::kAborted);
    CHECK(drive.resets.load() == resets_before + 1u);
    release_slot(d, slot_h);

    /* Silent/lost-IRQ fallback: still completes via 10ms nap and disables dead IRQ after kMaxMissed */
    {
        std::lock_guard held(drive.m);
        drive.silent = true;
        drive.delay_us = 300u;
    }
    for (uint32_t k = 0; k < DeviceInterrupt::kMaxMissed; ++k) {
        int s = acquire_slot(d);
        CHECK(s >= 0);
        CHECK(issue_io(d, s, cmd_h));
        CHECK(await_io(d, s, 500000ULL, 4096ULL));
        release_slot(d, s);
    }
    CHECK(!g_irq.enabled());

    g_drive = nullptr;
}

} // namespace

int main() {
    test_policy_matrix();
    test_jacobson_budget_and_preemption();
    test_predictive_admission_and_hol_cpu_savings();
    test_live_modes_and_early_yield();
    test_wake_race_boundary();
    test_poll_budget_cap_and_timeout_reset();
    if (g_failures.load() != 0) {
        std::fprintf(stderr, "nvme_lowqd_spin: %d failure(s)\n", g_failures.load());
        return 1;
    }
    std::printf("nvme_lowqd_spin: OK\n");
    return 0;
}
