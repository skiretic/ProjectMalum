// SPDX-License-Identifier: MIT
#pragma once
/* malum_load_log=SECONDS: what the cores were busy with, as one line every so many seconds (mt6893_load_log.cpp).
 *
 * CPU time of processes and threads is the kernel's own accounting, the one that top shows. About 50 times a second every core
 * is asked what it runs at that moment, only to learn which processes and threads there are to look up: the number of such
 * answers is no measure of CPU time. The kernel wakes threads with timers together, so the asking thread meets those that wake
 * up often far more than their share. How busy a core was comes from the kernel's ticks. This part has no kernel calls:
 * tests/load_log_test.cpp. */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_disk_use.hpp"

namespace malum::load_log {

inline constexpr uint32_t kCores = 8u, kRows = 256u, kAccounts = 768u, kTop = 5u, kLineBytes = 256u;
/* Printed at the end, together within the 16 KiB that the device keeps of it. */
inline constexpr uint32_t kKept = 10u, kHistory = 48u;

/* Whom one core ran in one period. Only this core writes, with interrupts off; the observing thread reads meanwhile. */
struct Core {
    struct Row {
        uint64_t thread;
        int32_t pid;
    } rows[kRows];
    uint32_t used; /* atomic: rows below it do not change any more */

    void add(int32_t pid, uint64_t thread) noexcept {
        const uint32_t n = used;
        for (uint32_t i = 0u; i < n; ++i)
            if (rows[i].thread == thread && rows[i].pid == pid) return;
        if (n == kRows) return; /* what it uses is in Report::others */
        rows[n] = {thread, pid};
        __atomic_store_n(&used, n + 1u, __ATOMIC_RELEASE);
    }
};

/* The CPU time of one process, or of one thread. */
struct Account {
    uint64_t thread; /* 0: the process */
    uint64_t last;   /* nanoseconds, the newest reading */
    uint64_t used;   /* in this period */
    int32_t pid;     /* the kernel is 0 */
    bool read, ended;
    char name[20];

    /* The first reading only says where to start: what was used before belongs to no known period. A smaller one than before is
     * a new program in the same process, or a new process with the old number: all of it is new. */
    void reading(uint64_t ns) noexcept {
        if (read) used += ns >= last ? ns - last : ns;
        last = ns;
        read = true;
    }
};

/* A share in tenths of a percent of one core: 1000 is one whole core, a process with two busy threads can have 2000. */
inline constexpr uint32_t share(uint64_t ns, uint64_t period_us) noexcept {
    return period_us == 0u ? 0u : static_cast<uint32_t>((ns + period_us / 2u) / period_us);
}

struct Accounts {
    Account rows[kAccounts];
    uint32_t used;

    /* The account, or a new one without a reading; nullptr when there is no room. */
    Account *find(int32_t pid, uint64_t thread) noexcept {
        for (uint32_t i = 0u; i < used; ++i)
            if (rows[i].pid == pid && rows[i].thread == thread && !rows[i].ended) return &rows[i];
        if (used == kAccounts) return nullptr;
        rows[used] = {};
        rows[used].pid = pid;
        rows[used].thread = thread;
        return &rows[used++];
    }
    /* The busiest one that `wanted` accepts. */
    template <class F> const Account *busiest(F wanted) const noexcept {
        const Account *best = nullptr;
        for (uint32_t i = 0u; i < used; ++i)
            if (wanted(rows[i]) && (!best || rows[i].used > best->used)) best = &rows[i];
        return best;
    }
    /* A new period. Who ended goes; when it gets full, also who used nothing: it is found again when it runs. */
    void next() noexcept {
        const bool full = used > kAccounts / 4u * 3u;
        uint32_t kept = 0u;
        for (uint32_t i = 0u; i < used; ++i) {
            if (rows[i].ended || (full && rows[i].used == 0u)) continue;
            if (kept != i) rows[kept] = rows[i];
            rows[kept++].used = 0u;
        }
        used = kept;
    }
};

/* Tenths of a percent from ticks: user and system against idle. */
inline constexpr uint32_t busy_tenths(uint32_t busy, uint32_t idle) noexcept {
    const uint64_t all = static_cast<uint64_t>(busy) + idle;
    return all == 0u ? 0u : static_cast<uint32_t>(busy * 1000ull / all);
}

/* A line that is cut at its end, never beyond. */
class Text {
  public:
    void word(const char *s) noexcept {
        while (*s && used_ + 1u < kLineBytes) {
            /* a program chooses its own name */
            text_[used_++] = *s >= ' ' && *s < 127 ? *s : '?';
            ++s;
        }
        text_[used_] = '\0';
    }
    void number(uint64_t v) noexcept {
        char digits[21];
        uint32_t at = sizeof(digits) - 1u;
        digits[at] = '\0';
        do
            digits[--at] = static_cast<char>('0' + v % 10u);
        while ((v /= 10u) != 0u);
        word(digits + at);
    }
    void tenths(uint64_t v) noexcept {
        number(v / 10u);
        const char rest[]{'.', static_cast<char>('0' + v % 10u), '\0'};
        word(rest);
    }
    void percent(uint32_t tenths) noexcept { number((tenths + 5u) / 10u); }
    const char *get() const noexcept { return text_; }

  private:
    char text_[kLineBytes] = {};
    uint32_t used_ = 0u;
};

/* What a core was at when it was asked. The kernel is process 0. The others go by the base priority of the thread, which its
 * quality of service decides: 46 and more is what the user looks at or hears (the program in front, WindowServer, audio), 31 to
 * 45 is ordinary work, 5 to 30 can wait, below that is background work. */
enum Kind : uint8_t { kUnknown, kIdle, kBackground, kLow, kNormal, kFront, kKernel, kKinds };

inline constexpr Kind kind_of(int32_t pid, int32_t base_priority) noexcept {
    if (pid == 0) return kKernel;
    return base_priority >= 46   ? kFront
           : base_priority >= 31 ? kNormal
           : base_priority >= 5  ? kLow
                                 : kBackground;
}

/* Where threads run, while the kernel takes all cores for equal: counts of answers. Threads that wake up often are met too often,
 * so these numbers only compare small with big cores; for CPU time there is Accounts. */
struct Places {
    uint64_t rounds;
    uint64_t on[kKinds][2]; /* on a small, on a big core */
    uint64_t missed
        [2]
        [2]; /* kNormal, kFront on a small core while a big one was idle; while one did work that can wait */

    /* The answers of one round, all within some microseconds. The asking thread's own core is kUnknown, so a big core that it
     * keeps busy is never taken for idle: 'missed' is rather too low than too high. */
    void look(const uint8_t *kinds, uint32_t n, uint32_t first_big) noexcept {
        bool idle = false, waits = false;
        for (uint32_t i = first_big; i < n; ++i) {
            idle |= kinds[i] == kIdle;
            waits |= kinds[i] == kLow || kinds[i] == kBackground;
        }
        ++rounds;
        for (uint32_t i = 0u; i < n; ++i) {
            const uint8_t k = kinds[i];
            if (k >= kKinds) continue;
            ++on[k][i >= first_big];
            if (i < first_big && (k == kNormal || k == kFront) && (idle || waits))
                ++missed[k == kFront][!idle];
        }
    }
    void add(const Places &p) noexcept {
        rounds += p.rounds;
        for (uint32_t k = 0u; k < kKinds; ++k)
            for (uint32_t b = 0u; b < 2u; ++b)
                on[k][b] += p.on[k][b];
        for (uint32_t f = 0u; f < 2u; ++f)
            for (uint32_t b = 0u; b < 2u; ++b)
                missed[f][b] += p.missed[f][b];
    }
};

/* "front 52% of a core, 23% of it on small ones (15% with a big one idle, 4% with one at work that can wait)" and so on. */
inline void write(const Places &p, Text &t) noexcept {
    constexpr struct {
        Kind kind;
        const char *name;
    } kRows[]{{kFront, "front "},
              {kNormal, "; normal "},
              {kLow, "; low "},
              {kBackground, "; background "},
              {kKernel, "; kernel "}};
    const auto share = [&](uint64_t part, uint64_t all) {
        t.number(all == 0u ? 0u : (part * 100u + all / 2u) / all);
    };
    for (const auto &r : kRows) {
        const uint64_t small = p.on[r.kind][0], all = small + p.on[r.kind][1];
        t.word(r.name);
        share(all, p.rounds);
        t.word(", small ");
        share(small, all);
        t.word("%");
        if (r.kind != kFront && r.kind != kNormal) continue;
        const uint64_t (&missed)[2] = p.missed[r.kind == kFront];
        t.word(" (big idle ");
        share(missed[0], all);
        t.word("%, at low work ");
        share(missed[1], all);
        t.word("%)");
    }
    t.word("; ");
    t.number(p.rounds);
    t.word(" looks, not CPU time");
}

struct Report {
    uint32_t seconds, cores;
    uint32_t busy[kCores];          /* tenths */
    uint32_t kernel, kernel_thread; /* tenths, without idle; its busiest thread */
    struct {
        char name[20];
        uint32_t tenths;
    } top[kTop];
    uint32_t tops, others; /* tenths of all that the cores did besides */
    uint32_t window_server, busiest_thread,
        busy_threads; /* tenths; threads with a tenth of a core and more */
    int32_t chip_mc;  /* 0: unknown */
    uint32_t fan;     /* of 255 */
};

inline bool is_window_server(const char *name) noexcept {
    constexpr char kName[] = "WindowServer";
    for (uint32_t i = 0u; i < sizeof(kName); ++i)
        if (name[i] != kName[i]) return false;
    return true;
}

/* The shares of a period, after Report::busy. */
inline void fill(Report &r, const Accounts &a, uint64_t period_us) noexcept {
    const Account *top[kTop] = {}, *server = nullptr;
    uint64_t known = 0u; /* nanoseconds */
    for (r.tops = 0u; r.tops < kTop; ++r.tops) {
        const Account *next = a.busiest([&](const Account &x) {
            for (uint32_t i = 0u; i < r.tops; ++i)
                if (top[i] == &x) return false;
            return x.thread == 0u && x.pid != 0 && share(x.used, period_us) != 0u;
        });
        if (!next) break;
        top[r.tops] = next;
        auto &to = r.top[r.tops];
        for (uint32_t i = 0u; i < sizeof(to.name); ++i)
            to.name[i] = next->name[i];
        to.tenths = share(next->used, period_us);
        known += next->used;
    }
    for (uint32_t i = 0u; i < a.used; ++i) {
        const Account &x = a.rows[i];
        if (x.thread != 0u) continue;
        if (x.pid == 0) {
            r.kernel = share(x.used, period_us);
            known += x.used;
        } else if (is_window_server(x.name) && (!server || x.used > server->used)) {
            server = &x;
        }
    }
    if (const Account *t = a.busiest([](const Account &x) { return x.thread != 0u && x.pid == 0; }))
        r.kernel_thread = share(t->used, period_us);
    if (server) {
        r.window_server = share(server->used, period_us);
        for (uint32_t i = 0u; i < a.used; ++i) {
            if (a.rows[i].thread == 0u || a.rows[i].pid != server->pid) continue;
            const uint32_t tenths = share(a.rows[i].used, period_us);
            if (tenths > r.busiest_thread) r.busiest_thread = tenths;
            r.busy_threads += tenths >= 100u;
        }
    }
    /* All that the cores did and nobody above: other processes, ended ones, and interrupts, if the kernel counts them so. */
    uint32_t all = 0u;
    for (uint32_t i = 0u; i < r.cores && i < kCores; ++i)
        all += r.busy[i];
    const uint32_t named = share(known, period_us);
    r.others = all > named ? all - named : 0u;
}

inline void write(const Report &r, Text &t) noexcept {
    t.word("t=");
    t.number(r.seconds);
    t.word(" cores");
    for (uint32_t i = 0u; i < r.cores && i < kCores; ++i) {
        t.word(" ");
        t.percent(r.busy[i]);
    }
    t.word("; kernel ");
    t.percent(r.kernel);
    t.word(" (one thread ");
    t.percent(r.kernel_thread);
    t.word(")");
    for (uint32_t i = 0u; i < r.tops && i < kTop; ++i) {
        t.word(", ");
        t.word(r.top[i].name);
        t.word(" ");
        t.percent(r.top[i].tenths);
    }
    t.word(", others ");
    t.percent(r.others);
    if (r.window_server != 0u) {
        t.word("; WindowServer ");
        t.percent(r.window_server);
        t.word(", its busiest thread ");
        t.percent(r.busiest_thread);
        t.word(" of ");
        t.number(r.busy_threads);
    }
    if (r.chip_mc > 0) {
        t.word("; chip ");
        t.number(static_cast<uint32_t>(r.chip_mc + 500) / 1000u);
        t.word(" C, fan ");
        t.number(r.fan);
    }
}

/* Microseconds, bytes and pages of one period, for a second line. */
struct Storage {
    uint32_t seconds; /* since the start */
    uint64_t period_us;
    bool has_card;
    mt6893_msdc::DiskUse card;
    uint64_t paged_in, compressed, decompressed; /* pages of 16 KiB */
    uint64_t free_pages;
};

/* Tenths of MB/s: a byte per microsecond is one MB/s. */
inline constexpr uint64_t speed(uint64_t bytes, uint64_t us) noexcept {
    return us == 0u ? 0u : bytes * 10u / us;
}

inline void write(const Storage &s, Text &t) noexcept {
    const uint64_t us = s.period_us;
    t.word("t=");
    t.number(s.seconds);
    if (s.has_card) {
        const auto &c = s.card;
        t.word(" card busy ");
        t.number(us == 0u ? 0u : c.busy_us * 100u / us);
        t.word("%");
        for (unsigned way = 0u; way < 2u; ++way) {
            const uint64_t n = c.requests[way];
            t.word(way == 0u ? ", read " : ", written ");
            t.tenths(speed(c.bytes[way], us));
            t.word(" MB/s in ");
            t.number(n);
            t.word(", wait ");
            t.tenths(n == 0u ? 0u : c.wait_us[way] / n / 100u);
            t.word(" ms");
        }
        t.word(", longest ");
        t.number(c.longest_us / 1000u);
        t.word(" ms;");
    }
    t.word(" paged in ");
    t.tenths(speed(s.paged_in * 16384u, us));
    t.word(" MB/s, compressed ");
    t.tenths(speed(s.compressed * 16384u, us));
    t.word(", decompressed ");
    t.tenths(speed(s.decompressed * 16384u, us));
    t.word(", free ");
    t.number(s.free_pages / 64u);
    t.word(" MB");
}

/* What one report has, or several one after the other: sums, so that two become one without loss. A share is in tenths of a
 * percent times milliseconds. */
struct Brief {
    uint32_t seconds; /* since the start, at its end */
    uint64_t ms;
    uint64_t busy[3], cores[3];                  /* small, big and prime cores; how many times ms */
    uint64_t kernel, thread, window_server, top; /* thread: the kernel's busiest one */
    char name[20];                               /* of the busiest other process */
    uint64_t mhz[4], looks[4]; /* small, big and prime cores, GPU: the clocks each time that they were read */
    uint32_t chip_c;           /* the hottest */
    uint64_t pictures, gpu_us, jobs, failed;
    uint64_t requests[2], bytes[2], wait_us[2], longest_us; /* internal storage, read and written */
    uint64_t paged_in, compressed, free_mb;                 /* pages of 16 KiB; free: the least */
    uint64_t draws[4];                                      /* enum Draws */
};
/* WindowServer's: drawn by the GPU, by the CPU, not drawn at all; pipelines that the GPU path declined. */
enum Draws { kDrawsGpu, kDrawsCpu, kDrawsSkipped, kDeclined, kDraws };

inline void merge(Brief &a, const Brief &b) noexcept {
    const auto add = [](auto &to, const auto &from) {
        for (uint32_t i = 0u; i < sizeof(to) / sizeof(to[0]); ++i)
            to[i] += from[i];
    };
    a.seconds = b.seconds;
    a.ms += b.ms;
    add(a.busy, b.busy);
    add(a.cores, b.cores);
    a.kernel += b.kernel;
    a.thread += b.thread;
    a.window_server += b.window_server;
    if (b.top > a.top) {
        a.top = b.top;
        for (uint32_t i = 0u; i < sizeof(a.name); ++i)
            a.name[i] = b.name[i];
    }
    add(a.mhz, b.mhz);
    add(a.looks, b.looks);
    if (b.chip_c > a.chip_c) a.chip_c = b.chip_c;
    a.pictures += b.pictures;
    a.gpu_us += b.gpu_us;
    a.jobs += b.jobs;
    a.failed += b.failed;
    add(a.requests, b.requests);
    add(a.bytes, b.bytes);
    add(a.wait_us, b.wait_us);
    if (b.longest_us > a.longest_us) a.longest_us = b.longest_us;
    a.paged_in += b.paged_in;
    a.compressed += b.compressed;
    if (b.free_mb < a.free_mb) a.free_mb = b.free_mb;
    add(a.draws, b.draws);
}

/* The whole run in a fixed number of lines: when they are used up, each two become one. */
struct History {
    Brief lines[kHistory];
    uint32_t used, per_line; /* reports in a full line */
    uint32_t in_last;

    void add(const Brief &b) noexcept {
        if (per_line == 0u) per_line = 1u;
        if (used != 0u && in_last < per_line) {
            merge(lines[used - 1u], b);
            ++in_last;
            return;
        }
        if (used == kHistory) {
            for (uint32_t i = 0u; i < kHistory / 2u; ++i) {
                lines[i] = lines[2u * i];
                merge(lines[i], lines[2u * i + 1u]);
            }
            used = kHistory / 2u;
            per_line *= 2u;
        }
        lines[used++] = b;
        in_last = 1u;
    }
};

/* A line of the console has room for 256 characters. */
inline constexpr char kLegend[2][200] = {"end/length in s: % of a core for small, big, prime; k kernel (its "
                                         "busiest thread) w WindowServer, busiest other; MHz of "
                                         "small, big, prime, GPU; chip; pictures, GPU busy, jobs, failed;",
                                         "storage: r reads*ms each, w writes*ms each, longest ms; MB/s paged "
                                         "in, compressed, MB free; draws by GPU/by CPU/not "
                                         "drawn, declined pipelines"};

inline void write(const Brief &b, Text &t) noexcept {
    const uint64_t ms = b.ms == 0u ? 1u : b.ms;
    const auto share = [&](const char *what, uint64_t sum) {
        t.word(what);
        t.percent(static_cast<uint32_t>(sum / ms));
    };
    const auto number = [&](const char *what, uint64_t n) {
        t.word(what);
        t.number(n);
    };
    number("", b.seconds);
    number("/", (b.ms + 500u) / 1000u);
    t.word(":");
    for (uint32_t i = 0u; i < 3u; ++i) {
        t.word(" ");
        t.percent(static_cast<uint32_t>(b.cores[i] == 0u ? 0u : b.busy[i] / b.cores[i]));
    }
    share(" k", b.kernel);
    share("(", b.thread);
    share(") w", b.window_server);
    if (b.name[0]) {
        t.word(" ");
        t.word(b.name);
        share(" ", b.top);
    }
    t.word(";");
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (b.looks[i] == 0u)
            t.word(" ?");
        else
            number(" ", b.mhz[i] / b.looks[i]);
    }
    number(" ", b.chip_c);
    number("C; ", b.pictures);
    number(" pic, ", b.gpu_us / 10u / ms);
    number("% ", b.jobs);
    number(" ", b.failed);
    for (uint32_t way = 0u; way < 2u; ++way) {
        number(way == 0u ? "; r" : " w", b.requests[way]);
        t.word("*");
        t.tenths(b.requests[way] == 0u ? 0u : b.wait_us[way] / b.requests[way] / 100u);
    }
    number(" max ", b.longest_us / 1000u);
    t.word("; ");
    t.tenths(speed(b.paged_in * 16384u, ms * 1000u));
    t.word(" ");
    t.tenths(speed(b.compressed * 16384u, ms * 1000u));
    number(" ", b.free_mb);
    number("; ", b.draws[kDrawsGpu]);
    number("/", b.draws[kDrawsCpu]);
    number("/", b.draws[kDrawsSkipped]);
    number(" ", b.draws[kDeclined]);
}

/* What others count; it is in the next report. Without malum_load_log these do nothing. */
void count_picture(uint64_t pictures) noexcept;
void count_gpu(uint64_t busy_us, uint64_t jobs, uint64_t failed) noexcept;
void count_draws(const uint64_t (&draws)[kDraws]) noexcept;

void start() noexcept;
/* Stores a line without its end, to be printed once more with the others; only with malum_load_log. */
void keep(const char *line) noexcept;
void print_kept() noexcept; /* the whole run in short, then the newest lines once more */

} // namespace malum::load_log
