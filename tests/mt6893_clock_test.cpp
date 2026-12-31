// SPDX-License-Identifier: MIT
/* Host test of the CPU clocks: the decisions, then the real mt6893_clock.cpp against a model of the clock firmware.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/mt6893_clock_start.cpp. */
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>

#include "vma2_kpi.hpp"

static int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace model {
std::map<uint64_t, uint32_t> g_regs;
std::function<void(uint64_t, uint32_t)> g_write;
std::function<void()> g_read; /* right before each 32-bit read */
void write(uint64_t pa, uint32_t v) {
    g_regs[pa] = v;
    if (g_write) g_write(pa, v);
}
void note(uint64_t pa, uint64_t v);
} // namespace model

namespace malum {
struct FakeMmio {
    uint64_t base = 0u;
    bool map(uint64_t pa, size_t) {
        base = pa;
        return true;
    }
    uint32_t rd32(uint32_t off) const {
        if (model::g_read) model::g_read();
        return model::g_regs[base + off];
    }
    uint64_t rd64(uint32_t off) const { return rd32(off) | static_cast<uint64_t>(rd32(off + 4u)) << 32; }
    void wr32(uint32_t off, uint32_t v) const { model::write(base + off, v); }
    void wr64(uint32_t off, uint64_t v) const { model::note(base + off, v); }
};
} // namespace malum
#define MALUM_HOST_TEST 1
#define MmioRegion FakeMmio
#include "../drivers/experimental/mt6893/mt6893_clock.cpp"
void malum::mt6893_backlight::panicked() noexcept {}
/* Linux has started the firmware. Without Linux: mt6893_clock_start_test.cpp. */
namespace malum::mt6893_clock_start {
Outcome outcome() noexcept {
    return Outcome::NotOurs;
}
const char *why() noexcept {
    return nullptr;
}
uint32_t most_steps() noexcept {
    return 0u;
}
void print_shared_supply() noexcept {}
const char *wrong_supplies(bool) noexcept {
    CHECK(!"Linux's table is the limit");
    return nullptr;
}
} // namespace malum::mt6893_clock_start
#include "mt6893_load.hpp"

using namespace malum;
namespace clk = malum::mt6893_clock;
namespace safety = malum::mt6893_safety;

namespace model {
constexpr uint64_t kSram = 0x11BC00u;
uint64_t g_now_us;
std::string g_log, g_args;
safety::Reading g_reading;
bool g_up;
const safety::ClockDriver *g_driver;
uint32_t g_panics;
void (*g_thread)(void *);
std::function<void()> g_in_reading; /* while the thread looks at the temperatures */
std::function<bool()> g_every;      /* at each sleep: false ends the thread */
std::jmp_buf g_out;

constexpr uint32_t kMhz[3][16] = {
    /* what the real table has, the voltages made up */
    {2000, 1916, 1812, 1708, 1583, 1479, 1350, 1250, 1125, 1000, 925, 850, 750, 675, 600, 500},
    {2600, 2507, 2354, 2200, 2075, 1985, 1740, 1632, 1530, 1433, 1335, 1187, 1038, 836, 639, 437},
    {2600, 2529, 2412, 2294, 2176, 1985, 1938, 1812, 1632, 1520, 1440, 1370, 1132, 915, 741, 659}};

void put64(uint64_t pa, uint64_t v) {
    g_regs[pa] = static_cast<uint32_t>(v);
    g_regs[pa + 4u] = static_cast<uint32_t>(v >> 32);
}
/* The only things that the driver may write to the loader's pages. */
void note(uint64_t pa, uint64_t v) {
    if (pa == CR_PA + CR_ROWS) CHECK(cr_like(g_regs[CR_PA + CR_MAGIC] | static_cast<uint64_t>(g_regs[CR_PA + CR_MAGIC + 4u]) << 32,
                                             CR_MAGIC_VALUE)); /* not into a page that is something else */
    else CHECK(pa == CORES_PA + 8u * CH_ROWS);
    put64(pa, v);
}
uint64_t noted() {
    return g_regs[CORES_PA + 8u * CH_ROWS] | static_cast<uint64_t>(g_regs[CORES_PA + 8u * CH_ROWS + 4u])
                                                 << 32;
}
uint64_t kept() { /* what is still there after the first stage */
    return g_regs[CR_PA + CR_ROWS] | static_cast<uint64_t>(g_regs[CR_PA + CR_ROWS + 4u]) << 32;
}
safety::Reading cool() {
    safety::Reading r = {};
    r.protects = r.soc_ok = r.board_ok = r.exact = r.battery_ok = true;
    r.soc_mc = 45000;
    r.board_mc = 33000;
    r.min_mc = 40000;
    r.mv = 4000;
    r.ma = -800;
    return r;
}
void reset(uint32_t mask = 0xFFu) {
    g_regs.clear();
    g_log.clear();
    g_args = " malum_cpu=1 ";
    g_reading = cool();
    g_now_us = 1000000u;
    g_up = false;
    g_driver = nullptr;
    g_thread = nullptr;
    g_every = nullptr;
    g_in_reading = nullptr;
    g_read = nullptr;
    clk::g = {};
    put64(CR_PA + CR_MAGIC, CR_MAGIC_VALUE);
    put64(CORES_PA + 8u * CH_MAGIC, CORES_MAGIC);
    put64(CORES_PA + 8u * CH_MASK, mask);
    put64(CORES_PA + 8u * CH_CSRAM_PA, kSram);
    put64(CORES_PA + 8u * CH_CLUSTERS, mask > 0xFu ? 6u : 0u); /* started by a small core */
    for (uint32_t i = 0; i < 5; ++i)
        g_regs[kSram + clk::kGuardAt[i]] = clk::kGuard[i];
    const uint32_t start[3] = {6u, 10u, 11u};
    for (uint32_t c = 0; c < 3; ++c) {
        for (uint32_t r = 0; r < 16; ++r)
            g_regs[kSram + CLOCK_TABLE(c) + 4u * r] = (168u - 4u * r) << 16 | kMhz[c][r];
        g_regs[kSram + CLOCK_WANTED(c)] = g_regs[kSram + CLOCK_NOW(c)] = start[c];
    }
    /* The firmware does what it is asked at once. Any other write is a fault. */
    g_write = [](uint64_t pa, uint32_t v) {
        for (uint32_t c = 0; c < 3; ++c)
            if (pa == kSram + CLOCK_WANTED(c)) {
                CHECK(v < 16u);
                g_regs[kSram + CLOCK_NOW(c)] = v;
                return;
            }
        CHECK(!"a write to something that is no request");
    };
}
uint32_t wanted(uint32_t c) {
    return g_regs[kSram + CLOCK_WANTED(c)];
}
bool are(uint32_t a, uint32_t b, uint32_t c) {
    return wanted(0) == a && wanted(1) == b && wanted(2) == c;
}
void run_thread(std::function<bool()> every) {
    g_every = std::move(every);
    CHECK(g_thread != nullptr);
    if (!g_thread) return;
    if (setjmp(g_out) == 0) g_thread(nullptr);
}
} // namespace model

namespace malum {
namespace mt6893_safety {
Reading last_reading() noexcept {
    if (const auto meanwhile = model::g_in_reading) meanwhile();
    Reading r = model::g_reading;
    r.now_ms = static_cast<uint32_t>(model::g_now_us / 1000u);
    if (r.at_ms == 0u) r.at_ms = r.now_ms - r.now_ms % 100u; /* 0: a watcher that is on time */
    r.fast = model::g_up && r.protects;
    r.duty = r.fast ? 255u : 77u;
    return r;
}
void clocks_up(bool up) noexcept {
    model::g_up = up;
}
void panicked() noexcept {
    ++model::g_panics;
}
void set_clock_driver(const ClockDriver *driver) noexcept {
    model::g_driver = driver;
}
} // namespace mt6893_safety
} // namespace malum

using namespace model;

extern "C" {
void malum_darwin_iolog_tramp(const char *format, const uint64_t *args, size_t count) {
    uint64_t v[16] = {};
    char line[512];
    for (size_t i = 0; i < count && i < 16u; ++i)
        v[i] = args[i];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
    std::snprintf(line, sizeof(line), format, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9]);
#pragma clang diagnostic pop
    g_log += line;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = g_now_us;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
}
void kpi_IOSleep(unsigned ms) {
    g_now_us += ms * 1000u;
    if (g_every && !g_every()) std::longjmp(g_out, 1);
}
void *kpi_IOCreateThread(IOThreadFunc fn, void *) {
    g_thread = fn;
    return &g_thread;
}
int kpi_PE_parse_boot_argn(const char *name, void *value, int size) {
    const auto at = model::g_args.find(" " + std::string(name) + "=");
    if (at == std::string::npos) return 0;
    const int v = std::stoi(model::g_args.substr(at + std::strlen(name) + 2u));
    std::memcpy(value, &v, static_cast<size_t>(size));
    return 1;
}
}

static void governor() {
    const uint32_t start[3] = {6u, 10u, 11u}, top[3] = {0u, 0u, 0u};
    safety::Reading r = cool();
    r.fast = true;
    clk::Governor gov;
    gov.begin(start, top, 0u);
    const auto step = [&](uint32_t ms, uint32_t allowed = 7u) {
        r.now_ms += ms;
        r.at_ms = r.now_ms;
        return gov.step(r, allowed);
    };
    /* One row at a time, two seconds apart, and never above the top. */
    CHECK(step(1900u) == clk::Why::Hold && gov.row(1) == 10u);
    CHECK(step(100u) == clk::Why::Up && gov.row(0) == 5u && gov.row(1) == 9u && gov.row(2) == 10u);
    CHECK(step(1999u) == clk::Why::Hold);
    for (int i = 0; i < 400; ++i)
        step(100u);
    CHECK(gov.at_top(7u) && gov.row(0) == 0u && gov.row(1) == 0u && gov.row(2) == 0u);
    /* Between the limits nothing moves. */
    r.soc_mc = clk::kUpBelowMc;
    for (int i = 0; i < 50; ++i)
        CHECK(step(100u) == clk::Why::Hold);
    /* Down one row at each new reading, not at each look. */
    r.soc_mc = clk::kDownMc;
    CHECK(step(100u) == clk::Why::Warm && gov.row(0) == 0u && gov.row(1) == 0u && gov.row(2) == 1u);
    CHECK(gov.step(r, 7u) == clk::Why::Warm && gov.row(2) == 1u);
    CHECK(step(100u) == clk::Why::Warm && gov.row(0) == 0u && gov.row(1) == 1u && gov.row(2) == 2u);
    for (int i = 0; i < 8; ++i)
        step(100u);
    CHECK(gov.row(0) == 5u && gov.row(1) == 9u && gov.row(2) == 10u);
    step(100u); /* the 11th reading */
    CHECK(gov.row(0) == 6u && gov.row(1) == 10u && gov.row(2) == 11u);
    CHECK(step(100u) == clk::Why::Warm && gov.row(0) == 6u && gov.row(1) == 10u && gov.row(2) == 11u);
    /* A jump: no steps in between. */
    r.soc_mc = 50000;
    for (int i = 0; i < 400; ++i)
        step(100u);
    CHECK(gov.at_top(7u));
    r.soc_mc = clk::kStartRowsMc;
    CHECK(step(100u) == clk::Why::Hot && gov.row(0) == 6u && gov.row(1) == 10u && gov.row(2) == 11u);
    r.soc_mc = clk::kSlowestMc;
    CHECK(step(100u) == clk::Why::VeryHot && gov.row(0) == 15u && gov.row(1) == 15u && gov.row(2) == 15u);
    r.soc_mc = clk::kStartRowsMc; /* cooler, but not cool: stays there */
    CHECK(step(100u) == clk::Why::Hot && gov.row(1) == 15u);
    r.soc_mc = clk::kDownMc;
    CHECK(step(100u) == clk::Why::Warm && gov.row(1) == 15u);
    r.soc_mc = clk::kDownMc - 1;
    CHECK(step(100u) == clk::Why::Hold && gov.row(1) == 10u);

    /* Everything that forbids fast clocks, from the top. */
    const auto forbids = [&](clk::Why why, auto change) {
        r = cool();
        r.fast = true;
        r.now_ms = 1000u;
        gov = {};
        gov.begin(start, top, 0u);
        for (int i = 0; i < 400; ++i)
            step(100u);
        CHECK(gov.at_top(7u));
        r.now_ms += 100u;
        r.at_ms = r.now_ms;
        change(r);
        CHECK(gov.step(r, 7u) == why);
        CHECK(gov.row(0) == 6u && gov.row(1) == 10u && gov.row(2) == 11u);
    };
    forbids(clk::Why::Blind, [](auto &x) { x.at_ms -= clk::kOldMs + 1u; });
    forbids(clk::Why::Blind, [](auto &x) { x.soc_ok = false; });
    forbids(clk::Why::Blind, [](auto &x) { x.board_ok = false; });
    forbids(clk::Why::Blind, [](auto &x) { x.exact = false; });
    forbids(clk::Why::Blind, [](auto &x) { x.protects = false; });
    forbids(clk::Why::Blind, [](auto &x) { x.stopping = true; });
    forbids(clk::Why::Blind, [](auto &x) { x.fast = false; });
    forbids(clk::Why::Blind, [](auto &x) { x.battery_ok = false; });
    forbids(clk::Why::Cold, [](auto &x) { x.min_mc = clk::kColdMc; });
    forbids(clk::Why::Cold, [](auto &x) { x.min_mc = safety::kNoReading; });
    forbids(clk::Why::Battery, [](auto &x) { x.mv = clk::kStartRowsMv - 1; });
    forbids(clk::Why::Current, [](auto &x) { x.ma = -clk::kStartRowsMa - 1; });
    /* A little too much current: one row a second, and up again only two seconds after it is over. */
    r = cool();
    r.fast = true;
    r.now_ms = 1000u;
    gov = {};
    gov.begin(start, top, 0u);
    for (int i = 0; i < 400; ++i)
        step(100u);
    r.ma = -clk::kDownMa - 1;
    CHECK(step(100u) == clk::Why::Current && gov.row(0) == 1u && gov.row(1) == 1u && gov.row(2) == 1u);
    CHECK(step(900u) == clk::Why::Current && gov.row(1) == 1u);
    CHECK(step(100u) == clk::Why::Current && gov.row(1) == 2u);
    r.ma = -clk::kDownMa;
    CHECK(step(1900u) == clk::Why::Hold && gov.row(1) == 2u);
    CHECK(step(100u) == clk::Why::Up && gov.row(1) == 1u);
    /* A weak battery only stops the way up. */
    r = cool();
    r.fast = true;
    r.mv = clk::kUpMv - 1;
    gov = {};
    gov.begin(start, top, 0u);
    for (int i = 0; i < 50; ++i)
        CHECK(step(100u) == clk::Why::Hold);
    /* One cluster only, then none. */
    r.mv = 4000;
    for (int i = 0; i < 400; ++i)
        step(100u, 2u);
    CHECK(gov.row(0) == 6u && gov.row(1) == 0u && gov.row(2) == 11u && gov.at_top(2u) && !gov.at_top(7u));
    CHECK(step(100u, 0u) == clk::Why::NotAllowed && gov.row(1) == 10u && !gov.at_top(0u));
}

/* All cores busy: heat takes back what the way up gave, wherever the load began. After n rows down from the top the rows are
 * those that the way up had 11 - n steps after the start rows. */
static void same_rows_from_both_sides() {
    const uint32_t start[3] = {6u, 10u, 11u}, top[3] = {0u, 0u, 0u};
    for (uint32_t steps = 0u; steps <= 11u; ++steps) {
        clk::Governor below, above;
        below.begin(start, top, 0u);
        above.begin(start, top, 0u);
        safety::Reading r = cool();
        r.fast = true;
        const auto step = [&r](clk::Governor &gov, int32_t mc) {
            r.now_ms += clk::kUpEveryMs;
            r.at_ms = r.now_ms;
            r.soc_mc = mc;
            return gov.step(r, 7u);
        };
        for (uint32_t i = 0u; i < steps; ++i)
            CHECK(step(below, 60000) == clk::Why::Up);
        for (uint32_t i = 0u; i < 11u; ++i)
            step(above, 60000);
        CHECK(above.at_top(7u));
        for (uint32_t i = steps; i < 11u; ++i)
            CHECK(step(above, clk::kDownMc) == clk::Why::Warm);
        for (uint32_t c = 0u; c < 3u; ++c)
            CHECK(above.row(c) == below.row(c));
    }
}

static void tables() {
    reset();
    clk::start();
    CHECK(g_thread && g_driver && g_log.find("start at 1350 1335 1370 MHz") != std::string::npos);
    const auto refused = [](auto spoil) {
        reset();
        spoil();
        clk::start();
        CHECK(!g_thread && !g_driver && are(6u, 10u, 11u) &&
              g_log.find("stay as they are") != std::string::npos);
        clk::to_start_rows(); /* harmless without a driver */
        CHECK(clk::check(g_now_us + 10000000u) && !clk::state().runs && are(6u, 10u, 11u));
    };
    refused([] { g_regs[kSram + 0x2A0u] = 0u; });
    refused([] { g_regs[kSram + CLOCK_TABLE(1u)] += 100u; }); /* 2700 MHz */
    refused(
        [] { g_regs[kSram + CLOCK_TABLE(2u) + 8u] = g_regs[kSram + CLOCK_TABLE(2u)]; }); /* does not fall */
    refused([] { g_regs[kSram + CLOCK_TABLE(0u)] = 177u << 16 | 2000u; });               /* above 1.1 V */
    refused([] { g_regs[kSram + CLOCK_POWER(1u)] = CLOCK_ON; });
    refused([] { put64(CORES_PA, 0u); });
    refused([] { /* fast, and out of reach */
                 put64(CORES_PA + 8u * CH_CLUSTERS, 2u);
                 g_regs[kSram + CLOCK_NOW(2u)] = 8u;
    });
    refused([] { put64(CORES_PA + 8u * CH_CSRAM_PA, 0u); });
    /* Off without the argument. */
    reset();
    g_args = " ";
    clk::start();
    CHECK(!g_thread && !g_driver && g_log.empty());
}

static uint32_t ms_since(uint64_t from) {
    return static_cast<uint32_t>((g_now_us - from) / 1000u);
}

static void driver() {
    /* Up to the top within 11 steps, then a chip that gets hot. */
    reset();
    clk::start();
    const uint64_t from = g_now_us;
    run_thread([&] {
        CHECK(g_driver->check(g_now_us));
        if (ms_since(from) == 25000u)
            CHECK(are(0u, 0u, 0u) && clk::state().at_top && clk::state().mhz[1] == 2600u);
        if (ms_since(from) >= 25000u) g_reading.soc_mc = 95000;
        return ms_since(from) < 25200u;
    });
    CHECK(are(15u, 15u, 15u));

    /* A limit, and only four cores. */
    reset(0xFu);
    g_args = " malum_cpu=1 malum_cpu_mhz=1600 ";
    clk::start();
    run_thread([&] { return g_now_us < 40000000u; });
    CHECK(are(4u, 10u, 11u));

    /* Eight cores, but the loader was given no clocks: it has not told the firmware that the big ones run. */
    reset();
    put64(CORES_PA + 8u * CH_CLUSTERS, 0u);
    clk::start();
    run_thread([&] { return g_now_us < 40000000u; });
    CHECK(are(0u, 10u, 11u) && g_log.find("not announced") != std::string::npos);

    /* Rows that Linux left are not kept if they are fast. */
    reset();
    g_regs[kSram + CLOCK_WANTED(2u)] = g_regs[kSram + CLOCK_NOW(2u)] = 2u;
    clk::start();
    run_thread([&] { return false; });
    CHECK(clk::g.start[2] == 11u);

    /* A frozen reading: down as soon as it is too old. */
    reset();
    clk::start();
    run_thread([&] {
        if (g_now_us == 10000000u) {
            CHECK(!are(6u, 10u, 11u));
            g_reading.at_ms = 10000u;
        }
        return g_now_us < 10400000u;
    });
    CHECK(are(6u, 10u, 11u));

    /* Everything that ends it for good. */
    const auto gives_up = [&](const char *why, auto spoil) {
        reset();
        clk::start();
        run_thread([&] {
            if (g_now_us == 10000000u) spoil();
            return g_now_us < 60000000u;
        });
        CHECK(g_log.find(why) != std::string::npos && !clk::state().runs && g_up == clk::still_fast());
        for (uint32_t c = 0; c < 3; ++c)
            CHECK(clk::g.asked[c] == clk::g.start[c]);
    };
    gives_up("a guard word has changed", [] { g_regs[kSram] = 0u; });
    gives_up("the table has changed", [] {
        for (uint32_t r = 0; r < 16; ++r)
            g_regs[kSram + CLOCK_TABLE(1u) + 4u * r] += 3u << 16;
    });
    gives_up("somebody else asks", [] { g_regs[kSram + CLOCK_WANTED(1u)] = 3u; });
    gives_up("does not follow", [] { g_write = nullptr; });

    /* A firmware that goes deaf at the top, then a hot chip: noticed although every step says "start rows", and the
     * fast readings and the fan stay for as long as a core is still fast. */
    reset();
    clk::start();
    run_thread([&] {
        if (g_now_us == 40000000u) {
            CHECK(are(0u, 0u, 0u));
            g_write = nullptr;
            g_reading.soc_mc = 87000;
        }
        if (g_now_us == 41000000u) CHECK(g_log.find("does not follow") != std::string::npos && g_up);
        if (g_now_us >= 50000000u) {
            CHECK(g_up || g_regs[kSram + CLOCK_NOW(1u)] == 10u);
            for (uint32_t c = 0; c < 3; ++c)
                g_regs[kSram + CLOCK_NOW(c)] = wanted(c);
        }
        return g_now_us < 51000000u;
    });
    CHECK(!g_up && !clk::state().runs);
    /* The same with a dead thread. */
    reset();
    clk::start();
    run_thread([&] { return g_now_us < 40000000u; });
    g_write = nullptr;
    CHECK(g_driver->check(g_now_us + 600000u) && are(6u, 10u, 11u)); /* asked for, but not there */
    CHECK(g_driver->still_fast());
    for (uint32_t c = 0; c < 3; ++c)
        g_regs[kSram + CLOCK_NOW(c)] = wanted(c);
    CHECK(!g_driver->still_fast());
    CHECK(!g_driver->check(g_now_us + 700000u));

    /* The clocks' thread stops: the other one takes them back, and says it once. */
    reset();
    clk::start();
    run_thread([&] { return g_now_us < 10000000u; });
    CHECK(!are(6u, 10u, 11u));
    CHECK(g_driver->check(g_now_us + 400000u) && !are(6u, 10u, 11u));
    CHECK(!g_driver->check(g_now_us + 600000u) && are(6u, 10u, 11u));
    const size_t length = g_log.size();
    CHECK(!g_driver->check(g_now_us + 700000u) && g_log.size() == length);

    /* From the slowest rows, taking the clocks back must not make them faster. */
    reset();
    clk::start();
    run_thread([&] {
        if (g_now_us >= 10000000u) g_reading.soc_mc = 95000;
        return g_now_us < 11000000u;
    });
    clk::to_start_rows();
    CHECK(are(15u, 15u, 15u));

    /* It gave up, and then the chip gets hot. */
    reset();
    clk::start();
    run_thread([&] {
        if (g_now_us == 10000000u) clk::to_start_rows();
        if (g_now_us == 12000000u) CHECK(are(6u, 10u, 11u));
        if (g_now_us >= 12000000u) g_reading.soc_mc = g_now_us < 14000000u ? 95000 : 60000;
        if (g_now_us == 13900000u) CHECK(are(15u, 15u, 15u));
        return g_now_us < 16000000u;
    });
    CHECK(are(6u, 10u, 11u) && noted() == CORE_ROWS(6u, 10u, 11u, 1u) && kept() == noted());

    /* to_start_rows() from another thread right before or after each of the 27 writes on the way up. */
    for (int at = 1; at <= 27; ++at)
        for (const bool before : {true, false}) {
            reset();
            clk::start();
            int writes = 0;
            bool inside = false;
            const auto firmware = g_write;
            g_write = [&](uint64_t pa, uint32_t v) {
                const bool now = !inside && ++writes == at;
                inside = inside || now;
                if (now && before) clk::to_start_rows();
                g_regs[pa] = v;
                firmware(pa, v);
                if (now && !before) clk::to_start_rows();
                if (now) inside = false;
            };
            run_thread([&] { return g_now_us < 60000000u; });
            CHECK(writes >= at && are(6u, 10u, 11u));
        }

    /* The clocks are taken back while the thread is between its look at the temperatures and its writes: after that it
     * must not ask for a fast row even once. In a panic its core may be stopped right there. */
    for (const char *mode : {" malum_cpu=1 ", " malum_cpu=2 "}) {
        reset();
        g_args = mode;
        clk::start();
        run_thread([&] { return g_now_us < 40000000u; });
        CHECK(clk::state().at_top);
        g_in_reading = [] {
            g_in_reading = nullptr;
            malum_mt6893_panicked();
            g_write = [](uint64_t, uint32_t) { CHECK(!"a request after the clocks were taken back"); };
        };
        run_thread([&] { return false; });
        CHECK(noted() == CORE_ROWS(clk::g.start[0], clk::g.start[1], clk::g.start[2], 1u));
    }

    /* A restart takes them back right before any of the reads of one look, long after the last change, and the firmware needs
     * its time to follow. That is no fault of the firmware's. */
    uint32_t reads = 0u;
    for (uint32_t at = 0u; at <= reads; ++at) { /* 0: only counts them */
        reset();
        clk::start();
        run_thread([&] { return g_now_us < 40000000u; });
        CHECK(are(0u, 0u, 0u) && clk::state().at_top);
        uint32_t n = 0u;
        g_read = [&] {
            if (++n != at) return;
            g_read = nullptr;
            g_write = nullptr; /* asked for, and not there yet */
            clk::to_start_rows();
        };
        run_thread([] { return false; });
        g_read = nullptr;
        if (at == 0u) reads = n;
        CHECK(g_log.find("GIVES UP") == std::string::npos);
        CHECK(at == 0u || (are(6u, 10u, 11u) && !clk::state().runs));
    }
    CHECK(reads >= 14u); /* five guard words, and three for each cluster */

    /* Without a firmware: the same decisions, no write. */
    reset();
    g_args = " malum_cpu=2 ";
    g_write = [](uint64_t, uint32_t) { CHECK(!"a write in the simulation"); };
    clk::start();
    run_thread([&] { return g_now_us < 40000000u; });
    CHECK(clk::state().at_top && clk::state().mhz[0] == 2000u && clk::state().mhz[2] == 2600u);

    /* A panic, from the top. */
    reset();
    clk::start();
    run_thread([&] { return g_now_us < 40000000u; });
    CHECK(are(0u, 0u, 0u) && noted() == CORE_ROWS(0u, 0u, 0u, 0u));
    CHECK(!g_driver->given_up());
    const uint32_t panics = g_panics;
    malum_mt6893_panicked();
    CHECK(g_panics == panics + 1u && g_driver->given_up());
    CHECK(are(6u, 10u, 11u) && noted() == CORE_ROWS(6u, 10u, 11u, 1u) && kept() == noted());
}

static void load() {
    namespace l = malum::mt6893_load;
    CHECK(l::khz(32768u, 164u, 13000000u) == 2597463u && l::khz(1u, 0u, 13000000u) == 0u);
    CHECK(l::same_clock(1348000u, 1350u) && l::same_clock(2597000u, 2600u));
    CHECK(!l::same_clock(2507000u, 2600u) && !l::same_clock(1985000u, 1938u + 120u));
#if defined(__aarch64__)
    uint64_t a[sizeof(l::Vectors) / 8u], b[sizeof(l::Vectors) / 8u];
    l::vectors_begin(a);
    l::vectors_begin(b);
    l::vectors_run(a, 6000u);
    l::vectors_run(b, 6000u);
    CHECK(l::vectors_sum(a) == l::vectors_sum(b));
    for (uint32_t i = 0; i < 32u; ++i) { /* still numbers, and near 1 */
        double x;
        std::memcpy(&x, &a[i], sizeof(x));
        CHECK(x > -4.0 && x < 4.0);
    }
    for (uint32_t word = 0; word < 40u; ++word) { /* one wrong bit anywhere in the input changes the result */
        l::vectors_begin(b);
        b[word] ^= 1u << 12u;
        l::vectors_run(b, 6000u);
        CHECK(l::vectors_sum(a) != l::vectors_sum(b));
    }
#endif
}

int main() {
    load();
    governor();
    same_rows_from_both_sides();
    tables();
    driver();
    if (g_failures == 0) std::puts("ok");
    return g_failures != 0;
}
