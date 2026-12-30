// SPDX-License-Identifier: MIT
/* What the cores were busy with: see mt6893_load_log.hpp.
 *
 * Every 17 to 23 ms a thread interrupts each other core for a moment. The core notes process and thread that it was running. Its
 * own core is left out in that round: it would only find itself. The kernel waits for a core that still owes an answer, and panics
 * in the end: so only a running core is asked, and not again before it has answered.
 *
 * What was noted is looked up in the kernel's accounting right away, about every two seconds and at the end of a period, with the
 * two functions that answer proc_pidinfo(). A program that ends loses at most what it used since the last look, to 'others'. */

#include "mt6893_load_log.hpp"

#include "malum_platform.hpp"
#include "mt6893_clock.hpp"
#include "mt6893_cpu_labels.hpp"
#include "mt6893_safety.hpp"
#include "mt6893_sched_big.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_gpu {
uint32_t clock_khz() noexcept;
}

/* Of <sys/proc_info.h>. build_mt6893_kext.py finds the functions, which are not exported, and checks what they store where. */
struct proc_taskinfo {
    uint64_t virtual_size, resident_size, user, system; /* the times in ticks of mach_absolute_time() */
    uint64_t rest[8];
};
static_assert(sizeof(proc_taskinfo) == 96);
struct proc_threadinfo {
    uint64_t user, system; /* nanoseconds */
    uint32_t rest[8];
    char name[64];
};
static_assert(sizeof(proc_threadinfo) == 112);
extern malum::task_t kpi_kernel_task;
extern "C" malum::task_t kpi_proc_task(void *proc);
extern "C" void kpi_fill_taskprocinfo(malum::task_t task, proc_taskinfo *info);
/* 0: found. With by_id, `thread` is what thread_tid() returns. */
extern "C" int kpi_fill_taskthreadinfo(malum::task_t task, uint64_t thread, bool by_id, proc_threadinfo *info,
                                       void *vnode, uint32_t *vnode_id);

namespace malum::load_log {
namespace {

constexpr uint32_t kSecondsMin = 5u, kRepeatEvery = 2u, kClockEvery = 25u, /* rounds: about twice a second */
    kReadEvery = 100u;
constexpr uint32_t kKindRoom = 8u;
static_assert(kKinds <= kKindRoom);
constexpr int kCpuBasic = 1,
              kCpuLoad = 2; /* PROCESSOR_BASIC_INFO; PROCESSOR_CPU_LOAD_INFO: user, system, idle, nice */

struct State {
    Core cores[2][kCores];  /* one is being filled, the other one read */
    Accounts accounts;      /* only the observing thread's */
    uint32_t noted[kCores]; /* rows of the filling side that have an account */
    uint64_t accounts_us;   /* when the period began */
    uint32_t busy[kCores], idle[kCores];
    char kept[kKept][kLineBytes];
    History history;
    Brief brief; /* the report that is being made; only the observing thread's */
    uint64_t pictures, gpu_us, jobs, failed, draws[kDraws]; /* atomic: counted since the last report */
    mt6893_msdc::DiskUse card, ufs;                         /* what the last report saw */
    uint64_t paged_in, compressed, decompressed, storage_us;
    uint32_t lines;         /* atomic: ever written */
    uint32_t filling;       /* atomic */
    uint32_t owes[kCores];  /* atomic: asked, and no answer yet */
    uint32_t round;         /* atomic: the newest one, from 1 */
    uint32_t found[kCores]; /* atomic: round * 8 + Kind, each core's newest answer */
    uint32_t first_big;
    Places places, all_places; /* this period's, only the observing thread's; all until the last report */
    uint32_t period, count;
};
State *g_state = nullptr;

void more(uint64_t &sum, uint64_t n) noexcept {
    (void)__atomic_fetch_add(&sum, n, __ATOMIC_RELAXED);
}
uint64_t taken(uint64_t &sum) noexcept {
    return __atomic_exchange_n(&sum, uint64_t{0}, __ATOMIC_RELAXED);
}

/* struct processor: the thread that runs when nothing else does. processor_start() makes it here if there is none. */
void *idle_thread(void *processor) noexcept {
    return *reinterpret_cast<void *const *>(static_cast<const char *>(processor) + 16);
}

/* thread::base_pri; build_mt6893_kext.py checks the offset. Only of a thread that cannot end meanwhile. */
int32_t base_priority(const void *thread) noexcept {
    return *reinterpret_cast<const int16_t *>(static_cast<const char *>(thread) + 486);
}

/* On the asked core, in its interrupt. */
void answer(void *arg) {
    auto *s = static_cast<State *>(arg);
    const int cpu = kpi_cpu_number();
    if (cpu < 0 || static_cast<uint32_t>(cpu) >= s->count) return;
    const uint32_t side = __atomic_load_n(&s->filling, __ATOMIC_ACQUIRE);
    Core &core = s->cores[side][cpu];
    void *const thread = kpi_current_thread(), *const processor = kpi_cpu_to_processor(cpu);
    Kind kind = kIdle;
    if (!processor || thread != idle_thread(processor)) { /* idle: nothing to look up */
        const int32_t pid = kpi_proc_pid(kpi_current_proc());
        core.add(pid, kpi_thread_tid(thread));
        kind = kind_of(pid, base_priority(thread));
    }
    __atomic_store_n(&s->found[cpu], __atomic_load_n(&s->round, __ATOMIC_ACQUIRE) * kKindRoom + kind,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&s->owes[cpu], 0u, __ATOMIC_RELEASE);
}

bool runs(uint32_t core) noexcept {
    int basic[5] = {}; /* type, subtype, running, number, first */
    uint32_t count = 5u;
    void *host = nullptr;
    void *cpu = kpi_cpu_to_processor(static_cast<int>(core));
    return cpu && kpi_processor_info(cpu, kCpuBasic, &host, basic, &count) == 0 && basic[2] != 0;
}

void ask(State &s, uint32_t core) noexcept {
    if (__atomic_load_n(&s.owes[core], __ATOMIC_ACQUIRE) != 0u || !runs(core)) return;
    __atomic_store_n(&s.owes[core], 1u, __ATOMIC_RELEASE);
    if (kpi_cpu_xcall(static_cast<int>(core), answer, &s) != 0)
        __atomic_store_n(&s.owes[core], 0u, __ATOMIC_RELEASE);
}

/* The answers of the round before; the cores had 17 ms for them. */
void look_at_places(State &s) noexcept {
    uint8_t kinds[kCores];
    for (uint32_t i = 0u; i < s.count; ++i) {
        const uint32_t found = __atomic_load_n(&s.found[i], __ATOMIC_ACQUIRE);
        kinds[i] = found / kKindRoom == s.round % (~0u / kKindRoom + 1u)
                       ? static_cast<uint8_t>(found % kKindRoom)
                       : kUnknown;
    }
    if (s.round != 0u) s.places.look(kinds, s.count, s.first_big);
    (void)__atomic_add_fetch(&s.round, 1u, __ATOMIC_RELEASE);
}

void read_ticks(State &s, Report &r) noexcept {
    for (uint32_t i = 0u; i < s.count; ++i) {
        int ticks[4] = {};
        uint32_t count = 4u;
        void *host = nullptr;
        void *cpu = kpi_cpu_to_processor(static_cast<int>(i));
        if (!cpu || kpi_processor_info(cpu, kCpuLoad, &host, ticks, &count) != 0) continue;
        const uint32_t busy = static_cast<uint32_t>(ticks[0]) + static_cast<uint32_t>(ticks[1]);
        const auto idle = static_cast<uint32_t>(ticks[2]);
        r.busy[i] = busy_tenths(busy - s.busy[i], idle - s.idle[i]);
        s.busy[i] = busy;
        s.idle[i] = idle;
    }
}

/* False: there is no such process any more, or no such thread. */
bool cpu_time(task_t task, uint64_t thread, uint64_t &ns) noexcept {
    if (thread != 0u) {
        proc_threadinfo info = {};
        if (kpi_fill_taskthreadinfo(task, thread, true, &info, nullptr, nullptr) != 0) return false;
        ns = info.user + info.system;
        return true;
    }
    proc_taskinfo info = {};
    kpi_fill_taskprocinfo(task, &info);
    kpi_absolutetime_to_nanoseconds(info.user + info.system, &ns);
    return true;
}

void look_up(Account &a) noexcept {
    uint64_t ns = 0u;
    if (a.pid == 0) {
        if (cpu_time(kpi_kernel_task, a.thread, ns))
            a.reading(ns);
        else
            a.ended = true;
        return;
    }
    void *const proc = kpi_proc_find(a.pid); /* not one that has ended */
    const task_t task = proc ? kpi_proc_task(proc) : nullptr;
    if (task && cpu_time(task, a.thread, ns))
        a.reading(ns);
    else
        a.ended = true;
    if (proc) (void)kpi_proc_rele(proc);
    if (task && a.thread == 0u) kpi_proc_name(a.pid, a.name, sizeof(a.name) - 1);
}

/* An account for everybody whom the cores have met since the last time. Threads only of the kernel and WindowServer. */
void look_up_new(State &s) noexcept {
    const Core *cores = s.cores[s.filling];
    for (uint32_t c = 0u; c < s.count; ++c) {
        const uint32_t used = __atomic_load_n(&cores[c].used, __ATOMIC_ACQUIRE);
        for (uint32_t &i = s.noted[c]; i < used; ++i) {
            const Core::Row &row = cores[c].rows[i];
            Account *process = s.accounts.find(row.pid, 0u);
            if (process && !process->read) look_up(*process);
            if (row.pid != 0 && (!process || !is_window_server(process->name))) continue;
            Account *thread = s.accounts.find(row.pid, row.thread);
            if (thread && !thread->read) look_up(*thread);
        }
    }
}

/* The kernel is always there: this thread is one of its own, and with a single core nobody is ever asked. */
void look_up_all(State &s, bool threads) noexcept {
    (void)s.accounts.find(0, 0u);
    for (uint32_t i = 0u; i < s.accounts.used; ++i) {
        Account &a = s.accounts.rows[i];
        if (!a.ended && (threads || a.thread == 0u)) look_up(a);
    }
}

void report(State &s) noexcept {
    Report r = {};
    look_up_all(s, true);
    const uint64_t us = now_usec();
    r.seconds = static_cast<uint32_t>(us / 1000000u);
    r.cores = s.count;
    read_ticks(s, r);
    fill(r, s.accounts, us - s.accounts_us);
    s.accounts.next();
    s.accounts_us = us;
    const auto heat = mt6893_safety::last_reading();
    if (heat.soc_ok) {
        r.chip_mc = heat.soc_mc;
        r.fan = heat.duty;
    }
    /* Cores 0 to 3 are the small ones, 7 is the prime core. */
    Brief &b = s.brief;
    for (uint32_t i = 0u; i < r.cores; ++i) {
        const uint32_t kind = i < 4u ? 0u : i < 7u ? 1u : 2u;
        b.busy[kind] += r.busy[i];
        ++b.cores[kind];
    }
    b.seconds = r.seconds;
    b.kernel = r.kernel;
    b.thread = r.kernel_thread;
    b.window_server = r.window_server;
    for (uint32_t i = 0u; i < r.tops; ++i) {
        if (is_window_server(r.top[i].name)) continue;
        mem_copy(b.name, r.top[i].name, sizeof(b.name));
        b.top = r.top[i].tenths;
        break;
    }
    b.chip_c = r.chip_mc > 0 ? static_cast<uint32_t>(r.chip_mc + 500) / 1000u : 0u;
    Text line;
    write(r, line);
    klog("[MALUM-LOAD] %s\n", line.get());
    keep(line.get());
}

/* The first 40 words of vm_statistics64. */
union Memory {
    int words[104];
    struct {
        uint32_t free, active, inactive, wired;
        uint64_t zero_filled, reactivated, paged_in, paged_out, faults, cow, lookups, hits, purges;
        uint32_t purgeable, speculative;
        uint64_t decompressed, compressed;
    } v;
};
static_assert(offsetof(Memory, v.paged_in) == 32 && offsetof(Memory, v.compressed) == 104);

void report_storage(State &s, bool quiet) noexcept {
    Storage now = {};
    const uint64_t us = now_usec();
    now.seconds = static_cast<uint32_t>(us / 1000000u);
    now.period_us = us - s.storage_us;
    s.brief.ms = now.period_us / 1000u;
    s.storage_us = us;
    mt6893_msdc::DiskUse card = {};
    now.has_card = mt6893_msdc::take_use(card);
    if (now.has_card) {
        for (unsigned way = 0u; way < 2u; ++way) {
            now.card.bytes[way] = card.bytes[way] - s.card.bytes[way];
            now.card.requests[way] = card.requests[way] - s.card.requests[way];
            now.card.wait_us[way] = card.wait_us[way] - s.card.wait_us[way];
        }
        now.card.busy_us = card.busy_us - s.card.busy_us;
        now.card.longest_us = card.longest_us;
        s.card = card;
    }
    Memory memory = {};
    uint32_t count = 40u;
    if (kpi_vm_stats(memory.words, &count) == 0) {
        now.paged_in = memory.v.paged_in - s.paged_in;
        now.compressed = memory.v.compressed - s.compressed;
        now.decompressed = memory.v.decompressed - s.decompressed;
        now.free_pages = memory.v.free;
        s.brief.paged_in = now.paged_in;
        s.brief.compressed = now.compressed;
        s.brief.free_mb = now.free_pages / 64u;
        s.paged_in = memory.v.paged_in;
        s.compressed = memory.v.compressed;
        s.decompressed = memory.v.decompressed;
    }
    if (quiet) return;
    Text line;
    write(now, line);
    klog("[MALUM-LOAD] %s\n", line.get());
    keep(line.get());
}

void look_at_clocks(Brief &b) noexcept {
    uint32_t mhz[3] = {};
    if (mt6893_clock::now_mhz(mhz))
        for (uint32_t c = 0u; c < 3u; ++c) {
            b.mhz[c] += mhz[c];
            ++b.looks[c];
        }
    if (const uint32_t khz = mt6893_gpu::clock_khz()) {
        b.mhz[3] += khz / 1000u;
        ++b.looks[3];
    }
}

/* After report() and report_storage(): what others counted, the line of its own, and the run's history. */
void finish(State &s) noexcept {
    Brief &b = s.brief;
    b.pictures = taken(s.pictures);
    b.gpu_us = taken(s.gpu_us);
    b.jobs = taken(s.jobs);
    b.failed = taken(s.failed);
    for (uint32_t i = 0u; i < kDraws; ++i)
        b.draws[i] = taken(s.draws[i]);
    mt6893_msdc::DiskUse now = {};
    if (mt6893_ufs::take_use(now)) {
        for (unsigned way = 0u; way < 2u; ++way) {
            b.requests[way] = now.requests[way] - s.ufs.requests[way];
            b.bytes[way] = now.bytes[way] - s.ufs.bytes[way];
            b.wait_us[way] = now.wait_us[way] - s.ufs.wait_us[way];
        }
        b.longest_us = now.longest_us;
        s.ufs = now;
    }
    /* A share holds for the whole period: history adds shares times milliseconds. */
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (b.cores[i] != 0u) b.busy[i] = b.busy[i] * b.ms / b.cores[i];
        b.cores[i] = b.cores[i] != 0u ? b.ms : 0u;
    }
    b.kernel *= b.ms;
    b.thread *= b.ms;
    b.window_server *= b.ms;
    b.top *= b.ms;
    Text line;
    write(b, line);
    klog("[MALUM-LOAD] %s\n", line.get());
    s.history.add(b);
    mem_zero(&b, sizeof(b));
}

void print_moves(const char *tag) noexcept {
    mt6893_sched_big::Counts c{};
    uint32_t pauses = 0u;
    bool paused = false;
    if (mt6893_sched_big::counts(c, pauses, paused))
        klog("%s since the start: %llu moves from a small core to an idle big one, %u pauses because of "
             "heat%s; %llu taken by a small core first, "
             "%llu times a big core asked for one\n",
             tag, static_cast<unsigned long long>(c.moves), pauses, paused ? ", now too" : "",
             static_cast<unsigned long long>(c.missed), static_cast<unsigned long long>(c.pulls));
}

void observe(void *arg) {
    auto &s = *static_cast<State *>(arg);
    Report ignored = {};
    read_ticks(s, ignored);
    look_up_all(s, false);
    s.accounts_us = now_usec();
    report_storage(s, true);
    mem_zero(&s.brief, sizeof(s.brief));
    for (uint32_t reports = 1u;; ++reports) {
        const uint64_t end = now_usec() + s.period * 1000000ull;
        for (uint32_t round = 0u; now_usec() < end; ++round) {
            look_at_places(s);
            look_up_new(s);
            if (round % kReadEvery == kReadEvery - 1u) look_up_all(s, false);
            const int self = kpi_cpu_number(); /* a move to another core right now costs one answer */
            for (uint32_t i = 0u; i < s.count; ++i)
                if (static_cast<int>(i) != self) ask(s, i);
            if (round % kClockEvery == 0u) look_at_clocks(s.brief);
            kpi_IOSleep(17u + round * 5u % 7u); /* not in step with anything else */
        }
        const uint32_t side = s.filling;
        mem_zero(s.cores[side ^ 1u], sizeof(s.cores[0]));
        __atomic_store_n(&s.filling, side ^ 1u, __ATOMIC_RELEASE);
        mem_zero(s.noted, sizeof(s.noted));
        report(s);
        report_storage(s, false);
        Text places;
        write(s.places, places);
        klog("[MALUM-LOAD] %s\n", places.get());
        print_moves("[MALUM-LOAD]");
        s.all_places.add(s.places);
        mem_zero(&s.places, sizeof(s.places));
        finish(s);
        if (reports % kRepeatEvery == 0u) print_kept();
    }
}

} // namespace

void keep(const char *line) noexcept {
    State *s = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
    if (!s) return;
    char *to = s->kept[__atomic_fetch_add(&s->lines, 1u, __ATOMIC_ACQ_REL) % kKept];
    uint32_t i = 0u;
    for (; line[i] != '\0' && line[i] != '\n' && i < kLineBytes - 1u; ++i)
        to[i] = line[i];
    to[i] = '\0'; /* the last byte is never anything else, so a reader always finds an end */
}

void count_picture(uint64_t pictures) noexcept {
    if (State *s = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE)) more(s->pictures, pictures);
}
void count_gpu(uint64_t busy_us, uint64_t jobs, uint64_t failed) noexcept {
    State *s = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
    if (!s) return;
    more(s->gpu_us, busy_us);
    more(s->jobs, jobs);
    more(s->failed, failed);
}
void count_draws(const uint64_t (&draws)[kDraws]) noexcept {
    State *s = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0u; s && i < kDraws; ++i)
        more(s->draws[i], draws[i]);
}

/* The device keeps the last 16 KiB of the console: with this, the whole run is among them. A line of the history that is
 * being changed at this moment may come out wrong; the numbers are plain, so nothing worse happens. */
void print_kept() noexcept {
    const State *s = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0u; s && i < 2u; ++i)
        klog("[H] %s\n", kLegend[i]);
    if (s) {
        Text places;
        write(s->all_places, places);
        klog("[H] where threads ran, all of the run: %s\n", places.get());
        print_moves("[H]");
    }
    for (uint32_t i = 0u; s && i < s->history.used && i < kHistory; ++i) {
        Text line;
        write(s->history.lines[i], line);
        klog("[H] %s\n", line.get());
    }
    const uint32_t lines = s ? __atomic_load_n(&s->lines, __ATOMIC_ACQUIRE) : 0u;
    for (uint32_t i = lines > kKept ? lines - kKept : 0u; i < lines; ++i)
        klog("[L] %s\n", s->kept[i % kKept]);
}

void start() noexcept {
    int seconds = 0; /* a number is stored as 32 bits, whatever the buffer */
    if (!kpi_PE_parse_boot_argn("malum_load_log", &seconds, sizeof(seconds)) || seconds <= 0) return;
    auto *s = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    if (!s) return;
    mem_zero(s, sizeof(*s));
    s->period = static_cast<uint32_t>(seconds) < kSecondsMin ? kSecondsMin : static_cast<uint32_t>(seconds);
    const int count = kpi_ml_get_cpu_count();
    s->count = count < 1 ? 1u : count > static_cast<int>(kCores) ? kCores : static_cast<uint32_t>(count);
    s->first_big = mt6893_cpu_labels::first_big();
    __atomic_store_n(&g_state, s, __ATOMIC_RELEASE);
    if (!kpi_IOCreateThread(observe, s)) klog("[MALUM-LOAD] no thread\n");
}

} // namespace malum::load_log
