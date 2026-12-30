// SPDX-License-Identifier: MIT
#pragma once
/* How fast the CPU of the Retroid Pocket 4 Pro may run: decisions only, no hardware, so that tests/mt6893_clock_test.cpp can
 * check them on a Mac.
 *
 * A clock is a row of the table that Linux gave the clock firmware, 0 the fastest and 15 the slowest. The firmware sets the
 * row's voltage itself, before the clock on the way up and after it on the way down. Eight busy cores at the top rows can
 * heat the chip above 82 C in about a second: going up is slow, going down is not.
 *
 * The table's voltages are for a chip between 18 and 85 C. Linux raises them outside of that, macOS does not, so there
 * the start rows hold: the ones that the loader asked for, before anything here ran. */

#include <stdint.h>

#include "mt6893_safety.hpp"

namespace malum::mt6893_clock {

inline constexpr uint32_t kClusters = 3u; /* four A55, three A78, one A78 */
inline constexpr uint32_t kRows = 16u, kSlowest = kRows - 1u;
inline constexpr uint32_t kTopMhz[kClusters] = {2000u, 2600u, 2600u};
inline constexpr uint32_t kMostVolt = 176u, kLeastVolt = 88u; /* 6.25 mV each */

inline constexpr int32_t kUpBelowMc = 70000, kDownMc = 80000, kStartRowsMc = 85000, kSlowestMc = 90000;
inline constexpr int32_t kColdMc = 21000;
inline constexpr uint32_t kUpEveryMs = 2000u, kOldMs = 300u;
inline constexpr uint32_t kCalmMhz = 1400u; /* the start rows are at most this fast */
inline constexpr int32_t kUpMv = 3750, kStartRowsMv = 3600;
/* Out of the battery. Careful guesses: nobody has measured the current at the top rows yet. */
inline constexpr int32_t kDownMa = 3000, kStartRowsMa = 5000;
inline constexpr uint32_t kCurrentEveryMs = 1000u; /* the battery is read about that often */

/* What the clock firmware works with: MHz in the lower half of a word, the voltage in the upper one. */
struct Table {
    uint32_t word[kClusters][kRows];
    uint32_t mhz(uint32_t cluster, uint32_t row) const noexcept { return word[cluster][row] & 0xFFFFu; }
    bool good(uint32_t cluster) const noexcept {
        uint32_t clock = kTopMhz[cluster] + 1u, volt = kMostVolt;
        for (const uint32_t w : word[cluster]) {
            if ((w & 0xFFFFu) >= clock || (w & 0xFFFFu) < 400u || w >> 16 > volt || w >> 16 < kLeastVolt)
                return false;
            clock = w & 0xFFFFu;
            volt = w >> 16;
        }
        return true;
    }
    /* The fastest row that is not above `limit`. */
    uint32_t row(uint32_t cluster, uint32_t limit) const noexcept {
        uint32_t r = 0u;
        while (r < kSlowest && mhz(cluster, r) > limit)
            ++r;
        return r;
    }
};

enum class Why : uint32_t { Up, Hold, Warm, Hot, VeryHot, Cold, Blind, Battery, Current, NotAllowed };
inline constexpr const char *name(Why why) noexcept {
    switch (why) {
    case Why::Up:
        return "up";
    case Why::Hold:
        return "hold";
    case Why::Warm:
        return "warm, going down";
    case Why::Hot:
        return "hot, start rows";
    case Why::VeryHot:
        return "very hot, slowest rows";
    case Why::Cold:
        return "too cold for the voltages";
    case Why::Blind:
        return "no good reading";
    case Why::Battery:
        return "the battery is low";
    case Why::Current:
        return "too much current";
    case Why::NotAllowed:
        return "not allowed";
    }
    return "?";
}

/* Fresh, complete, and from a watcher that can power off. */
inline constexpr bool trusted(const mt6893_safety::Reading &r, uint32_t old_ms = kOldMs) noexcept {
    return r.protects && !r.stopping && r.soc_ok && r.board_ok && r.exact && r.now_ms - r.at_ms <= old_ms;
}

class Governor {
  public:
    /* Rows. `top` is never slower than `start`. */
    void begin(const uint32_t (&start)[kClusters], const uint32_t (&top)[kClusters],
               uint32_t now_ms) noexcept {
        for (uint32_t c = 0u; c < kClusters; ++c) {
            start_[c] = row_[c] = start[c];
            top_[c] = top[c] < start[c] ? top[c] : start[c];
        }
        changed_ms_ = waits_ms_ = now_ms;
    }

    uint32_t row(uint32_t cluster) const noexcept { return row_[cluster]; }
    uint32_t start(uint32_t cluster) const noexcept { return start_[cluster]; }
    uint32_t settled_ms(uint32_t now_ms) const noexcept { return now_ms - changed_ms_; }
    /* Every allowed cluster is as fast as it may be. */
    bool at_top(uint32_t allowed) const noexcept {
        if (allowed == 0u) return false;
        for (uint32_t c = 0u; c < kClusters; ++c)
            if ((allowed >> c & 1u) != 0u && row_[c] != top_[c]) return false;
        return true;
    }

    /* `allowed`: a bit for each cluster that may leave its start row. */
    Why step(const mt6893_safety::Reading &r, uint32_t allowed) noexcept {
        const uint32_t now = r.now_ms;
        const bool fresh = !seen_ || r.at_ms != seen_ms_;
        seen_ = true;
        seen_ms_ = r.at_ms;
        for (uint32_t c = 0u; c < kClusters; ++c)
            if ((allowed >> c & 1u) == 0u && row_[c] < start_[c]) set(c, start_[c], now);
        /* `fast` also means that the fan does what the safety rules ask of it. */
        if (!trusted(r) || !r.fast || !r.battery_ok) return to_start(now, Why::Blind);
        if (r.soc_mc >= kSlowestMc) {
            for (uint32_t c = 0u; c < kClusters; ++c)
                if (row_[c] != kSlowest) set(c, kSlowest, now);
            return Why::VeryHot;
        }
        if (r.soc_mc >= kStartRowsMc) return to_start(now, Why::Hot);
        if (r.min_mc <= kColdMc) return to_start(now, Why::Cold); /* also kNoReading */
        if (r.mv < kStartRowsMv) return to_start(now, Why::Battery);
        if (r.ma < -kStartRowsMa) return to_start(now, Why::Current);
        if (r.soc_mc >= kDownMc) {
            if (fresh) down_furthest(now);
            return Why::Warm;
        }
        for (uint32_t c = 0u; c < kClusters; ++c) /* back from the slowest rows */
            if (row_[c] > start_[c]) set(c, start_[c], now);
        if (r.ma < -kDownMa) {
            if (now - changed_ms_ < kCurrentEveryMs) return Why::Current;
            for (uint32_t c = 0u; c < kClusters; ++c)
                if (row_[c] < start_[c]) set(c, row_[c] + 1u, now);
            waits_ms_ = now;
            return Why::Current;
        }
        if (allowed == 0u) return Why::NotAllowed;
        if (r.soc_mc >= kUpBelowMc || r.mv < kUpMv || !fresh || now - waits_ms_ < kUpEveryMs)
            return Why::Hold;
        bool up = false;
        for (uint32_t c = 0u; c < kClusters; ++c)
            if ((allowed >> c & 1u) != 0u && row_[c] > top_[c]) {
                set(c, row_[c] - 1u, now);
                up = true;
            }
        return up ? Why::Up : Why::Hold;
    }

  private:
    void set(uint32_t cluster, uint32_t row, uint32_t now) noexcept {
        row_[cluster] = row;
        changed_ms_ = waits_ms_ = now;
    }
    /* One row down for the clusters that are the most rows above their start rows. All go up together from there, so on the way
     * down this meets the same rows again, whether the load came at the top or on the way up. One row down for all of them
     * would not: at the top the A55 is six rows above its start row and the big ones are ten and eleven, so after five idle
     * minutes the same load left it at 1525 MHz, and at 1800 when it began on the way up, with the big ones about the same.
     * From the top to the start rows it takes 11 readings either way. */
    void down_furthest(uint32_t now) noexcept {
        uint32_t most = 0u;
        for (uint32_t c = 0u; c < kClusters; ++c)
            if (row_[c] < start_[c] && start_[c] - row_[c] > most) most = start_[c] - row_[c];
        for (uint32_t c = 0u; most != 0u && c < kClusters; ++c)
            if (row_[c] < start_[c] && start_[c] - row_[c] == most) set(c, row_[c] + 1u, now);
    }
    /* Never faster than now: from the slowest rows the way back is step()'s, below kDownMc. */
    Why to_start(uint32_t now, Why why) noexcept {
        for (uint32_t c = 0u; c < kClusters; ++c)
            if (row_[c] < start_[c]) set(c, start_[c], now);
        waits_ms_ = now; /* the wait before the next step up begins when the reason is gone */
        return why;
    }

    uint32_t start_[kClusters] = {}, top_[kClusters] = {}, row_[kClusters] = {};
    uint32_t changed_ms_ = 0u; /* a row */
    uint32_t waits_ms_ = 0u, seen_ms_ = 0u;
    bool seen_ = false;
};

} // namespace malum::mt6893_clock
