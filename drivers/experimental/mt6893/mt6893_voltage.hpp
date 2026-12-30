/* SPDX-License-Identifier: MIT */
/* Hardware facts from Linux (GPL-2.0): drivers/soc/mediatek/mtk-svs.c, with a patch for the MT6893 that is not in mainline, and our own
 * driver mediatek-cpufreq-mcupm-eem.c, which is not in mainline either and follows the chip maker's mtk_eem.c. Written from a fact
 * sheet alone, without the old code or the Linux drivers at hand. No code taken. */
#pragma once
/* Lower CPU voltages for the single chip. The factory measured each chip and burned the result into fuses; a block in the
 * chip turns those words into voltages. ask_block() puts nine questions to it, make_volts() makes the firmware's table from
 * the answers. Each gives a reason instead whenever something is in doubt, and the caller then keeps the maker's voltages
 * in every row: a voltage that is too low makes the CPU compute wrongly.
 *
 * "Steps" are 6.25 mV from 0. The block's own values are the same steps, counted from 400 mV. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_clock_policy.hpp"
#include "mt6893_clock_start.hpp"
#include "mt6893_safety.hpp"

namespace malum::mt6893_voltage {

inline constexpr uint64_t kBlockPhys = 0x11278000ULL;
inline constexpr uint32_t kBlockBytes = 0x1000u;
inline constexpr uint32_t kLeastAdded = 3u; /* steps of 6.25 mV */

struct Ends {
    uint8_t fast, slow;
};
struct Said {
    Ends of[mt6893_safety::kCpuFuses];
};

namespace inner {

using mt6893_clock_start::kDomains;
using mt6893_clock_start::kStock;
using mt6893_clock_start::kTable;
using mt6893_clock_start::kTableRows;
using mt6893_clock_start::Volts;
using mt6893_safety::kCpuFuses;

inline constexpr uint32_t kBlockZero = 64u;      /* the block's 0 is 400 mV */
inline constexpr uint32_t kAddedCold = 8u;       /* for rows that may run in the cold */
inline constexpr uint32_t kLowest = 96u;         /* 600 mV */
inline constexpr uint32_t kMostAboveMaker = 8u;  /* an answer higher than this is no answer */
inline constexpr uint32_t kMostBelowMaker = 32u; /* 200 mV: more is a mistake, not a good chip */

/* ---- The questions ---- */

constexpr uint32_t mhz_of(uint32_t domain, uint32_t row) noexcept {
    return kTable[domain][row] & 0xFFFFu;
}

struct Detector {
    uint32_t reference_mhz;
    uint32_t own_setting; /* for kOwnSetting */
    const char *name;
};
inline constexpr Detector kDetectors[kDomains] = {{1000u, 0xBA98000Fu, "A55"},
                                                  {2600u, 0x05400007u, "A78"},
                                                  {2000u, 0x00010001u, "fast A78"},
                                                  {1000u, 0xBA98000Fu, "bus"}};

/* The block knows clocks as whole percent of a reference, rounded up. */
constexpr uint32_t percent_of(uint32_t domain, uint32_t row) noexcept {
    const uint32_t reference = kDetectors[domain].reference_mhz;
    return (mhz_of(domain, row) * 100u + reference - 1u) / reference;
}

/* Each fuse word is good for the clocks above one limit and up to another. The order is the only one that has run on the
 * device: detector by detector, slower clocks first. */
struct Range {
    uint32_t word, detector, above_mhz, up_to_mhz;
};
inline constexpr Range kRanges[] = {{2u, 0u, 0u, 1600u},    {1u, 0u, 1600u, 2600u},  {5u, 1u, 0u, 1740u},
                                    {4u, 1u, 1740u, 2600u}, {9u, 2u, 0u, 1820u},     {8u, 2u, 1820u, 2600u},
                                    {12u, 3u, 0u, 1200u},   {11u, 3u, 1200u, 1400u}, {10u, 3u, 1400u, 2600u}};
inline constexpr uint32_t kQuestionCount = sizeof(kRanges) / sizeof(kRanges[0]);
inline constexpr uint32_t kSharedWord = 13u; /* goes into every question */

struct Question {
    uint32_t word, detector;
    uint32_t first, last; /* our fastest and slowest row in the range */
    uint32_t fast_pct, slow_pct;
};
struct Questions {
    Question at[kQuestionCount];
};
constexpr Questions plan_questions() noexcept {
    Questions plan = {};
    for (uint32_t i = 0u; i < kQuestionCount; ++i) {
        const Range &range = kRanges[i];
        Question &q = plan.at[i];
        q.word = range.word;
        q.detector = range.detector;
        q.first = kTableRows;
        for (uint32_t row = 0u; row < kTableRows; ++row) {
            const uint32_t mhz = mhz_of(range.detector, row);
            if (mhz <= range.above_mhz || mhz > range.up_to_mhz) continue;
            if (q.first == kTableRows) q.first = row;
            q.last = row;
        }
        if (q.first == kTableRows) continue; /* plan_is_whole() refuses it */
        q.fast_pct = percent_of(q.detector, q.first);
        q.slow_pct = percent_of(q.detector, q.last);
    }
    return plan;
}
inline constexpr Questions kQuestions = plan_questions();

constexpr bool plan_is_whole() noexcept {
    uint32_t covered[kDomains][kTableRows] = {};
    for (const Question &q : kQuestions.at) {
        /* Different percents, because the line between them is divided by their distance. */
        if (q.first >= q.last || q.last >= kTableRows || q.fast_pct <= q.slow_pct || q.fast_pct > 0xFFu)
            return false;
        for (uint32_t row = q.first; row <= q.last; ++row)
            ++covered[q.detector][row];
    }
    for (const auto &domain : covered)
        for (const uint32_t times : domain)
            if (times != 1u) return false;
    return true;
}
static_assert(plan_is_whole(), "each row of the table belongs to exactly one question");

/* The maker does not trust the block for the slowest row of the A78: it follows the row above it. */
constexpr bool follows_row_above(uint32_t domain, uint32_t row) noexcept {
    return domain == 1u && row == kTableRows - 1u;
}

/* ---- The registers ---- */

inline constexpr uint32_t kChoice = 0xF00u, kChoiceMask = 7u, kChoiceRest = 0x0FFF0100u;
inline constexpr uint32_t kReports = 0xF08u;     /* a bit for each detector, 0 when it has something to say */
inline constexpr uint32_t kCopyAddress = 0xF20u; /* left by the preloader */
/* Once for each detector, behind kChoice: */
inline constexpr uint32_t kVoltagePair = 0xC00u, kTemperature = 0xC04u, kSharedPair = 0xC08u,
                          kClocks = 0xC18u, kMode = 0xC38u, kEvents = 0xC54u, kReported = 0xC5Cu,
                          kAnswer = 0xC6Cu, kOwnSetting = 0xC88u;
inline constexpr uint32_t kModeMask = 7u, kModeOff = 0u, kModeCalculate = 5u;
inline constexpr uint32_t kDone = 1u;

/* What a question needs, all of it: with exactly these values the answers were the same at every start. `fixed` marks the
 * bits that the comparison with Linux checks: those that are the same for every question and that Linux leaves behind. */
struct Setting {
    uint32_t offset, value, fixed;
};
inline constexpr uint32_t kAll = 0xFFFFFFFFu;
inline constexpr Setting kSettings[] = {
    {kVoltagePair, 0u, 0xFFFF0000u},
    {kTemperature, 0x00100006u, 0xFFFF00FFu},
    {kSharedPair, 0u, 0xFFFF0000u},
    {0xC10u, 1u, kAll},
    {0xC14u, 0x00555555u, kAll}, /* aging */
    {kClocks, 0u, 0u},           /* compared as a whole, to find the question */
    {0xC1Cu, 0u, kAll},          /* four more clocks, not used */
    {0xC20u, 0x991801FEu, kAll}, /* limits of the measurement; they do not bound the answer */
    {0xC28u, 0xA28u, kAll},      /* length of the measurement */
    {0xC2Cu, 0xFFFFu, kAll},     /* and its upper limit */
    {0xC34u, 0x80000000u, kAll},
    {0xC3Cu, 0u, kAll},       /* corrections from a kind of run that we do not make */
    {kReported, 0x5F01u, 0u}, /* "done" and the errors; Linux puts the old value back, so not compared */
    {0xC64u, 0x87u, kAll},
    {kOwnSetting, 0u, 0u}, /* compared with the detector's own value */
};

/* The two voltage values of a fuse word, the first one in the lowest byte. */
constexpr uint32_t voltage_pair(uint32_t fuse_word) noexcept {
    return fuse_word >> 24 | (fuse_word >> 8 & 0xFF00u);
}
constexpr uint32_t clock_pair(const Question &q) noexcept {
    return q.slow_pct << 8 | q.fast_pct;
}
constexpr uint32_t changing_bits(uint32_t offset, const Question &q,
                                 const uint32_t (&fuses)[kCpuFuses]) noexcept {
    switch (offset) {
    case kVoltagePair:
        return voltage_pair(fuses[q.word]);
    case kTemperature:
        return (fuses[q.word] & 0xFFu) << 8;
    case kSharedPair:
        return voltage_pair(fuses[kSharedWord]);
    case kClocks:
        return clock_pair(q);
    case kOwnSetting:
        return kDetectors[q.detector].own_setting;
    default:
        return 0u;
    }
}

/* ---- Looking before writing ---- */

constexpr const char *doubt_in_fuses(const uint32_t (&fuses)[kCpuFuses]) noexcept {
    if ((fuses[0] & 0xFFu) < 2u) return "the factory's program is older than the ranges that we know";
    if (fuses[kSharedWord] == 0u || fuses[kSharedWord] == kAll)
        return "the fuse word for all questions is empty";
    for (const Question &q : kQuestions.at)
        if (fuses[q.word] == 0u || fuses[q.word] == kAll) return "a fuse word is empty";
    return nullptr;
}

/* The preloader can put other words in place of the fuses, and the maker's system would use them. We do not: either they
 * are the same or we stay out of it. */
inline constexpr uint32_t kCopyKnownAddress = 0x5FF00000u, kCopyDistance = 0x60000u;
template <class Region>
const char *doubt_in_copy(const Region &block, const uint32_t (&fuses)[kCpuFuses]) noexcept {
    const uint32_t address = block.rd32(kCopyAddress);
    if (address == 0u) return nullptr;
    if (address != kCopyKnownAddress) return "a second copy of the fuse words is at an unknown address";
    Region copy;
    if (!copy.map(uint64_t{kCopyKnownAddress} + kCopyDistance, (1u + kCpuFuses) * 4u))
        return "the second copy of the fuse words cannot be read";
    const uint32_t head = copy.rd32(0u), words = head >> 8 & 0xFFu;
    if (head >> 24 != 0xA5u || words == 0u || copy.rd32(4u) == 0u)
        return nullptr; /* the maker ignores it too */
    if (words < kCpuFuses) return "the second copy of the fuse words is not complete";
    for (uint32_t n = 0u; n < kCpuFuses; ++n)
        if (copy.rd32(4u + 4u * n) != fuses[n]) return "the second copy of the fuse words differs";
    return nullptr;
}

/* True only if the choice reads back. Without that no register behind it may be touched: it could be another detector's. */
template <class Region> bool is_chosen(const Region &block, uint32_t detector) noexcept {
    return (block.rd32(kChoice) & kChoiceMask) == detector;
}
template <class Region> bool choose(const Region &block, uint32_t detector) noexcept {
    block.wr32(kChoice, kChoiceRest | detector);
    return is_chosen(block, detector);
}
inline constexpr const char *kCannotChoose = "a detector cannot be chosen";

/* Writes nothing but the choice. A detector at work means that somebody else uses the block. */
template <class Region>
const char *look_around(const Region &block, uint32_t (&reported)[kDomains]) noexcept {
    for (uint32_t d = 0u; d < kDomains; ++d) {
        if (!choose(block, d)) return kCannotChoose;
        if ((block.rd32(kMode) & kModeMask) != kModeOff) return "a detector is already in use";
        reported[d] = block.rd32(kReported);
    }
    return nullptr;
}

/* ---- Asking ---- */

inline constexpr uint64_t kAnswerUs = 100000u; /* for one question; the block needs about 1 ms */
inline constexpr uint64_t kAllUs = 950000u;    /* for all of them, so that the call stays below 1 s */
inline constexpr uint32_t kPollUs = 20u, kPauseUs = 200u;

template <class Region> bool clear_events(const Region &block) noexcept {
    block.wr32(kEvents, kAll); /* writing 1 clears */
    return block.rd32(kEvents) == 0u;
}

/* For the detector that is chosen. Does both parts even if the first one fails. */
template <class Region> const char *switch_off(const Region &block) noexcept {
    block.wr32(kMode, kModeOff);
    const bool off = (block.rd32(kMode) & kModeMask) == kModeOff;
    const bool cleared = clear_events(block);
    if (!off) return "a detector does not switch off";
    return cleared ? nullptr : "a detector's events cannot be cleared";
}

template <class Region>
const char *ask_one(const Region &block, const Question &q, const uint32_t (&fuses)[kCpuFuses],
                    uint64_t patience_us, Ends &ends) noexcept {
    if (!choose(block, q.detector)) return kCannotChoose;
    for (const Setting &s : kSettings)
        block.wr32(s.offset, s.value | changing_bits(s.offset, q, fuses));
    /* An old event would pass for the end of this question. */
    if (!clear_events(block)) return "a detector's old events cannot be cleared";
    block.wr32(kMode, kModeCalculate);

    if (!platform::wait_us_until(patience_us, kPollUs,
                                 [&]() noexcept { return (block.rd32(kReports) >> q.detector & 1u) == 0u; }))
        return "a detector does not finish";
    if (!is_chosen(block, q.detector)) return "the choice of the detector changed during a question";
    if (block.rd32(kEvents) != kDone || (block.rd32(kMode) & kModeMask) != kModeCalculate)
        return "a detector reports an error";

    const uint32_t answer = block.rd32(kAnswer); /* before switching off; the upper half means nothing */
    ends = {static_cast<uint8_t>(answer & 0xFFu), static_cast<uint8_t>(answer >> 8 & 0xFFu)};
    if (ends.fast == 0u || ends.slow == 0u || ends.fast < ends.slow)
        return "a detector's answer makes no sense";
    return switch_off(block);
}

template <class Region>
const char *ask_all(const Region &block, const uint32_t (&fuses)[kCpuFuses], Said &heard) noexcept {
    const uint64_t begin = now_usec();
    for (uint32_t i = 0u; i < kQuestionCount; ++i) {
        if (i != 0u) udelay(kPauseUs);
        const uint64_t spent = now_usec() - begin;
        if (spent >= kAllUs) return "the detectors do not finish in time";
        const uint64_t left = kAllUs - spent;
        const Question &q = kQuestions.at[i];
        const char *why = ask_one(block, q, fuses, left < kAnswerUs ? left : kAnswerUs, heard.of[q.word]);
        if (why != nullptr) return why;
    }
    return nullptr;
}

/* All four detectors, also those that were not asked, and all steps, also after a failure. */
template <class Region>
const char *tidy_up(const Region &block, const uint32_t (&reported)[kDomains]) noexcept {
    const char *first = nullptr;
    for (uint32_t d = 0u; d < kDomains; ++d) {
        const char *why = kCannotChoose;
        if (choose(block, d)) {
            why = switch_off(block);
            block.wr32(kReported, reported[d]);
        }
        if (first == nullptr) first = why;
    }
    return first;
}

/* ---- Calculating ---- */

/* The value of a row between the ends of a question: the straight line over the percents, rounded up, and one more. The
 * maker's own rounding can lie one step above a line that is only rounded up, and we must not be below it. */
constexpr uint32_t value_between(const Ends &ends, const Question &q, uint32_t percent) noexcept {
    const uint32_t span = q.fast_pct - q.slow_pct;
    const uint32_t rise = (uint32_t{ends.fast} - ends.slow) * (percent - q.slow_pct);
    const uint32_t value = ends.slow + (rise + span - 1u) / span + 1u;
    return value < ends.fast ? value : ends.fast;
}

/* The first row of each domain that may run in the cold: there the clock driver allows nothing above kCalmMhz. The bus
 * follows the rows of the others. All slower rows may run then too. */
struct ColdRows {
    uint32_t from[kDomains];
};
constexpr ColdRows find_cold_rows() noexcept {
    ColdRows cold = {};
    for (uint32_t d = 0u; d < 3u; ++d)
        while (cold.from[d] < kTableRows - 1u && mhz_of(d, cold.from[d]) > mt6893_clock::kCalmMhz)
            ++cold.from[d];
    const uint32_t faster = cold.from[1] < cold.from[2] ? cold.from[1] : cold.from[2];
    cold.from[3] = mt6893_clock_start::bus_row(16u + cold.from[0], faster, mt6893_clock_start::kHighestSteps);
    return cold;
}
inline constexpr ColdRows kCold = find_cold_rows();

constexpr bool too_low(uint32_t value, uint32_t domain, uint32_t row) noexcept {
    return kBlockZero + value + kLeastAdded + kMostBelowMaker < kStock.steps[domain][row];
}

} // namespace inner

template <class Region>
const char *ask_block(const Region &block, const uint32_t (&fuses)[mt6893_safety::kCpuFuses],
                      Said &said) noexcept {
    using namespace inner;
    said = {}; /* make_volts() refuses this, should a caller overlook the reason */
    if (const char *why = doubt_in_fuses(fuses)) return why;
    if (const char *why = doubt_in_copy(block, fuses)) return why;

    const uint32_t choice = block.rd32(kChoice);
    uint32_t reported[kDomains] = {};
    Said heard = {};
    const char *why = look_around(block, reported);
    if (why == nullptr) {
        why = ask_all(block, fuses, heard);
        const char *untidy = tidy_up(block, reported);
        if (why == nullptr) why = untidy;
    }
    block.wr32(kChoice, choice);
    if (!is_chosen(block, choice & kChoiceMask) && why == nullptr)
        why = "the old choice of a detector does not come back";
    if (why == nullptr) said = heard;
    return why;
}

constexpr const char *make_volts(const Said &said, mt6893_clock_start::Volts &out) noexcept {
    using namespace inner;
    uint32_t value[kDomains][kTableRows] = {};
    for (const Question &q : kQuestions.at) {
        const Ends &ends = said.of[q.word];
        const uint32_t d = q.detector;
        if (ends.fast == 0u || ends.slow == 0u) return "the block gave no value for a clock";
        if (ends.fast < ends.slow) return "a slower clock would need more than a faster one";
        if (kBlockZero + ends.fast > kStock.steps[d][q.first] + kMostAboveMaker ||
            kBlockZero + ends.slow > kStock.steps[d][q.last] + kMostAboveMaker)
            return "an answer is far above the maker's voltage";
        value[d][q.first] = ends.fast;
        value[d][q.last] = ends.slow;
        for (uint32_t row = q.first + 1u; row < q.last; ++row)
            value[d][row] = value_between(ends, q, percent_of(d, row));
        /* Before the A78's last row is raised: an answer that is far too low is a doubt there as well. */
        for (uint32_t row = q.first; row <= q.last; ++row)
            if (too_low(value[d][row], d, row)) return "a voltage would be far below the maker's";
    }

    Volts made = {};
    bool gained = false;
    for (uint32_t d = 0u; d < kDomains; ++d) {
        uint32_t slower = kLowest; /* the row below this one, or the lowest voltage of all */
        for (uint32_t row = kTableRows; row-- != 0u;) {
            uint32_t v = value[d][row];
            if (follows_row_above(d, row) && v < value[d][row - 1u]) v = value[d][row - 1u];
            uint32_t steps = kBlockZero + v + (row >= kCold.from[d] ? kAddedCold : kLeastAdded);
            if (steps < slower) steps = slower;
            /* Last, so that nothing exceeds it. The maker's voltages fall from row to row, so the order stays. */
            if (steps > kStock.steps[d][row]) steps = kStock.steps[d][row];
            made.steps[d][row] = static_cast<uint8_t>(steps);
            gained = gained || steps < kStock.steps[d][row];
            slower = steps;
        }
    }
    if (!gained) return "nothing gained";
    out = made;
    return nullptr;
}

/* To compare two starts without showing a voltage. To redo it: write down the 18 ends by fuse word, 1 2 4 5 8 9 10 11 12, for
 * each word the fast end and then the slow one. Begin with n = 0. For each number x in turn: n = (n * 1000003 + x) modulo
 * 2147483647. The result is n + 1, from 1 to 0x7FFFFFFF. The modulus is a prime, so a single changed end, or two different
 * ends that change places, always give another number. */
constexpr uint32_t number_of(const Said &said) noexcept {
    constexpr uint32_t kWords[] = {1u, 2u, 4u, 5u, 8u, 9u, 10u, 11u, 12u};
    static_assert(sizeof(kWords) / sizeof(kWords[0]) == inner::kQuestionCount);
    uint64_t n = 0u;
    for (const uint32_t word : kWords) {
        n = (n * 1000003u + said.of[word].fast) % 2147483647u;
        n = (n * 1000003u + said.of[word].slow) % 2147483647u;
    }
    return static_cast<uint32_t>(n) + 1u;
}

namespace inner {

/* ---- After Linux: compare only, not one write ---- */

inline constexpr uint32_t kLinuxLowest = 88u;
inline constexpr uint32_t kLinuxAdds[] = {0u, 3u, 8u}; /* for the whole domain, by temperature */

struct LinuxTable {
    uint32_t steps[kDomains][kTableRows];
};
/* With 8 steps added Linux lets a row go 8 above the maker's voltage. */
constexpr uint32_t linux_most(uint32_t domain, uint32_t row, uint32_t added) noexcept {
    return kStock.steps[domain][row] + (added == 8u ? 8u : 0u);
}

struct LastQuestion {
    const Question *q; /* null: no answer to be had */
    Ends ends;
};

/* Fuse words shine through some registers: only the bits that do not depend on them are printed. */
template <class Region> bool settings_fit(const Region &block, LastQuestion &last) noexcept {
    const uint32_t choice = block.rd32(kChoice), d = choice & kChoiceMask;
    bool fits = true;
    const auto check = [&](uint32_t offset, uint32_t found, uint32_t ours) noexcept {
        if (found == ours) return;
        klog("[MT6893-CPU] COMPARE: setting 0x%x is 0x%x, ours is 0x%x\n", offset, found, ours);
        fits = false;
    };
    if (d >= kDomains) {
        klog("[MT6893-CPU] COMPARE: detector %u is chosen, which we do not know\n", d);
        return false;
    }
    klog("[MT6893-CPU] COMPARE: detector %u (%s) is chosen, 0x%x is 0x%x\n", d, kDetectors[d].name, kMode,
         block.rd32(kMode));
    /* Linux gives these two their old values back, so they say nothing about its settings. */
    klog("[MT6893-CPU] COMPARE: for information: 0x%x is 0x%x, 0x%x is 0x%x\n", kChoice, choice, kReported,
         block.rd32(kReported));
    for (const Setting &s : kSettings)
        if (s.fixed != 0u) check(s.offset, block.rd32(s.offset) & s.fixed, s.value);
    check(kOwnSetting, block.rd32(kOwnSetting), kDetectors[d].own_setting);

    const uint32_t clocks = block.rd32(kClocks), answer = block.rd32(kAnswer);
    for (const Question &q : kQuestions.at)
        if (q.detector == d && clock_pair(q) == clocks) last.q = &q;
    if (last.q == nullptr) {
        klog("[MT6893-CPU] COMPARE: the last question, clocks 0x%x, is none of ours\n", clocks);
    } else if ((answer & 0xFFFFu) == 0u) {
        klog("[MT6893-CPU] COMPARE: the last question has no answer any more\n");
        last.q = nullptr;
    } else {
        last.ends = {static_cast<uint8_t>(answer & 0xFFu), static_cast<uint8_t>(answer >> 8 & 0xFFu)};
    }
    return fits;
}

/* Would Linux, adding this much, show the answer as it stands in its table? */
constexpr bool answer_fits(const LastQuestion &last, const LinuxTable &table, uint32_t added) noexcept {
    const Question &q = *last.q;
    const uint32_t d = q.detector;
    const uint32_t next = q.last + 1u < kTableRows ? table.steps[d][q.last + 1u] : 0u;
    const auto shown = [&](uint32_t value, uint32_t row) noexcept {
        uint32_t steps = kBlockZero + value + added;
        if (steps < kLinuxLowest) steps = kLinuxLowest;
        if (steps > linux_most(d, row, added)) steps = linux_most(d, row, added);
        return steps < next ? next : steps; /* never below a slower row */
    };
    if (table.steps[d][q.first] != shown(last.ends.fast, q.first)) return false;
    const uint32_t slow = shown(last.ends.slow, q.last);
    /* The A78's last row shows the row above it, which can only be higher. */
    return follows_row_above(d, q.last) ? table.steps[d][q.last] >= slow : table.steps[d][q.last] == slow;
}

/* What Linux does to every table, whatever the answers were. `above`: how far a row may exceed the maker's voltage. */
inline bool shape_fits(const LinuxTable &table, uint32_t above) noexcept {
    bool fits = true;
    for (uint32_t d = 0u; d < kDomains; ++d)
        for (uint32_t row = 0u; row < kTableRows; ++row) {
            const uint32_t steps = table.steps[d][row];
            const char *what = nullptr;
            if (steps < kLinuxLowest)
                what = "is below Linux's lowest voltage";
            else if (steps > kStock.steps[d][row] + above)
                what = "is above Linux's highest voltage";
            else if (row != kTableRows - 1u && steps < table.steps[d][row + 1u])
                what = "is lower than the next slower one";
            else if (follows_row_above(d, row) && steps != table.steps[d][row - 1u])
                what = "is not like the row above it";
            if (what == nullptr) continue;
            klog("[MT6893-CPU] COMPARE: %s row %u %s\n", kDetectors[d].name, row, what);
            fits = false;
        }
    return fits;
}

/* Takes the two ends of a question from Linux's table and sees whether our rows between them suit Linux's. `ends` stays 0 if
 * the table shows none. */
inline bool line_fits(const Question &q, const LinuxTable &table, uint32_t added, Ends &ends) noexcept {
    const uint32_t d = q.detector;
    const uint32_t (&steps)[kTableRows] = table.steps[d];
    const bool hidden = follows_row_above(d, q.last);
    const uint32_t end_row = hidden ? q.last - 1u : q.last, zero = kBlockZero + added;
    if (steps[end_row] <= zero || steps[q.first] < steps[end_row] || steps[q.first] - zero > 0xFFu)
        return true; /* shape_fits() has named it */
    ends = {static_cast<uint8_t>(steps[q.first] - zero), static_cast<uint8_t>(steps[end_row] - zero)};

    if (steps[q.first] >= linux_most(d, q.first, added) || steps[end_row] >= linux_most(d, end_row, added)) {
        klog("[MT6893-CPU] COMPARE: %s rows %u to %u: an end is at the upper limit, not checked\n",
             kDetectors[d].name, q.first, q.last);
        return true;
    }
    /* A slow end that Linux raised makes our line too high, never too low. */
    const bool raised = hidden || steps[end_row] <= kLinuxLowest ||
                        (q.last + 1u < kTableRows && steps[end_row] == steps[q.last + 1u]);
    bool fits = true;
    for (uint32_t row = q.first + 1u; row < q.last; ++row) {
        const uint32_t ours = zero + value_between(ends, q, percent_of(d, row));
        const bool limited = steps[row] >= linux_most(d, row, added);
        const bool low = ours < steps[row], high = !raised && !limited && ours > steps[row] + 2u;
        if (!low && !high) continue;
        klog("[MT6893-CPU] COMPARE: %s row %u: our line is too %s, %u steps and Linux %u\n",
             kDetectors[d].name, row, low ? "low" : "high", ours, steps[row]);
        fits = false;
    }
    return fits;
}

constexpr uint32_t millivolts(uint32_t steps) noexcept {
    return steps * 25u / 4u;
}

inline void show_side_by_side(const LinuxTable &table, const Volts &ours) noexcept {
    klog("[MT6893-CPU] COMPARE: Linux / ours in mV, fractions cut off\n");
    for (uint32_t d = 0u; d < kDomains; ++d)
        for (uint32_t row = 0u; row < kTableRows; row += 4u) {
            const auto theirs = [&](uint32_t n) noexcept { return millivolts(table.steps[d][row + n]); };
            const auto own = [&](uint32_t n) noexcept { return millivolts(ours.steps[d][row + n]); };
            klog("[MT6893-CPU] COMPARE: %s from row %u: %u/%u %u/%u %u/%u %u/%u\n", kDetectors[d].name, row,
                 theirs(0u), own(0u), theirs(1u), own(1u), theirs(2u), own(2u), theirs(3u), own(3u));
        }
}

} // namespace inner

template <class Region>
bool compare_with_linux(
    const Region *block,
    const uint32_t (&rows)[mt6893_clock_start::kDomains][mt6893_clock_start::kTableRows]) noexcept {
    using namespace inner;
    bool clocks_fit = true;
    LinuxTable table = {};
    for (uint32_t d = 0u; d < kDomains; ++d)
        for (uint32_t row = 0u; row < kTableRows; ++row) {
            table.steps[d][row] = rows[d][row] >> 16;
            const uint32_t mhz = rows[d][row] & 0xFFFFu;
            if (mhz == mhz_of(d, row)) continue;
            klog("[MT6893-CPU] COMPARE: %s row %u has a clock of %u MHz, ours %u\n", kDetectors[d].name, row,
                 mhz, mhz_of(d, row));
            clocks_fit = false;
        }

    LastQuestion last = {};
    bool fits = true;
    if (block != nullptr)
        fits = settings_fit(*block, last);
    else
        klog("[MT6893-CPU] COMPARE: the block cannot be read\n");
    if (!clocks_fit) {
        klog("[MT6893-CPU] COMPARE: other clocks, so the voltages are not compared\n");
        return false;
    }

    /* If several additions fit, because rows are at a limit, the smallest: it stands for the highest values. */
    uint32_t added = 0u, above = 8u, fitting = 0u;
    if (last.q == nullptr) {
        klog("[MT6893-CPU] COMPARE: no answer to go by, 0 steps added by Linux are assumed\n");
    } else {
        for (const uint32_t t : kLinuxAdds)
            if (answer_fits(last, table, t) && fitting++ == 0u) added = t;
        if (fitting == 0u) {
            klog("[MT6893-CPU] COMPARE: the answer to question %u does not fit Linux's table\n",
                 last.q->word);
            fits = false;
        } else {
            klog("[MT6893-CPU] COMPARE: the answer to question %u fits with %u steps added by Linux%s\n",
                 last.q->word, added, fitting == 1u ? "" : ", but not only with them");
            if (fitting == 1u && added != 8u) above = 0u;
        }
    }

    if (!shape_fits(table, above)) fits = false;
    Said shown = {};
    for (const Question &q : kQuestions.at)
        if (!line_fits(q, table, added, shown.of[q.word])) fits = false;

    Volts ours = kStock;
    if (const char *why = make_volts(shown, ours))
        klog("[MT6893-CPU] COMPARE: from Linux's ends ours are the maker's: %s\n", why);
    show_side_by_side(table, ours);
    klog("[MT6893-CPU] COMPARE: %s\n",
         fits ? "nothing contradicts Linux" : "something contradicts Linux, see above");
    return fits;
}

} // namespace malum::mt6893_voltage
