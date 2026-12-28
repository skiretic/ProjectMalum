// SPDX-License-Identifier: MIT
/* Host test: shares of the cores by process and thread, and the line of a report. */
#include <cstdio>
#include <cstring>
#include <memory>

#include "mt6893_load_log.hpp"

using namespace malum::load_log;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char *what) {
        if (!ok) std::fprintf(stderr, "FAIL %s\n", what), ++failures;
    };
    auto cores = std::make_unique<Core[]>(3);
    /* Core 0: half WindowServer (7) thread 70, half the kernel. Then the same again as idle. Core 1: all of it, two threads. Core 2 was not asked. */
    for (int i = 0; i < 1000; ++i) {
        cores[0].add(i % 2 ? 7 : 0, i % 2 ? 70 : 1);
        cores[1].add(7, i % 4 ? 71 : 70);
    }
    Share out[8];
    check(add_up(cores.get(), 3, out, 8) == 2 && out[0].key == 7 && out[0].tenths == 1500 &&
              out[1].key == 0 && out[1].tenths == 500,
          "by process");
    check(add_up(cores.get(), 3, out, 8, 7) == 2 && out[0].tenths == 750 && out[1].tenths == 750,
          "by thread");
    check(add_up(cores.get(), 3, out, 8, 0) == 1 && out[0].tenths == 500, "kernel threads");
    check(add_up(cores.get(), 3, out, 8, 9) == 0, "unknown process");
    cores[0].total += 1000; /* idle */
    check(add_up(cores.get(), 3, out, 8, 0) == 1 && out[0].tenths == 250, "idle");
    /* More threads than rows: the total still counts them. */
    auto full = std::make_unique<Core[]>(1);
    for (uint32_t i = 0; i < kRows * 2; ++i)
        full[0].add(5, i);
    check(full[0].used == kRows && full[0].total == kRows * 2, "rows");
    check(add_up(full.get(), 1, out, 8) == 1 && out[0].tenths >= 499 && out[0].tenths <= 501, "rest");
    auto many = std::make_unique<Core[]>(1);
    for (int i = 1; i <= 20; ++i)
        for (int k = 0; k < i; ++k)
            many[0].add(i, 1);
    Share all[32];
    check(add_up(many.get(), 1, all, 32) == 20 && all[0].key == 20 && all[19].key == 1, "sorted");
    check(add_up(many.get(), 1, out, 8) == 8, "room");
    check(busy_tenths(0, 0) == 0 && busy_tenths(3, 1) == 750 && busy_tenths(4000000000u, 0) == 1000, "ticks");

    /* Where threads run. Two small and two big cores. */
    check(kind_of(0, 95) == kKernel && kind_of(5, 47) == kFront && kind_of(5, 46) == kFront && kind_of(5, 37) == kNormal &&
              kind_of(5, 31) == kNormal && kind_of(5, 20) == kLow && kind_of(5, 4) == kBackground,
          "kinds");
    Places p = {};
    const auto look = [&](Kind a, Kind b, Kind c, Kind d) {
        const uint8_t kinds[]{a, b, c, d};
        p.look(kinds, 4, 2);
    };
    look(kFront, kIdle, kIdle, kFront);         /* a big core was free */
    look(kFront, kNormal, kBackground, kFront); /* one did what can wait */
    look(kFront, kBackground, kFront, kNormal); /* nothing was better */
    look(kIdle, kFront, kUnknown, kFront);      /* the asking thread was on the big one: not counted as free */
    look(kIdle, kIdle, kLow, kIdle);
    check(p.rounds == 5 && p.on[kFront][0] == 4 && p.on[kFront][1] == 4 && p.missed[1][0] == 1 && p.missed[1][1] == 1 &&
              p.missed[0][0] == 0 && p.missed[0][1] == 1 && p.on[kLow][1] == 1 && p.on[kUnknown][1] == 1,
          "places");
    Text where;
    write(p, where);
    check(!std::strcmp(where.get(),
                       "front 160, small 50% (big idle 13%, at low work 13%); normal 40, small 50% (big idle 0%, at low work 50%); "
                       "low 20, small 0%; background 40, small 50%; kernel 0, small 0%; 5 looks"),
          where.get());
    Places twice = p;
    twice.add(p);
    check(twice.rounds == 10 && twice.on[kFront][0] == 8 && twice.missed[0][1] == 2, "places added");
    for (auto &row : twice.on)
        row[0] = row[1] = 1u << 30;
    twice.rounds = 1u << 28;
    Text longest;
    write(twice, longest);
    check(std::strlen(longest.get()) < 215, "a line of the console, with its beginning");

    Report r = {};
    r.seconds = 90;
    r.cores = 2;
    r.busy[0] = 1000;
    r.busy[1] = 55;
    r.kernel = 304;
    r.kernel_thread = 100;
    std::strcpy(r.top[0].name, "Safari\n%s");
    r.top[0].tenths = 1204;
    r.tops = 1;
    r.others = 21;
    r.window_server = 996;
    r.busiest_thread = 900;
    r.busy_threads = 1;
    r.chip_mc = 41600;
    r.fan = 80;
    Text t;
    write(r, t);
    check(!std::strcmp(t.get(),
                       "t=90 cores 100 6; kernel 30 (one thread 10), Safari?%s 120, others 2; WindowServer "
                       "100, its busiest thread 90 of 1; "
                       "chip 42 C, fan 80"),
          t.get());
    Storage s = {};
    s.seconds = 90;
    s.period_us = 30000000;
    s.has_card = true;
    s.card = {{600000000, 3000000}, {1000, 10}, {22100000, 0}, 24900000, 812345};
    s.paged_in = 18000;
    s.free_pages = 6400;
    Text d;
    write(s, d);
    check(!std::strcmp(
              d.get(),
              "t=90 card busy 83%, read 20.0 MB/s in 1000, wait 22.1 ms, written 0.1 MB/s in 10, wait 0.0 "
              "ms, longest 812 ms; paged in 9.8 MB/s, compressed 0.0, decompressed 0.0, free 100 MB"),
          d.get());
    s = {};
    Text none;
    write(s, none);
    check(!std::strcmp(none.get(), "t=0 paged in 0.0 MB/s, compressed 0.0, decompressed 0.0, free 0 MB"),
          none.get());
    /* The run in short: two reports in one line, and more reports than lines. */
    Brief b = {};
    b.seconds = 540;
    b.ms = 30000;
    b.busy[0] = 60 * b.ms, b.cores[0] = b.ms;
    b.kernel = 330 * b.ms, b.thread = 150 * b.ms, b.window_server = 80 * b.ms, b.top = 100 * b.ms;
    std::strcpy(b.name, "Activity Monitor");
    b.mhz[0] = 2700, b.looks[0] = 2;
    b.mhz[3] = 350, b.looks[3] = 1;
    b.chip_c = 50;
    b.pictures = 125, b.gpu_us = 437000, b.jobs = 2747;
    b.requests[0] = 120, b.wait_us[0] = 48000, b.longest_us = 35400;
    b.paged_in = 1300, b.free_mb = 118;
    b.draws[kDrawsGpu] = 800, b.draws[kDrawsCpu] = 20, b.draws[kDrawsSkipped] = 3, b.draws[kDeclined] = 1;
    Text one;
    write(b, one);
    check(!std::strcmp(one.get(), "540/30: 6 0 0 k33(15) w8 Activity Monitor 10; 1350 ? ? 350 50C; 125 pic, 1% 2747 0; r120*0.4 "
                                  "w0*0.0 max 35; 0.7 0.0 118; 800/20/3 1"),
          one.get());
    Brief c = b;
    merge(c, b);
    check(c.ms == 60000 && c.kernel / c.ms == 330 && c.pictures == 250 && c.free_mb == 118 && c.top / c.ms == 50, "merge");
    auto history = std::make_unique<History>();
    *history = {};
    uint64_t pictures = 0;
    for (uint32_t i = 1; i <= 1000; ++i) {
        b.seconds = i;
        b.pictures = i;
        history->add(b);
        pictures += i;
        uint64_t sum = 0, ms = 0;
        for (uint32_t k = 0; k < history->used; ++k)
            sum += history->lines[k].pictures, ms += history->lines[k].ms;
        check(history->used <= kHistory && sum == pictures && ms == i * 30000ull && history->lines[history->used - 1].seconds == i,
              "history");
    }
    check(history->used > kHistory / 2 && history->per_line == 32, "lines per report");
    /* All of it at the end: 16 KiB, of which the shutdown itself takes some. */
    check((kHistory + kKept) * 200u + sizeof(kLegend) < 12u * 1024u, "room");
    Text cut;
    for (int i = 0; i < 100; ++i)
        cut.word("0123456789");
    check(std::strlen(cut.get()) == kLineBytes - 1, "cut");
    return failures != 0;
}
