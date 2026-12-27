#pragma once
/* malum_load_log=SECONDS: what the cores were busy with, as one line every so many seconds (mt6893_load_log.cpp).
 *
 * The kernel exports no CPU time of a process. So every core is asked about 50 times a second what it runs at that moment, and
 * a process gets its share of the answers. How busy a core was comes from the kernel's own ticks. This part has no kernel
 * calls: tests/load_log_test.cpp. */

#include <stddef.h>
#include <stdint.h>

namespace malum::load_log {

inline constexpr uint32_t kCores = 8u, kRows = 256u, kTop = 5u, kLineBytes = 256u, kKept = 16u;

/* The answers of one core in one period. Only this core writes, with interrupts off. */
struct Core {
    struct Row {
        uint64_t thread;
        int32_t pid;
        uint32_t count;
    } rows[kRows];
    uint32_t used, total;

    void add(int32_t pid, uint64_t thread) noexcept {
        ++total;
        for (uint32_t i = 0u; i < used; ++i)
            if (rows[i].thread == thread && rows[i].pid == pid) {
                ++rows[i].count;
                return;
            }
        if (used < kRows) rows[used++] = {thread, pid, 1u}; /* else it is only in the total */
    }
};

/* A share in tenths of a percent of one core: 1000 is one whole core, a process with two busy threads can have 2000. */
struct Share {
    uint64_t key;
    uint32_t tenths;
};

inline constexpr int32_t kProcesses = -1;

/* Adds up by process, or the threads of one process. The kernel is process 0; an idle core is only in the total. Sorted, the
 * largest first. Returns how many there are. */
inline uint32_t add_up(const Core *cores, uint32_t n, Share *out, uint32_t room,
                       int32_t threads_of = kProcesses) noexcept {
    uint32_t used = 0u;
    for (uint32_t c = 0u; c < n; ++c) {
        const Core &core = cores[c];
        if (core.total == 0u) continue;
        for (uint32_t i = 0u; i < core.used; ++i) {
            const Core::Row &row = core.rows[i];
            if (threads_of != kProcesses && row.pid != threads_of) continue;
            const uint64_t key =
                threads_of != kProcesses ? row.thread : static_cast<uint64_t>(static_cast<uint32_t>(row.pid));
            /* In millionths first, so that many small ones do not vanish. */
            const uint32_t part = static_cast<uint32_t>(row.count * 1000000ull / core.total);
            uint32_t at = 0u;
            while (at < used && out[at].key != key)
                ++at;
            if (at == used) {
                if (used == room) continue;
                out[used++] = {key, 0u};
            }
            out[at].tenths += part;
        }
    }
    for (uint32_t i = 0u; i < used; ++i)
        out[i].tenths = (out[i].tenths + 500u) / 1000u;
    for (uint32_t i = 1u; i < used; ++i)
        for (uint32_t k = i; k > 0u && out[k].tenths > out[k - 1u].tenths; --k) {
            const Share s = out[k];
            out[k] = out[k - 1u];
            out[k - 1u] = s;
        }
    return used;
}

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
    void percent(uint32_t tenths) noexcept { number((tenths + 5u) / 10u); }
    const char *get() const noexcept { return text_; }

  private:
    char text_[kLineBytes] = {};
    uint32_t used_ = 0u;
};

struct Report {
    uint32_t seconds, cores;
    uint32_t busy[kCores];          /* tenths */
    uint32_t kernel, kernel_thread; /* tenths, without idle; its busiest thread */
    struct {
        char name[20];
        uint32_t tenths;
    } top[kTop];
    uint32_t tops, others; /* tenths of all the rest */
    uint32_t window_server, busiest_thread,
        busy_threads; /* tenths; threads with a tenth of a core and more */
    int32_t chip_mc;  /* 0: unknown */
    uint32_t fan;     /* of 255 */
};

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

void start() noexcept;
void print_kept() noexcept; /* the newest lines once more */

} // namespace malum::load_log
