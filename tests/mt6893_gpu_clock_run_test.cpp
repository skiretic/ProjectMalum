// SPDX-License-Identifier: MIT
/* Host test of the tests in mt6893_gpu_clock.cpp: the file itself with a GPU, sensors, programs and a time that are made up here.
 * Whatever goes wrong, and whenever: the test ends its load, holds the programs back, asks for 350 MHz, and then for the restart. That
 * the clock and the watchdog do it is not tested here; for the clock see mt6893_gpu_power_test.cpp. */
#include <csetjmp>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

#include "mt6893_gpu_clock.cpp"

using namespace malum;
using namespace malum::mt6893_gpu;

static int g_failures = 0;
static const char *g_case = "";
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s: %s\n", __FILE__, __LINE__, g_case, #cond);                  \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

struct Exit {};
static jmp_buf g_out;
struct World {
    uint64_t us = 1000000;
    uint32_t mode = 2, step = 0, highest = 0, restarts = 0, submitted = 0, running = 0;
    bool at_gate = false; /* client_opens() is called by a program */
    uint32_t waits = 0;
    uint64_t slow_at = 0, restart_at = 0, last_submit = 0, free_at = 0, next_number = 0;
    std::vector<uint64_t> done_at{0};
    bool guard = false;
    Fault broken = Fault::None;
    std::vector<uint8_t *> memory;
    TestBuffer out[8]{};
    /* what goes wrong from `wrong_at` on */
    uint64_t wrong_at = ~0ull;
    bool stale = false, no_change = false, job_fails = false, bad_word = false, bad_pixel = false, reset = false, counter_stands = false,
         programs_stop = false;
    std::function<void(mt6893_safety::Reading &)> reading;
    bool wrong() const { return us >= wrong_at; }
    /* following the load, with a GPU that works from job_at on for a second, and then nevermore */
    bool idle = false, lies = false;
    uint64_t job_at = ~0ull, job_ran = 0, until = 0;
    uint32_t downs = 0, ups = 0;
} w;

/* one turn takes 5 s */
static void programs_run() {
    if (w.programs_stop && w.wrong()) return;
    static uint64_t turn;
    if (g_gate == 0) g_waiting = 1;
    if (g_gate == 2) g_waiting = 0, g_opened_ms = static_cast<uint32_t>(w.us / 1000);
    if (g_gate == 1 && g_waiting) g_waiting = 0, turn = w.us;
    else if (g_gate == 1 && w.us - turn > 5000000) g_gate = 0, g_waiting = 1;
}

extern "C" {
void kpi_IOSleep(unsigned ms) {
    if (w.at_gate && ++w.waits > 100) longjmp(g_out, 1);
    w.us += ms ? ms * 1000ull : 20u;
    programs_run();
}
void kpi_IOExitThread(void) { throw Exit{}; }
void *kpi_IOMallocData(size_t n) {
    w.memory.push_back(static_cast<uint8_t *>(std::calloc(1, n)));
    return w.memory.back();
}
void kpi_bzero(void *p, size_t n) { std::memset(p, 0, n); }
int kpi_PE_parse_boot_argn(const char *name, void *to, int) {
    const uint32_t v = !std::strcmp(name, "malum_gpu_clock") ? w.mode : !std::strcmp(name, "malum_gpu_clock_s") ? 20u : 0;
    if (v) std::memcpy(to, &v, 4);
    return v != 0;
}
void *kpi_IOCreateThread(IOThreadFunc f, void *a) {
    try {
        f(a);
    } catch (Exit) {
    }
    return &w;
}
void kpi_clock_get_uptime(uint64_t *t) { *t = w.us * 1000; }
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
IOSimpleLock *kpi_IOSimpleLockAlloc(void) { return reinterpret_cast<IOSimpleLock *>(&w); }
/* only the governor that follows the load would use these */
void kpi_IOSimpleLockLock(IOSimpleLock *) {}
void kpi_IOSimpleLockUnlock(IOSimpleLock *) {}
bool kpi_ml_set_interrupts_enabled(bool) { return true; }
int kpi_assert_wait_deadline(void *, uint32_t, uint64_t t) { return w.until = t / 1000, w.idle ? -1 : 0; } /* THREAD_WAITING */
int kpi_thread_block(void (*)(void *, int)) {
    for (const uint32_t ticket = g_wake.ticket(); w.us < w.until && g_wake.ticket() == ticket; w.us += 1000)
        if (w.us >= w.job_at && !w.job_ran && g_asleep) {
            if (!w.lies) w.job_ran = w.us; /* it runs at once */
            clock_wake();
        }
    return 0;
}
int kpi_thread_wakeup_prim(void *, bool, int) { return 0; }
void malum_darwin_iolog_tramp(const char *text, const uint64_t *, size_t) {
    if (std::getenv("SHOW")) std::printf("%s: %s", g_case, text);
}

}

namespace malum::mt6893_safety {
Reading last_reading() noexcept {
    Reading r{};
    r.now_ms = static_cast<uint32_t>(w.us / 1000);
    r.at_ms = w.stale && w.wrong() ? static_cast<uint32_t>(w.wrong_at / 1000) : r.now_ms;
    r.soc_ok = r.exact = r.board_ok = r.battery_ok = true;
    r.soc_mc = 50000;
    r.gpu_mc[0] = r.gpu_mc[1] = 55000;
    r.board_mc = 36000;
    r.mv = 4000;
    if (w.reading && w.wrong()) w.reading(r);
    return r;
}
void end_run(uint32_t) noexcept { ++w.restarts, w.restart_at = w.us; }
void stops_end_run() noexcept { w.guard = true; }
} // namespace malum::mt6893_safety

namespace malum::mt6893_gpu {
bool halting() noexcept { return w.mode == 1 && w.us > 60000000; }
Drains drains() noexcept { return {}; }
uint32_t clock_step() noexcept { return w.step; }
Fault set_clock_step(uint32_t step) noexcept {
    if (w.broken == Fault::None && w.no_change && w.wrong() && step != w.step) w.broken = Fault::Supplies;
    w.step = w.broken == Fault::None ? step : 0; /* mt6893_gpu.cpp: 350 MHz after a failure */
    if (w.step > w.highest) w.highest = w.step;
    if (!w.step) w.slow_at = w.us;
    w.us += 500;
    return w.broken;
}
Fault check_clock() noexcept { return Fault::None; }
ClockReading read_clock() noexcept { return {kSteps[w.step].khz, kSteps[w.step].uv, 750000}; }
Cycles read_cycles(bool) noexcept {
    static uint64_t cycles, at;
    if (!(w.counter_stands && w.wrong())) cycles += (w.us - at) * kSteps[w.step].khz / 1000;
    at = w.us;
    return {cycles, w.us};
}
uint64_t busy_us(bool &working) noexcept {
    if (!w.idle) return working = true, w.us;
    working = w.job_ran && w.us < w.job_ran + 1000000;
    return !w.job_ran ? 0 : working ? w.us - w.job_ran : 1000000;
}
bool lie_down() noexcept {
    CHECK(!w.lies);
    ++w.downs;
    return w.lies = true;
}
void get_up() noexcept {
    CHECK(w.lies);
    ++w.ups, w.lies = false;
    if (w.us >= w.job_at && !w.job_ran) w.job_ran = w.us;
}
bool test_buffer(uint64_t bytes, TestBuffer &b, bool desktop) noexcept {
    static uint32_t handle;
    b = {++handle, handle << 24, static_cast<uint8_t *>(kpi_IOMallocData(bytes)), desktop ? 1u : 2u};
    return true;
}
void test_sync(const TestBuffer &) noexcept {}
uint64_t test_submit(const TestBuffer &, const TestBuffer *use, uint32_t count) noexcept {
    ++w.submitted;
    w.last_submit = w.us;
    if (count == 1) { /* the load: words whose sum is the right one */
        const uint32_t words = mt6893_burn::words(false);
        static std::vector<uint32_t> right;
        if (right.empty()) {
            uint32_t s = 2166136261u, inverse = 1;
            for (uint32_t i = 0; i + 1 < words; ++i) {
                right.push_back(i * 7u);
                s = (s ^ (i * 7u)) * 16777619u;
            }
            for (int i = 0; i < 5; ++i)
                inverse *= 2u - 16777619u * inverse;
            right.push_back(s ^ mt6893_burn::right_sum(false) * inverse);
        }
        auto *out = reinterpret_cast<uint32_t *>(use[0].at);
        std::memcpy(out, right.data(), words * 4);
        if (w.bad_word && w.wrong()) out[12345 + w.submitted % 100] ^= 1u << 20;
    } else {
        for (uint32_t row = 0; row < kWidth; ++row)
            for (uint32_t col = 0; col < kHeight; ++col)
                reinterpret_cast<uint32_t *>(use[1].at + row * kPanelPitch)[col] = ((kHeight - 1 - col) * kWidth + row) * 2654435761u | 0xFF000000u;
        if (w.bad_pixel && w.wrong()) use[1].at[4 * kHeight - 4] ^= 1;
    }
    w.free_at = (w.free_at > w.us ? w.free_at : w.us) + 40000ull * 350000 / kSteps[w.step].khz;
    w.done_at.push_back(w.free_at);
    return w.done_at.size() - 1;
}
bool test_wait(uint64_t number) noexcept {
    if (w.job_fails && w.wrong()) return false;
    if (w.done_at[number] > w.us) w.us = w.done_at[number];
    programs_run();
    return true;
}
bool test_healthy() noexcept { return !(w.reset && w.wrong()) && !(w.job_fails && w.wrong()); }
bool clean_gpu_caches() noexcept { return true; }
volatile uint32_t *test_uncached(const TestBuffer &b) noexcept { return reinterpret_cast<volatile uint32_t *>(b.at); }
bool test_alive() noexcept { return !(w.reset && w.wrong()); }
void test_report(uint64_t) noexcept {}
} // namespace malum::mt6893_gpu

/* The real gate: does a program get through? */
static bool passes(const char *program) {
    w.at_gate = true;
    w.waits = 0;
    volatile bool passed = false;
    if (setjmp(g_out) == 0) {
        client_opens(program);
        passed = true;
    }
    w.at_gate = false;
    return passed;
}
static bool held_back() { return !passes("device-composito") && !passes("device-kernels") && !passes("device-frame"); }

static bool run(uint32_t mode, uint64_t at, const std::function<void()> &prepare) {
    for (uint8_t *m : w.memory)
        std::free(m);
    w = World{};
    w.mode = mode;
    w.wrong_at = at;
    prepare();
    g_test = Test{};
    g_gate = g_seen = g_waiting = g_opened_ms = g_asleep = g_mode = 0;
    start_clock(true, false);
    return !g_test.why;
}

int main() {
    /* the jobs that lead to the load: at 350 MHz only; a refused one does not end it, heat and a reset do */
    g_case = "the jobs";
    CHECK(run(4, ~0ull, [] {}));
    CHECK(w.highest == 0 && w.restarts == 1 && w.guard && g_gate == kClosed && w.submitted == 9 && g_test.jobs == 9 && !g_test.why);
    CHECK(!run(4, 0, [] { w.job_fails = true; }));
    CHECK(w.highest == 0 && w.restarts == 1 && w.submitted == 9 && g_test.jobs == 0 && g_test.why);
    CHECK(!run(4, 0, [] { w.reading = [](mt6893_safety::Reading &r) { r.soc_mc = 80000; }; }));
    CHECK(w.restarts == 1 && w.submitted == 0);
    CHECK(!run(4, 0, [] { w.reset = true; }));
    CHECK(w.restarts == 1 && w.submitted == 0);
    (void)run(5, ~0ull, [] {});
    CHECK(w.highest == 0 && w.restarts == 1 && w.submitted == 24 && g_gate == kClosed);
    CHECK(!run(5, 0, [] { w.reading = [](mt6893_safety::Reading &r) { r.soc_mc = 80000; }; }));
    CHECK(w.restarts == 1 && w.submitted == 0);
    for (const uint32_t mode : {2u, 3u}) {
        g_case = "all right";
        CHECK(run(mode, ~0ull, [] {}));
        CHECK(w.highest == kTopStep && w.step == 0 && w.restarts == 1 && w.guard && g_gate == kClosed && g_test.programs == (mode == 2 ? 21u : 1u));
        CHECK(g_test.row_count == (mode == 2 ? 21u : 6u));
        const uint64_t whole = w.us;
        using Reading = mt6893_safety::Reading;
        const struct {
            const char *what;
            uint64_t within_us; /* from the fault to 350 MHz and the restart */
            std::function<void()> prepare;
        } cases[] = {
            {"chip at 80 C", 300000, [] { w.reading = [](Reading &r) { r.soc_mc = 80000; }; }},
            {"chip at 78 C", 300000, [] { w.reading = [](Reading &r) { r.soc_mc = 78000; }; }},
            {"GPU sensor at 80 C", 300000, [] { w.reading = [](Reading &r) { r.gpu_mc[1] = 80000; }; }},
            {"GPU sensor missing", 300000, [] { w.reading = [](Reading &r) { r.gpu_mc[0] = mt6893_safety::kNoReading; }; }},
            {"chip sensor missing", 300000, [] { w.reading = [](Reading &r) { r.soc_ok = false; }; }},
            {"temperatures stand still", 5300000, [] { w.stale = true; }},
            {"board at 52 C", 300000, [] { w.reading = [](Reading &r) { r.board_mc = 52000; }; }},
            {"battery low", 300000, [] { w.reading = [](Reading &r) { r.mv = 3600; }; }},
            {"a change of the clock fails", ~0ull, [] { w.no_change = true; }},
            {"a job fails", ~0ull, [] { w.job_fails = true; }},
            {"the GPU was reset", 300000, [] { w.reset = true; }},
            {"wrong results", ~0ull, [] { w.bad_word = true; }},
            {"a wrong picture", ~0ull, [] { w.bad_pixel = true; }},
            {"the GPU's cycles stand still", ~0ull, [] { w.counter_stands = true; }},
        };
        for (const auto &c : cases)
            for (uint32_t part = 0; part < 5; ++part) {
                g_case = c.what;
                const uint64_t at = whole * part / 5;
                CHECK(!run(mode, at, c.prepare));
                CHECK(w.step == 0 && w.restarts == 1 && w.restart_at >= at && w.restart_at >= w.slow_at && g_gate == kClosed);
                CHECK(w.last_submit <= w.restart_at && w.us == w.restart_at);
                const uint64_t from = at > 13000000 ? at : 13000000; /* the test begins after 12 s */
                CHECK(held_back());
                if (c.within_us != ~0ull) CHECK(w.slow_at <= from + c.within_us && w.restart_at <= from + c.within_us + 500000);
            }
        g_case = "a program stops";
        for (uint32_t part = 0; part < 4; ++part) {
            CHECK(!run(mode, whole * part / 5, [] { w.programs_stop = true; }));
            CHECK(w.step == 0 && w.restarts == 1 && g_gate == kClosed && held_back());
        }
    }
    g_case = "the gate";
    g_mode = 2, g_gate = 1, g_seen = 0;
    CHECK(passes("device-composito") && passes("device-frame") && passes("device-composito") && passes("device-kernels") && g_seen == 3);
    CHECK(!passes("device-composito") && g_gate == 0 && g_waiting == 1); /* the next turn's first */
    g_gate = 2;
    CHECK(passes("device-composito"));
    /* following the load */
    g_case = "follows";
    (void)run(1, ~0ull, [] {});
    CHECK(w.highest == kTopStep && w.step == kTopStep && w.restarts == 0);
    (void)run(1, 20000000, [] { w.reading = [](mt6893_safety::Reading &r) { r.gpu_mc[0] = 96000; }; });
    CHECK(w.highest == kTopStep && w.step == 0);
    (void)run(1, 20000000, [] { w.reading = [](mt6893_safety::Reading &r) { r.gpu_mc[0] = mt6893_safety::kNoReading; }; });
    CHECK(w.highest == kTopStep && w.step == 0);
    (void)run(1, 0, [] { w.no_change = true; });
    CHECK(w.step == 0 && w.us < 60000000);
    g_case = "cores off in the dark";
    for (const bool dark : {false, true}) {
        mt6893_screen_off::g_resting = dark ? mt6893_screen_off::kGpu : 0u;
        (void)run(1, ~0ull, [] { w.idle = true, w.job_at = 30000000; });
        CHECK(!w.lies && w.downs == w.ups && w.downs == (dark ? 2u : 0u)); /* until the job, and after it */
        CHECK(w.job_ran >= 30000000 && w.job_ran < 30010000);
    }
    mt6893_screen_off::g_resting = 0u;
    if (!g_failures) std::puts("mt6893_gpu_clock_run: passed");
    return g_failures != 0;
}
