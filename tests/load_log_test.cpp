// SPDX-License-Identifier: MIT
/* Host test: shares of the cores by process and thread from their CPU time, and the lines of a report. */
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
    /* Whom a core met: each once, and no more than there is room for. */
    auto core = std::make_unique<Core>();
    *core = {};
    for (int i = 0; i < 1000; ++i)
        core->add(i % 2 ? 7 : 0, i % 2 ? 70 : 1);
    check(core->used == 2 && core->rows[0].pid == 0 && core->rows[0].thread == 1 && core->rows[1].pid == 7 &&
              core->rows[1].thread == 70,
          "met once");
    for (uint32_t i = 0; i < kRows * 2; ++i)
        core->add(5, i);
    check(core->used == kRows, "rows");

    /* CPU time: the first reading is the start, a smaller one is somebody new with the same number. */
    Account one_account = {};
    one_account.reading(5000);
    check(one_account.used == 0 && one_account.read, "the first reading");
    one_account.reading(5700);
    one_account.reading(5700);
    check(one_account.used == 700, "more");
    one_account.reading(40);
    check(one_account.used == 740 && one_account.last == 40, "a new one");
    check(share(300000000, 30000000) == 10 && share(30000000000, 30000000) == 1000 && share(5, 0) == 0 &&
              share(240000000000, 30000000) == 8000,
          "share");

    /* 30 s. A kernel thread was met in every round, since it wakes up with the asking thread, but used 0.24 s; WindowServer
     * worked for 15 s with two threads. What nobody has an account for is in 'others'. */
    constexpr uint64_t kMs = 1000000;
    auto accounts = std::make_unique<Accounts>();
    *accounts = {};
    const auto uses = [&](int32_t pid, uint64_t thread, const char *name, uint64_t ms) {
        Account *x = accounts->find(pid, thread);
        if (!x) return;
        std::strcpy(x->name, name);
        if (!x->read) x->reading(77 * kMs);
        x->reading(x->last + ms * kMs);
    };
    for (int i = 0; i < 1500; ++i)
        uses(0, 0x1b4, "", i < 240 ? 1 : 0);
    uses(0, 0, "", 1200);
    uses(0, 0x160, "", 500);
    uses(88, 0, "WindowServer", 15000);
    uses(88, 1, "", 12000);
    uses(88, 2, "", 2900);
    uses(500, 0, "Safari", 21000);
    uses(501, 0, "nothing", 0);
    for (int i = 0; i < 6; ++i)
        uses(600 + i, 0, "small", 300 + i);
    check(accounts->used == 14 && accounts->find(88, 2)->last == 2977 * kMs && accounts->used == 14,
          "accounts");
    Report shares = {};
    shares.cores = 2;
    shares.busy[0] = 1000, shares.busy[1] = 400;
    fill(shares, *accounts, 30000000);
    check(shares.kernel == 40 && shares.kernel_thread == 17,
          "the kernel by its CPU time, not by how often it was met");
    check(shares.window_server == 500 && shares.busiest_thread == 400 && shares.busy_threads == 1,
          "WindowServer");
    check(shares.tops == 5 && !std::strcmp(shares.top[0].name, "Safari") && shares.top[0].tenths == 700 &&
              !std::strcmp(shares.top[1].name, "WindowServer") && shares.top[2].tenths == 10 &&
              shares.top[4].tenths == 10,
          "the busiest");
    /* 1400 in all: 40, 700, 500 and three small ones with 0.914 s are named. */
    check(shares.others == 1400 - (1200 + 21000 + 15000 + 305 + 304 + 303 + 15) / 30, "others");
    shares = {};
    fill(shares, *accounts, 30000000);
    check(shares.others == 0, "ticks and CPU time do not match: never below 0");
    shares = {};
    auto nobody = std::make_unique<Accounts>();
    *nobody = {};
    shares.cores = 1, shares.busy[0] = 77;
    fill(shares, *nobody, 30000000);
    check(shares.tops == 0 && shares.kernel == 0 && shares.window_server == 0 && shares.others == 77,
          "nobody");

    /* The next period: who ended goes, but counted in its own; the same number is then somebody else. */
    accounts->find(500, 0)->ended = true;
    Account *again = accounts->find(500, 0);
    check(again && !again->read && accounts->used == 15, "the same number again");
    accounts->next();
    check(accounts->used == 14 && accounts->find(88, 0)->used == 0 &&
              accounts->find(88, 0)->last == 15077 * kMs,
          "next period");
    /* No room: idle ones go, the busy ones stay. */
    for (int32_t i = 1000; accounts->find(i, 0); ++i) {
    }
    check(accounts->used == kAccounts, "full");
    accounts->find(88, 0)->reading(16000 * kMs);
    accounts->next();
    check(accounts->used == 1 && accounts->rows[0].pid == 88 && accounts->rows[0].used == 0, "room again");
    check(busy_tenths(0, 0) == 0 && busy_tenths(3, 1) == 750 && busy_tenths(4000000000u, 0) == 1000, "ticks");

    /* Where threads run. Two small and two big cores. */
    check(kind_of(0, 95) == kKernel && kind_of(5, 47) == kFront && kind_of(5, 46) == kFront &&
              kind_of(5, 37) == kNormal && kind_of(5, 31) == kNormal && kind_of(5, 20) == kLow &&
              kind_of(5, 4) == kBackground,
          "kinds");
    Places p = {};
    const auto look = [&](Kind a, Kind b, Kind c, Kind d) {
        const uint8_t kinds[]{a, b, c, d};
        p.look(kinds, 4, 2);
    };
    look(kFront, kIdle, kIdle, kFront);         /* a big core was free */
    look(kFront, kNormal, kBackground, kFront); /* one did what can wait */
    look(kFront, kBackground, kFront, kNormal); /* nothing was better */
    look(kIdle, kFront, kUnknown, kFront); /* the asking thread was on the big one: not counted as free */
    look(kIdle, kIdle, kLow, kIdle);
    check(p.rounds == 5 && p.on[kFront][0] == 4 && p.on[kFront][1] == 4 && p.missed[1][0] == 1 &&
              p.missed[1][1] == 1 && p.missed[0][0] == 0 && p.missed[0][1] == 1 && p.on[kLow][1] == 1 &&
              p.on[kUnknown][1] == 1,
          "places");
    Text where;
    write(p, where);
    check(
        !std::strcmp(where.get(),
                     "front 160, small 50% (big idle 13%, at low work 13%); normal 40, small 50% (big idle "
                     "0%, at low work 50%); "
                     "low 20, small 0%; background 40, small 50%; kernel 0, small 0%; 5 looks, not CPU time"),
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
    check(!std::strcmp(
              one.get(),
              "540/30: 6 0 0 k33(15) w8 Activity Monitor 10; 1350 ? ? 350 50C; 125 pic, 1% 2747 0; r120*0.4 "
              "w0*0.0 max 35; 0.7 0.0 118; 800/20/3 1"),
          one.get());
    Brief c = b;
    merge(c, b);
    check(c.ms == 60000 && c.kernel / c.ms == 330 && c.pictures == 250 && c.free_mb == 118 &&
              c.top / c.ms == 50,
          "merge");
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
        check(history->used <= kHistory && sum == pictures && ms == i * 30000ull &&
                  history->lines[history->used - 1].seconds == i,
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
