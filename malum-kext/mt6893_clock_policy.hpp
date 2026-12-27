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

/* With malum_cpu_c: the big cores hold a temperature near a limit of their own, instead of all of them stopping at
 * kUpBelowMc. They share the die with the small ones and heat them, so they give way first, one cluster and one row at a
 * time, and the small ones only for their own sensors. Under Linux a limit of 90 C for the big cores pushed the small ones
 * from 2.0 to 1.3 GHz, for about the same work. From 85 C the table's voltages are not the right ones any more. */
inline constexpr int32_t kLimitLeastMc = 80000, kLimitMostMc = 84000;
inline constexpr int32_t kLimitStartRowsMc = 88000, kLimitSlowestMc = 92000;
inline constexpr int32_t kLimitQuickMc = 2000; /* above the limit: with every reading */
inline constexpr int32_t kLimitUpMc = 4000;    /* below the limit: no further up; more than one row's heat */
inline constexpr int32_t kLimitCoolMc = 20000; /* below it: the load is over */
inline constexpr int32_t kBoardUpMc = 55000;   /* the whole device is hot, not only the die */
inline constexpr uint32_t kGiveWayMs = 500u, kSameHeatMs = 5000u, kTryAgainMs = 60000u;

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
    /* 0: none of its own. The table decides which cluster gains or saves the most by one row. */
    void limit(int32_t mc, const Table &table) noexcept {
        limit_ = mc <= 0 ? 0 : mc < kLimitLeastMc ? kLimitLeastMc : mc > kLimitMostMc ? kLimitMostMc : mc;
        table_ = &table;
        forget();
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
        /* `fast` also means that the fan runs at full speed: it has to, before the heat is there. */
        if (!trusted(r) || !r.fast || !r.battery_ok) return to_start(now, Why::Blind);
        if (r.soc_mc >= (limit_ != 0 ? kLimitSlowestMc : kSlowestMc)) {
            for (uint32_t c = 0u; c < kClusters; ++c)
                if (row_[c] != kSlowest) set(c, kSlowest, now);
            return Why::VeryHot;
        }
        if (r.soc_mc >= (limit_ != 0 ? kLimitStartRowsMc : kStartRowsMc)) return to_start(now, Why::Hot);
        if (r.min_mc <= kColdMc) return to_start(now, Why::Cold); /* also kNoReading */
        if (r.mv < kStartRowsMv) return to_start(now, Why::Battery);
        if (r.ma < -kStartRowsMa) return to_start(now, Why::Current);
        if (limit_ != 0 && r.soc_mc >= limit_) {
            const bool quick = fresh && r.soc_mc >= limit_ + kLimitQuickMc;
            if (quick || now - changed_ms_ >= kGiveWayMs) give_way(r, quick, now);
            waits_ms_ = now;
            return Why::Warm;
        }
        if (limit_ == 0 && r.soc_mc >= kDownMc) {
            for (uint32_t c = 0u; fresh && c < kClusters; ++c)
                if (row_[c] < start_[c]) set(c, row_[c] + 1u, now);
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
        if (limit_ != 0 && r.soc_mc < limit_ - kLimitCoolMc) forget();
        if (limit_ != 0 && r.soc_mc >= kUpBelowMc) {
            if (r.board_mc >= kBoardUpMc || r.mv < kUpMv || !fresh || now - waits_ms_ < kUpEveryMs)
                return Why::Hold;
            /* This close to the limit only the small cores, if they are cooler themselves. */
            if (r.soc_mc >= limit_ - kLimitUpMc) allowed &= small_mc(r) < limit_ - kLimitUpMc ? 1u : 0u;
            return one_up(allowed, now) ? Why::Up : Why::Hold;
        }
        if (r.soc_mc >= kUpBelowMc || r.mv < kUpMv || !fresh || now - waits_ms_ < kUpEveryMs)
            return Why::Hold;
        bool up = false;
        for (uint32_t c = 0u; c < kClusters; ++c)
            if ((allowed >> c & 1u) != 0u && row_[c] > top_[c] && !barred(c, row_[c] - 1u, now)) {
                set(c, row_[c] - 1u, now);
                up = true;
            }
        return up ? Why::Up : Why::Hold;
    }

  private:
    uint32_t volt(uint32_t c, uint32_t row) const noexcept { return table_->word[c][row] >> 16; }
    /* The hottest of the small cores' own sensors. */
    static int32_t small_mc(const mt6893_safety::Reading &r) noexcept {
        int32_t mc = r.cpu_mc[4];
        for (uint32_t i = 5u; i < 8u; ++i)
            if (r.cpu_mc[i] > mc) mc = r.cpu_mc[i];
        return mc;
    }
    /* The big cluster at the higher voltage: that row costs the most heat for its work. `both` if it is urgent. */
    void give_way(const mt6893_safety::Reading &r, bool both, uint32_t now) noexcept {
        const bool one = row_[1] < start_[1], two = row_[2] < start_[2];
        const bool second = two && (!one || volt(2u, row_[2]) > volt(1u, row_[1]));
        if (one && (both || !second)) lower(1u, now);
        if (two && (both || second)) lower(2u, now);
        if (one || two || row_[0] >= start_[0]) return;
        if (small_mc(r) >= limit_) lower(0u, now);
    }
    /* A row that was too hot is not tried again for a while: no up and down. The heat lags behind, so several rows may go
     * at once: the first of them is the one. */
    void lower(uint32_t c, uint32_t now) noexcept {
        if ((bars_ >> c & 1u) == 0u || now - barred_ms_[c] >= kSameHeatMs) barred_[c] = row_[c];
        barred_ms_[c] = now;
        bars_ |= 1u << c;
        set(c, row_[c] + 1u, now);
    }
    bool barred(uint32_t c, uint32_t row, uint32_t now) noexcept {
        if ((bars_ >> c & 1u) != 0u && now - barred_ms_[c] >= kTryAgainMs) bars_ &= ~(1u << c);
        return (bars_ >> c & 1u) != 0u && row <= barred_[c];
    }
    void forget() noexcept { bars_ = 0u; }
    /* The small cores first, then the big cluster whose next row needs the least voltage. */
    bool one_up(uint32_t allowed, uint32_t now) noexcept {
        uint32_t best = kClusters;
        for (uint32_t c = 0u; c < kClusters && best != 0u; ++c) {
            if ((allowed >> c & 1u) == 0u || row_[c] <= top_[c] || barred(c, row_[c] - 1u, now)) continue;
            if (best == kClusters || volt(c, row_[c] - 1u) < volt(best, row_[best] - 1u)) best = c;
        }
        if (best == kClusters) return false;
        set(best, row_[best] - 1u, now);
        return true;
    }
    void set(uint32_t cluster, uint32_t row, uint32_t now) noexcept {
        row_[cluster] = row;
        changed_ms_ = waits_ms_ = now;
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
    int32_t limit_ = 0;
    const Table *table_ = nullptr;
    uint32_t bars_ = 0u, barred_[kClusters] = {}, barred_ms_[kClusters] = {};
};

} // namespace malum::mt6893_clock
