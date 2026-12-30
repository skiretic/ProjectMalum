// SPDX-License-Identifier: MIT
/* Host test of what rests while the Retroid Pocket 4 Pro's screen is off: the rules, and mt6893_screen_off.cpp itself in a world with a time
 * that is made up here. Whatever happens in which order: once the screen is on, or somebody wants it, nothing rests. */
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <utility>

#include "mt6893_screen_off.cpp"

using namespace malum;
using namespace malum::mt6893_screen_off;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

static jmp_buf g_out; /* the thread never ends by itself, and is noexcept */
static struct World {
    uint64_t us = 5000000u, end = 0u;
    uint32_t screen_off = 0u, load = 0u;
    double cores = 0.0; /* that work */
    double ticks = 0.0;
    uint32_t clusters = 7u;
    bool frames_rest = false;
    uint32_t gpu_calls = 0u; /* to look at g_resting */
    int32_t uah = 0;
    std::function<void()> tick;     /* each time that the thread sleeps */
    std::function<void()> in_allow; /* in the middle of the thread's own work */
    IOThreadFunc thread = nullptr;
    std::string log;
} w;

static void pass(uint64_t us) {
    w.us += us;
    w.ticks += w.cores * static_cast<double>(us) / 10000.0;
}

extern "C" {
int kpi_PE_parse_boot_argn(const char *name, void *to, int) {
    const uint32_t v = !std::strcmp(name, "malum_screen_off") ? w.screen_off
                       : !std::strcmp(name, "malum_load")     ? w.load
                                                              : 0u;
    if (v) std::memcpy(to, &v, 4);
    return v != 0u;
}
void *kpi_IOCreateThread(IOThreadFunc f, void *) {
    w.thread = f;
    return &w;
}
void kpi_IOSleep(unsigned) {}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = w.us * 1000u;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns;
}
IOSimpleLock *kpi_IOSimpleLockAlloc(void) {
    return reinterpret_cast<IOSimpleLock *>(&w);
}
void kpi_IOSimpleLockLock(IOSimpleLock *) {}
void kpi_IOSimpleLockUnlock(IOSimpleLock *) {}
bool kpi_ml_set_interrupts_enabled(bool) {
    return true;
}
static uint64_t g_until;
int kpi_assert_wait_deadline(void *, uint32_t, uint64_t t) {
    g_until = t / 1000u;
    return kThreadWaiting;
}
int kpi_thread_block(void (*)(void *, int)) {
    /* in steps of 0.1 s; a signal ends the sleep */
    const uint32_t ticket = g_wake.ticket();
    while (w.us < g_until && g_wake.ticket() == ticket) {
        pass(100000u);
        if (w.us >= w.end) longjmp(g_out, 1);
        if (w.tick) w.tick();
    }
    return 0;
}
int kpi_thread_wakeup_prim(void *, bool, int) {
    return 0;
}
void *kpi_cpu_to_processor(int cpu) {
    return cpu < 8 ? &w : nullptr;
}
int kpi_processor_info(void *, int, void *, int *info, uint32_t *) {
    info[0] = static_cast<int>(w.ticks / 8.0); /* the same on each */
    return 0;
}
void malum_darwin_iolog_tramp(const char *text, const uint64_t *, size_t) {
    w.log += text;
}
}

namespace malum::mt6893_safety {
Reading last_reading() noexcept {
    Reading r{};
    r.charge_uah = w.uah;
    return r;
}
} // namespace malum::mt6893_safety
namespace malum::mt6893_clock {
void allow(uint32_t clusters) noexcept {
    w.clusters = clusters;
    if (clusters == 0u && w.in_allow) std::exchange(w.in_allow, nullptr)();
}
} // namespace malum::mt6893_clock
namespace malum::mt6893_gpu {
void clock_wake() noexcept {
    ++w.gpu_calls;
}
} // namespace malum::mt6893_gpu
namespace malum::mt6893_display {
bool is_on() noexcept {
    return true;
}
void rest(bool allowed) noexcept {
    w.frames_rest = allowed;
}
} // namespace malum::mt6893_display

static void begin(uint32_t parts, uint32_t load = 0u) {
    w = World{};
    w.screen_off = parts;
    w.load = load;
    g_resting = g_parts = g_hurries = 0u;
    g_screen_on = 1u;
    start();
}
static void run(double seconds) {
    w.end = w.us + static_cast<uint64_t>(seconds * 1e6);
    if (setjmp(g_out) == 0) w.thread(nullptr);
}
static bool all_awake() {
    return g_resting == 0u && w.clusters == 7u && !w.frames_rest;
}
/* Calls `f` once, `s` seconds after now. */
static void at(double s, std::function<void()> f) {
    const uint64_t when = w.us + static_cast<uint64_t>(s * 1e6);
    auto before = w.tick;
    w.tick = [=, done = false]() mutable {
        if (before) before();
        if (!done && w.us >= when) done = true, f();
    };
}

static void test_policy() {
    Policy p;
    for (uint32_t t = 0u; t < 100000u; t += 1000u)
        CHECK(!p.step(t, true, 0u).resting);
    CHECK(!p.step(100000u, false, 0u).resting);
    CHECK(!p.step(109999u, false, 0u).resting);
    CHECK(p.step(110000u, false, 0u).resting);
    CHECK(p.step(111000u, false, 0u).slow);
    for (uint32_t i = 1u; i <= kWorkLooks; ++i) /* a busy moment is no work */
        CHECK(p.step(111000u + 1000u * i, false, 5000u).slow == (i < kWorkLooks));
    for (uint32_t i = 1u; i <= kNoWorkLooks; ++i)
        CHECK(p.step(120000u + 1000u * i, false, 100u).slow == (i == kNoWorkLooks));
    for (uint32_t i = 0u; i < 50u; ++i) /* between the two marks nothing changes */
        CHECK(p.step(140000u + 1000u * i, false, 600u).slow);
    p.hurry(200000u);
    CHECK(!p.step(200000u, false, 0u).resting);
    CHECK(!p.step(209000u, false, 0u).resting);
    CHECK(p.step(210000u, false, 0u).resting);
    CHECK(!p.step(210001u, true, 0u).resting);
    CHECK(!p.step(210002u, false, 0u).resting); /* and from the start again */
    Policy wrap;                                /* the milliseconds run over after 49 days */
    CHECK(!wrap.step(~0u - 5000u, false, 0u).resting);
    CHECK(wrap.step(5000u, false, 0u).resting);

    CHECK(busy_thousandths(100u, 1000u) == 1000u); /* one core for a second */
    CHECK(busy_thousandths(800u, 1000u) == 8000u);
    CHECK(busy_thousandths(5u, 0u) == 0u);
    CHECK(mean_ma(-400000, 3600000u) == -400);
    CHECK(mean_ma(-10, 0u) == 0);
}

static void test_thread() {
    begin(0u);
    CHECK(w.thread == nullptr); /* off without the argument */
    screen(false);
    hurry();
    CHECK(all_awake());

    begin(kParts);
    at(1.0, [] { screen(false); });
    at(9.0, [] { CHECK(all_awake()); });
    at(13.0, [] { CHECK(g_resting == kParts && w.clusters == 0u && w.frames_rest); });
    at(20.0, [] {
        const uint32_t calls = w.gpu_calls;
        screen(true);
        CHECK(all_awake()); /* at once, before the thread runs */
        CHECK(w.gpu_calls == calls + 1u);
    });
    run(60.0);
    CHECK(all_awake());
    CHECK(w.log.find("the screen is off") != std::string::npos);

    begin(kParts); /* the power key, and macOS does nothing */
    at(1.0, [] { screen(false); });
    at(20.0, [] {
        CHECK(!all_awake());
        hurry();
        CHECK(all_awake());
    });
    at(28.0, [] { CHECK(all_awake()); });
    at(33.0, [] { CHECK(g_resting == kParts); });
    run(40.0);

    begin(kParts); /* work in the dark */
    at(1.0, [] { screen(false); });
    at(20.0, [] { w.cores = 2.5; });
    at(27.0, [] { CHECK(w.clusters == 7u && g_resting == (kParts & ~kClocks) && w.frames_rest); });
    at(40.0, [] { w.cores = 0.1; });
    at(45.0, [] { CHECK(w.clusters == 7u); });
    at(55.0, [] { CHECK(w.clusters == 0u); });
    run(60.0);

    begin(kMeasure);
    at(1.0, [] { screen(false); });
    at(30.0, [] { CHECK(all_awake()); });
    at(31.0, [] { screen(true); });
    run(40.0);
    CHECK(w.log.find("mA on average") != std::string::npos);

    begin(kParts, 900u); /* the load test owns the clocks */
    at(1.0, [] { screen(false); });
    at(30.0, [] { CHECK(w.clusters == 7u && g_resting == (kPolling | kFrames | kGpu)); });
    run(40.0);

    /* the screen comes on, or the key is pressed, while the thread is putting things to rest */
    for (const auto &event :
         {std::function<void()>([] { screen(true); }), std::function<void()>([] { hurry(); })}) {
        begin(kParts);
        bool happened = false;
        w.in_allow = [&] {
            event();
            happened = true;
        };
        at(1.0, [] { screen(false); });
        at(12.0, [&] { CHECK(happened && all_awake()); });
        run(13.0);
    }
}

int main() {
    test_policy();
    test_thread();
    std::puts("mt6893_screen_off_test: ok");
}
