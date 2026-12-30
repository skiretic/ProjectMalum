// SPDX-License-Identifier: MIT
/* Host test of mt6893_gpu_clock_policy.hpp: which clock the Mali gets by load and heat, and when a test has to end. */
#include <climits>
#include <cstdio>
#include <cstring>

#include "mt6893_gpu_clock_policy.hpp"

using namespace malum::mt6893_gpu;

static int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

/* A load that needs `mhz` of work: how busy the GPU is at a step. */
static uint32_t busy(uint32_t mhz, uint32_t step) {
    const uint32_t part = mhz * 1000u / (kSteps[step].khz / 1000u);
    return part < 1000u ? part : 1000u;
}

int main() {
    { /* a full GPU goes to the top at once, an idle one down after some periods and not before */
        Governor g;
        CHECK(g.next(0, 1000, kTopStep) == kTopStep);
        uint32_t step = kTopStep;
        for (uint32_t i = 1; i < kQuietPeriods; ++i)
            CHECK((step = g.next(step, 0, kTopStep)) == kTopStep);
        CHECK(g.next(step, 0, kTopStep) == 0);
    }
    for (uint32_t mhz = 0; mhz <= 1200; mhz += 7) { /* a steady load settles, on a step that carries it, and stays there */
        Governor g;
        uint32_t step = 0;
        for (int i = 0; i < 200; ++i)
            step = g.next(step, busy(mhz, step), kTopStep);
        const uint32_t settled = step;
        for (int i = 0; i < 200; ++i)
            CHECK((step = g.next(step, busy(mhz, step), kTopStep)) == settled);
        CHECK(settled == kTopStep || busy(mhz, settled) <= kAimBusy + 5);
        CHECK(settled == 0 || busy(mhz, settled - 1) + 5 >= kAimBusy);
    }
    { /* one quiet period in a busy time does not slow it down */
        Governor g;
        uint32_t step = kTopStep;
        for (int i = 0; i < 100; ++i)
            CHECK((step = g.next(step, i % 5 ? 0 : 950, kTopStep)) == kTopStep);
    }
    { /* the limit holds whatever the load */
        Governor g;
        for (uint32_t limit = 0; limit < kStepCount; ++limit)
            CHECK(g.next(kTopStep, 1000, limit) == limit);
    }
    {
        HeatLimit early(85000);
        CHECK(early.reading(true, 69000) == kTopStep && early.reading(true, 70000) == kTopStep - 2 && early.reading(true, 80000) == 0);
        HeatLimit h(105000);
        CHECK(h.reading(true, 50000) == kTopStep);
        CHECK(h.reading(true, 85000) == kTopStep - 2 && h.reading(true, 84000) == kTopStep - 2 && h.reading(true, 86000) == kTopStep - 4);
        CHECK(h.reading(true, 79000) == kTopStep - 3);
        CHECK(h.reading(true, 95000) == 0 && h.reading(true, 70000) == 1);
        CHECK(h.reading(false, 40000) == 0);
        for (int i = 0; i < 20; ++i)
            (void)h.reading(true, 40000);
        CHECK(h.reading(true, 40000) == kTopStep);
        for (int i = 0; i < 20; ++i)
            (void)h.reading(true, 90000);
        CHECK(h.reading(true, 90000) == 0);
    }
    const TestReading good{true, true, true, true, true, 45000, {46000, 47000}, 35000, 4100};
    CHECK(!test_limit(good));
    const auto ends = [&](auto change) {
        TestReading r = good;
        change(r);
        CHECK(test_limit(r));
    };
    ends([](TestReading &r) { r.fresh = false; });
    ends([](TestReading &r) { r.soc_ok = false; });
    ends([](TestReading &r) { r.exact = false; });
    ends([](TestReading &r) { r.board_ok = false; });
    ends([](TestReading &r) { r.battery_ok = false; });
    ends([](TestReading &r) { r.soc_mc = kTestChipMc; });
    ends([](TestReading &r) { r.gpu_mc[0] = kTestChipMc; });
    ends([](TestReading &r) { r.gpu_mc[1] = INT_MIN; });
    ends([](TestReading &r) { r.board_mc = kTestBoardMc; });
    ends([](TestReading &r) { r.mv = kTestBatteryMv - 1; });
    static_assert(kTestChipMc < 80000);
    if (!g_failures) std::puts("mt6893_gpu_clock: passed");
    return g_failures != 0;
}
