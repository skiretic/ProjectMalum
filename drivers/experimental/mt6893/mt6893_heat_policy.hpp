// SPDX-License-Identifier: MIT
#pragma once
/* What macOS is told about the heat of the Retroid Pocket 4 Pro: decisions only, no hardware, so that tests/mt6893_heat_test.cpp can check
 * them. Nothing here cools anything: clocks, fan and power off are decided by mt6893_clock_policy.hpp, mt6893_gpu_clock_policy.hpp and
 * mt6893_safety_policy.hpp, which do not know that this exists.
 *
 * The levels and the marks at 80 and 85 C are after Pectin's a51b16f4 (github.com/Cosmo/pectin) by Cosmo, MIT:
 * licenses/pectin.txt. The times, the way back and the board's marks are ours. */

#include <stdint.h>

#include "mt6893_safety.hpp"

namespace malum::mt6893_heat {

/* The value of a Mac's key mTPL. thermalmonitord hands it on, and programs see it as ProcessInfo.thermalState. 4 would be critical: never
 * sent, since macOS may then act on its own, and the safety layer is there for that. */
enum class Level : uint32_t { Nominal = 0u, Fair = 1u, Serious = 3u };

/* Fair: the CPU's clocks go down from 80 C on, so work takes longer. Eight busy cores touch that all the time and the clocks hold them
 * there, hence only after some seconds. Serious: the start rows at 85 C, or a board at which the whole fan runs. */
inline constexpr int32_t kFairMc = 80000, kSeriousMc = 85000, kFairBoardMc = 50000, kSeriousBoardMc = 53000;
inline constexpr int32_t kBackMc = 5000, kBackBoardMc = 2000;
inline constexpr uint32_t kUpMs = 5000u, kDownMs = 15000u, kOldMs = 5000u;

/* About once a second. */
class Heat {
  public:
    Level step(const mt6893_safety::Reading &r) noexcept {
        const Level now = look(r, 0, 0);
        const Level cooler =
            look(r, kBackMc, kBackBoardMc); /* what is left once it has cooled well below a mark */
        if (now > level_) {
            if (!rising_) since_ms_ = r.now_ms;
            rising_ = true;
            falling_ = false;
            if (r.now_ms - since_ms_ >= kUpMs) set(now);
        } else if (cooler < level_) {
            if (!falling_) since_ms_ = r.now_ms;
            falling_ = true;
            rising_ = false;
            if (r.now_ms - since_ms_ >= kDownMs) set(cooler);
        } else {
            rising_ = falling_ = false;
        }
        return level_;
    }
    Level level() const noexcept { return level_; }

  private:
    void set(Level level) noexcept {
        level_ = level;
        rising_ = falling_ = false;
    }
    static Level look(const mt6893_safety::Reading &r, int32_t chip_back, int32_t board_back) noexcept {
        if (r.stopping) return Level::Serious;
        /* The chip's sensors are silent: the safety layer runs the whole fan and the clocks stay down, so work does take longer. */
        if (!r.soc_ok || r.now_ms - r.at_ms > kOldMs) return Level::Fair;
        int32_t chip = r.soc_mc;
        for (const int32_t gpu : r.gpu_mc)
            if (gpu != mt6893_safety::kNoReading && gpu > chip) chip = gpu;
        const int32_t board = r.board_ok ? r.board_mc : 0;
        if (chip >= kSeriousMc - chip_back || board >= kSeriousBoardMc - board_back) return Level::Serious;
        if (chip >= kFairMc - chip_back || board >= kFairBoardMc - board_back) return Level::Fair;
        return Level::Nominal;
    }

    Level level_ = Level::Nominal;
    bool rising_ = false, falling_ = false;
    uint32_t since_ms_ = 0u;
};

} // namespace malum::mt6893_heat
