// SPDX-License-Identifier: MIT
#pragma once
/* Which step the Mali's clock should have (mt6893_gpu_clock.cpp): decisions only, so that tests/mt6893_gpu_clock_test.cpp can check them. */

#include "mt6893_gpu_power.hpp"

namespace malum::mt6893_gpu {

inline constexpr uint32_t kTopStep = kStepCount - 1u;

/* By heat. Linux slows this GPU down from 85 C on. A reading that is missing or old counts as hot. */
inline constexpr int32_t kWarmMc = 85000, kHotMc = 95000, kCoolerMc = 5000;
class HeatLimit {
  public:
    /* `off_mc`: there the safety layer switches the power off. The GPU has to be slow well before that. */
    explicit constexpr HeatLimit(int32_t off_mc) noexcept
        : warm_(off_mc - 15000 < kWarmMc ? off_mc - 15000 : kWarmMc),
          hot_(off_mc - 5000 < kHotMc ? off_mc - 5000 : kHotMc) {}
    /* Once for each new reading. */
    uint32_t reading(bool known, int32_t hottest_mc) noexcept {
        if (!known || hottest_mc >= hot_)
            limit_ = 0u;
        else if (hottest_mc >= warm_)
            limit_ = limit_ > 2u ? limit_ - 2u : 0u;
        else if (hottest_mc < warm_ - kCoolerMc && limit_ < kTopStep)
            ++limit_;
        return limit_;
    }

  private:
    int32_t warm_, hot_;
    uint32_t limit_ = kTopStep;
};

/* By load. `busy`: the part of the last kPeriodMs in which the GPU worked, in thousandths. Up at once, so that a picture that takes
 * long is not the first of many; down only after some quieter periods, and only as far as the busiest of them needs. */
inline constexpr uint32_t kPeriodMs = 20u, kAimBusy = 700u, kFullBusy = 900u, kQuietPeriods = 6u;
class Governor {
  public:
    uint32_t next(uint32_t step, uint32_t busy, uint32_t limit) noexcept {
        const uint32_t wanted =
            busy >= kFullBusy ? kTopStep : enough(kSteps[step].khz / 1000u * busy / kAimBusy);
        if (wanted >= step) {
            quiet_ = most_ = 0u;
            step = wanted;
        } else {
            if (wanted > most_) most_ = wanted;
            if (++quiet_ >= kQuietPeriods) {
                step = most_;
                quiet_ = most_ = 0u;
            }
        }
        return step < limit ? step : limit;
    }

  private:
    static uint32_t enough(uint32_t mhz) noexcept {
        uint32_t step = 0u;
        while (step < kTopStep && kSteps[step].khz / 1000u < mhz)
            ++step;
        return step;
    }
    uint32_t quiet_ = 0u, most_ = 0u;
};

/* When a test ends, whatever its results say. Nobody is there to watch it. */
inline constexpr int32_t kTestChipMc = 78000, kTestBoardMc = 52000, kTestBatteryMv = 3650;
struct TestReading {
    bool fresh, soc_ok, exact, board_ok, battery_ok;
    int32_t soc_mc, gpu_mc[2], board_mc, mv;
};
inline constexpr const char *test_limit(const TestReading &r) noexcept {
    if (!r.fresh || !r.soc_ok || !r.exact || !r.board_ok) return "a temperature is not known";
    const int32_t chip[] = {r.soc_mc, r.gpu_mc[0], r.gpu_mc[1]};
    for (const int32_t mc : chip)
        if (mc < 0 || mc >= kTestChipMc)
            return mc < 0 ? "a temperature is not known" : "the chip is at the test's limit";
    if (r.board_mc >= kTestBoardMc) return "the board is at the test's limit";
    if (!r.battery_ok || r.mv < kTestBatteryMv) return "the battery is low or not known";
    return nullptr;
}

} // namespace malum::mt6893_gpu
