// SPDX-License-Identifier: MIT
#pragma once
/* When the parts of mt6893_screen_off.hpp rest: decisions only, no hardware, so that tests/mt6893_screen_off_test.cpp can check them. */

#include <stdint.h>

namespace malum::mt6893_screen_off {

inline constexpr uint32_t kAfterMs = 10000u; /* a screen that comes back within that time was never missed */
inline constexpr uint32_t kLookMs = 1000u;   /* in the dark */

/* Work in the dark, in thousandths of one core: a download, a backup or a build gets the clocks. */
inline constexpr uint32_t kWork = 900u, kNoWork = 400u;
inline constexpr uint32_t kWorkLooks = 3u, kNoWorkLooks = 10u;

struct Decision {
    bool resting; /* the screen is off for good */
    bool slow;    /* and the CPU has little to do */
};

class Policy {
  public:
    /* About every kLookMs, and after each change. `busy`: of all cores together since the last step. */
    Decision step(uint32_t now_ms, bool screen_on, uint32_t busy) noexcept {
        if (screen_on) {
            off_ = working_ = false;
            looks_ = 0u;
            return {false, false};
        }
        if (!off_) {
            off_ = true;
            since_ms_ = now_ms;
        }
        if (now_ms - since_ms_ < kAfterMs) return {false, false};
        if (working_ ? busy < kNoWork : busy >= kWork) {
            if (++looks_ >= (working_ ? kNoWorkLooks : kWorkLooks)) {
                working_ = !working_;
                looks_ = 0u;
            }
        } else {
            looks_ = 0u;
        }
        return {true, !working_};
    }
    /* The ten seconds begin again. */
    void hurry(uint32_t now_ms) noexcept {
        since_ms_ = now_ms;
        working_ = false;
        looks_ = 0u;
    }

  private:
    bool off_ = false, working_ = false;
    uint32_t since_ms_ = 0u, looks_ = 0u;
};

/* Ticks are hundredths of a second. */
inline constexpr uint32_t busy_thousandths(uint32_t ticks, uint32_t ms) noexcept {
    return ms == 0u ? 0u : static_cast<uint32_t>(uint64_t{ticks} * 10000u / ms);
}
/* The mean current out of a charge in uAh. */
inline constexpr int32_t mean_ma(int32_t uah, uint32_t ms) noexcept {
    return ms == 0u ? 0 : static_cast<int32_t>(static_cast<int64_t>(uah) * 3600 / static_cast<int64_t>(ms));
}

} // namespace malum::mt6893_screen_off
