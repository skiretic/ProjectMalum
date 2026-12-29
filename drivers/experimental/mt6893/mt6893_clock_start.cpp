/* The clock firmware's start on the Retroid Pocket 4 Pro, when macOS comes right after the bootloader.
 *
 * The first bootloader loads the firmware (MCUPM) and lets it run, but without a table it changes no clock: the A55 stay at
 * 1791 MHz and the A78 at 730. The table and seven messages set it going, once between two resets. From then on it alone
 * changes clocks and supplies, and mt6893_clock.cpp asks it for rows, as after Linux.
 *
 * Here and not in the loader: the ways to both power chips, the temperature watch and the log exist here already, and Linux
 * does it at the same point, with all cores running.
 *
 * Nothing here writes to a power chip. Up to the message "start" every doubt ends it, with the clocks as they were. The
 * addresses, the order and the answers are what was seen on the device in some 60 starts of Linux. */

#include <stddef.h>
#include <stdint.h>

#include "../../../boards/experimental/retroid-pocket-4-pro/boot/cores.h"
#include "malum_platform.hpp"
#include "mt6893_clock_start.hpp"
#include "mt6893_gpu_power.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_safety.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_clock_start {
namespace {

using mt6893_gpu::Block;

constexpr uint32_t kChipClass = 0x10u; /* the one that kTable is for */
constexpr uint32_t kClusters = 3u, kSlowest = kTableRows - 1u;

/* The SRAM. The part from kData on is the firmware's, and starts out as zeros. */
constexpr size_t kSramBytes = 0x1400u;
constexpr uint32_t kTables = 0x10u, kTablesEnd = 0x250u, kData = 0x2A0u;
constexpr uint32_t kNoScheduler = 0x2BCu, kRowLimits = 0x320u, kBusTable = 0xFA0u;
constexpr uint32_t kGuardAt[] = {0u, 4u, 8u, 12u, kData};
constexpr uint32_t kGuard[] = {0x55AA55AAu, 0xAA55AA55u, 0x55AA55AAu, 0xAA55AA55u, 0x55AA55AAu};

/* The mailboxes. A bit for each: 0 asks whether the firmware lives, 1 is for the clocks. */
constexpr uint64_t kBellsPhys = 0x10300000ULL, kBoxesPhys = 0x1031F000ULL;
constexpr size_t kBlock = 0x1000u;
constexpr uint32_t kRing = 0x154u, kNotTaken = 0x150u, kAnswered = 0x078u, kAnswerSeen = 0x074u;
constexpr uint32_t box(uint32_t n) noexcept {
    return 0xCE0u + 0xA0u * n;
}
constexpr uint32_t kAnswer = 0x50u;
constexpr uint32_t kLife = 0u, kClocks = 1u;
constexpr uint32_t kAreYouThere = 0xDEADu, kTableIsThere = 0u, kStart = 1u, kSuppliesAre = 10u;
/* The firmware answers within 2 ms. Only the start may take longer: after it there is no way back. */
constexpr uint32_t kAnswerMs = 500u, kStartMs = 2000u, kRowMs = 500u;

/* The two supplies of the cores, in 10 uV as the firmware wants them. 0: both A78 clusters, 1: the A55 and the bus. */
struct Supplies {
    uint32_t core[2], memory[2], memory_set[2];
};
constexpr uint32_t kStep = 625u;
constexpr uint32_t kSupplyOf[kDomains] = {1u, 0u, 0u, 1u};
constexpr uint32_t kCoreRegister[2] = {6u << 24 | 0x1449u, 7u << 24 | 0x144Du}; /* chip, register */
constexpr uint16_t kMemorySet[2] = {0x1B44u, 0x1B46u}, kMemoryNow[2] = {0x1E90u, 0x1EB0u};
/* The bootloader leaves 650 and 750 mV on the first, 1000 and 1000 on the second. 750 is right there: 850 is a limit for
 * changing the supply by hand, which nobody does. */
constexpr uint32_t kCoreLeast = 60000u, kMemoryLeast = 75000u, kMost = kHighestSteps * kStep;
constexpr uint32_t kMemoryAbove = 25000u;
/* The firmware has been seen up to 37.5 mV below its table. */
constexpr uint32_t kBelowTable = 5000u;

struct State {
    MmioRegion sram, bells, boxes, spmi, infra, top;
    Outcome outcome;
    const char *why;
    uint32_t most;            /* steps */
    uint32_t rows[kClusters]; /* to begin with */
} g;

uint32_t argument(const char *name, uint32_t fallback) noexcept {
    int value = 0;
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) ? static_cast<uint32_t>(value) : fallback;
}

template <class Pred> bool wait_ms(uint32_t ms, Pred done) noexcept {
    const uint64_t from = now_usec();
    while (!done()) {
        if (now_usec() - from >= ms * 1000ULL) return done();
        kpi_IOSleep(1u);
    }
    return true;
}

/* The supplies */

bool spmi_state(uint32_t wanted) noexcept {
    return platform::wait_us_until(
        10000u, 2u, [=] { return mt6893_gpu::pmic_state(g.spmi.rd32(mt6893_gpu::kPmicState)) == wanted; });
}
/* One command, never repeated: a second one stops this bus. */
bool read_core_supply(uint32_t supply, uint32_t &value) noexcept {
    if (!spmi_state(mt6893_gpu::kPmicIdle)) return false;
    g.spmi.wr32(mt6893_gpu::kPmicCommand, 3u << 30 | kCoreRegister[supply]);
    if (!spmi_state(mt6893_gpu::kPmicHasData)) return false;
    value = (g.spmi.rd32(mt6893_gpu::kPmicReadData) & 0xFFu) * kStep;
    g.spmi.wr32(mt6893_gpu::kPmicDone, 1u);
    return true;
}
constexpr uint32_t memory_supply(uint32_t code) noexcept {
    return 50000u + (code & 0x7Fu) * kStep;
}

const char *read_supplies(Supplies &s) noexcept {
    s = {};
    for (uint32_t i = 0u; i < 2u; ++i)
        if (!read_core_supply(i, s.core[i])) return "the cores' power chip does not answer";
    mt6893_pmic::Session chip(1000u);
    uint16_t id = 0u;
    if (!chip.ready() || !chip.read(mt6893_gpu::kMainPmicId, id))
        return "the main power chip does not answer";
    if (id < mt6893_gpu::kMainPmicIdP || id == 0xFFFFu) return "another main power chip";
    for (uint32_t i = 0u; i < 2u; ++i) {
        uint16_t set = 0u, now = 0u;
        if (!chip.read(kMemorySet[i], set) || !chip.read(kMemoryNow[i], now))
            return "the main power chip does not answer";
        s.memory_set[i] = memory_supply(set);
        s.memory[i] = memory_supply(now >> 8);
    }
    return nullptr;
}

void print(const char *when, const Supplies &s) noexcept {
    klog("[MT6893-CPU] supplies %s: A78 %u mV, their memory %u (set to %u); A55 %u mV, their memory %u (set "
         "to %u)\n",
         when, s.core[0] / 100u, s.memory[0] / 100u, s.memory_set[0] / 100u, s.core[1] / 100u,
         s.memory[1] / 100u, s.memory_set[1] / 100u);
}

const char *judge(const Supplies &s) noexcept {
    for (uint32_t i = 0u; i < 2u; ++i) {
        if (s.core[i] < kCoreLeast || s.core[i] > kMost) return "a supply of the cores is out of range";
        if (s.memory[i] < kMemoryLeast || s.memory[i] > kMost) return "a memory's supply is out of range";
        if (s.memory[i] != s.memory_set[i]) return "a memory's supply is not what it is set to";
        if (s.memory[i] < s.core[i] || s.memory[i] - s.core[i] > kMemoryAbove)
            return "the supplies of cores and memories do not fit together";
    }
    return nullptr;
}

/* With the firmware at `rows`. */
const char *judge_rows(const Supplies &s, const uint32_t (&rows)[kClusters]) noexcept {
    if (const char *wrong = judge(s)) return wrong;
    for (uint32_t i = 0u; i < 2u; ++i)
        if (s.core[i] > g.most * kStep) return "a supply is above the limit";
    for (uint32_t c = 0u; c < kClusters; ++c)
        if (s.core[kSupplyOf[c]] + kBelowTable < (kTable[c][rows[c]] >> 16) * kStep)
            return "a supply is too low for its row";
    return nullptr;
}
/* On the way down the supplies follow the clocks, so they get a moment. */
const char *judge_at(const uint32_t (&rows)[kClusters], const char *when) noexcept {
    Supplies s;
    const char *wrong = nullptr;
    for (uint32_t look = 0u; look < 20u; ++look) {
        if (look != 0u) kpi_IOSleep(5u);
        if ((wrong = read_supplies(s)) != nullptr)
            return wrong; /* a chip that does not answer is not asked again */
        if ((wrong = judge_rows(s, rows)) == nullptr) break;
    }
    print(when, s);
    return wrong;
}

/* The messages */

const char *send(uint32_t to, const uint32_t (&message)[4], uint32_t (&answer)[4], uint32_t ms) noexcept {
    const uint32_t bit = 1u << to;
    if (!wait_ms(kAnswerMs, [=] { return (g.bells.rd32(kNotTaken) & bit) == 0u; }))
        return "the firmware does not take its messages";
    if ((g.bells.rd32(kAnswered) & bit) != 0u) return "an answer is there before the question";
    for (uint32_t i = 0u; i < 4u; ++i)
        g.boxes.wr32(box(to) + 4u * i, message[i]);
    platform::dsb_sy();
    g.bells.wr32(kRing, bit);
    if (!wait_ms(ms, [=] { return (g.bells.rd32(kAnswered) & bit) != 0u; }))
        return "the firmware does not answer";
    for (uint32_t i = 0u; i < 4u; ++i)
        answer[i] = g.boxes.rd32(box(to) + kAnswer + 4u * i);
    g.bells.wr32(kAnswerSeen, bit);
    return nullptr;
}

/* The firmware repeats the message behind a zero. Linux does not look at it; anything else has never been seen. */
const char *tell(uint32_t what, uint32_t a, uint32_t b, uint32_t c) noexcept {
    uint32_t answer[4] = {};
    if (const char *wrong = send(kClocks, {what, a, b, c}, answer, kAnswerMs)) return wrong;
    if (answer[0] == 0u && answer[1] == what && answer[2] == a && answer[3] == b) return nullptr;
    klog("[MT6893-CPU] message %u (%u, %u, %u), answer %#x %#x %#x %#x\n", what, a, b, c, answer[0],
         answer[1], answer[2], answer[3]);
    return "the firmware refuses a message";
}

/* The table */

uint32_t right_guards() noexcept {
    uint32_t right = 0u;
    for (uint32_t i = 0u; i < 5u; ++i)
        right += g.sram.rd32(kGuardAt[i]) == kGuard[i] ? 1u : 0u;
    return right;
}
/* What the bootloader leaves is noise. Anything else means that somebody was here, or that this is not the memory. */
const char *is_noise() noexcept {
    if (right_guards() != 0u) return "somebody has written a table, or a part of one";
    const uint32_t first = g.sram.rd32(kTables);
    for (uint32_t at = kTables; at < kTablesEnd; at += 4u)
        if (g.sram.rd32(at) != first) return nullptr;
    return "the memory reads the same everywhere";
}

/* Calls f(offset, word) for the whole table: 36 words for each domain, then the bus's rows, a byte each. */
template <class F> bool each_table_word(F f) noexcept {
    for (uint32_t d = 0u; d < kDomains; ++d)
        for (uint32_t i = 0u; i < 36u; ++i) {
            const uint32_t row = i - kTableRows;
            const uint32_t divider = row < kDivider[d][0] ? 1u : row < kDivider[d][1] ? 2u : 4u;
            const uint32_t word = i < kTableRows         ? kTable[d][i]
                                  : i < 2u * kTableRows  ? 1u << 16 | divider
                                  : i == 2u * kTableRows ? ~0u
                                                         : 0u;
            if (!f(kTables + 0x90u * d + 4u * i, word)) return false;
        }
    for (uint32_t line = 0u; line < 32u; ++line)
        for (uint32_t i = 0u; i < 4u; ++i) {
            uint32_t word = 0u;
            for (uint32_t b = 0u; b < 4u; ++b)
                word |= static_cast<uint32_t>(kBusRows[line] >> (60u - 4u * (4u * i + b)) & 15u) << 8u * b;
            if (!f(kBusTable + 16u * line + 4u * i, word)) return false;
        }
    return true;
}

void write_table() noexcept {
    for (uint32_t at = kData; at < kSramBytes; at += 4u)
        g.sram.wr32(at, 0u);
    for (uint32_t c = 0u; c < kClusters; ++c) {
        g.sram.wr32(kRowLimits + 4u * c, kSlowest); /* from row 0 to the slowest */
        g.sram.wr32(CLOCK_WANTED(c), kSlowest);     /* the zeros would ask for the fastest */
    }
    (void)each_table_word([](uint32_t at, uint32_t word) {
        g.sram.wr32(at, word);
        return true;
    });
    for (uint32_t i = 0u; i < 5u; ++i)
        g.sram.wr32(kGuardAt[i], kGuard[i]);
    platform::dsb_sy();
}

bool table_is_right() noexcept {
    if (right_guards() != 5u) return false;
    for (uint32_t c = 0u; c < kClusters; ++c)
        if (g.sram.rd32(CLOCK_WANTED(c)) != kSlowest) return false;
    return each_table_word([](uint32_t at, uint32_t word) { return g.sram.rd32(at) == word; });
}

const char *ask_and_wait(const uint32_t (&rows)[kClusters]) noexcept {
    for (uint32_t c = 0u; c < kClusters; ++c)
        g.sram.wr32(CLOCK_WANTED(c), rows[c]);
    platform::dsb_sy();
    for (uint32_t c = 0u; c < kClusters; ++c)
        if (!wait_ms(kRowMs, [&] { return g.sram.rd32(CLOCK_NOW(c)) == rows[c]; }))
            return "a cluster does not follow";
    return nullptr;
}

/* The start */

/* Writes nothing, except that a power chip is read through a mailbox of its own. */
const char *look_first(uint64_t limits, Supplies &s) noexcept {
    if (mt6893_safety::chip_class() != kChipClass) return "the table is not for this chip";
    const uint32_t mv = argument("malum_cpu_mv", kUsualMv);
    if (mv < kLeastMv || mv > kMostMv) return "malum_cpu_mv is out of range";
    g.most = mv * 100u / kStep;
    for (uint32_t c = 0u; c < kClusters; ++c) {
        const uint32_t mhz = static_cast<uint32_t>(limits >> 16u * c) & 0xFFFFu;
        uint32_t row = 0u;
        while (row < kSlowest && ((kTable[c][row] & 0xFFFFu) > mhz || kTable[c][row] >> 16 > g.most))
            ++row;
        if ((kTable[c][row] & 0xFFFFu) > mhz) return "the image names no clock to begin with (pack.py --mhz)";
        g.rows[c] = row;
    }
    if (!g.bells.map(kBellsPhys, kBlock) || !g.boxes.map(kBoxesPhys, kBlock) ||
        !g.spmi.map(mt6893_gpu::kBlockPhys[static_cast<size_t>(Block::Spmi)], kBlock) ||
        !g.infra.map(mt6893_gpu::kBlockPhys[static_cast<size_t>(Block::Infra)], kBlock) ||
        !g.top.map(mt6893_gpu::kBlockPhys[static_cast<size_t>(Block::Topckgen)], kBlock))
        return "no memory for the registers";
    if (const char *wrong = is_noise()) return wrong;
    /* A read from a block without a clock can hang the bus. */
    if ((g.infra.rd32(mt6893_gpu::kPmicGateStatus) & mt6893_gpu::kPmicGates) != 0u ||
        (g.top.rd32(mt6893_gpu::kPwrapMux) & mt6893_gpu::kPwrapMuxGate) != 0u ||
        (g.top.rd32(mt6893_gpu::kSpmiMux) & mt6893_gpu::kSpmiMuxGate) != 0u)
        return "the way to a power chip has no clock";
    if (const char *wrong = read_supplies(s)) return wrong;
    print("from the bootloader", s);
    return judge(s);
}

const char *prepare_firmware(const Supplies &s) noexcept {
    uint32_t answer[4] = {};
    if (const char *wrong = send(kLife, {kAreYouThere, 0u, 0u, 0u}, answer, kAnswerMs)) return wrong;
    if (answer[0] == 0u) return "the firmware says that it does not run";
    write_table();
    if (!table_is_right()) return "the table does not read back";
    if (const char *wrong = tell(kTableIsThere, 0u, 0u, 0u)) return wrong;
    for (uint32_t d = 0u; d < kDomains; ++d)
        if (const char *wrong = tell(kSuppliesAre, d, s.core[kSupplyOf[d]], s.memory[kSupplyOf[d]]))
            return wrong;
    if (!table_is_right()) return "the table has changed";
    Supplies again;
    if (const char *wrong = read_supplies(again)) return wrong;
    for (uint32_t i = 0u; i < 2u; ++i)
        if (again.core[i] != s.core[i] || again.memory[i] != s.memory[i] ||
            again.memory_set[i] != s.memory_set[i])
            return "the supplies have changed meanwhile";
    return nullptr;
}

void mark_clusters(uint32_t mark) noexcept {
    for (uint32_t c = 0u; c < kClusters; ++c)
        g.sram.wr32(CLOCK_POWER(c), mark);
    platform::dsb_sy();
}

/* From here on the firmware has the clocks and the supplies. */
const char *start_firmware() noexcept {
    constexpr uint32_t slowest[kClusters] = {kSlowest, kSlowest, kSlowest};
    uint32_t answer[4] = {};
    const char *wrong = send(kClocks, {kStart, 0u, 0u, 0u}, answer, kStartMs);
    if (!wrong) {
        g.sram.wr32(kNoScheduler, 1u); /* rows come only from CLOCK_WANTED */
        if (!table_is_right()) wrong = "the table has changed";
    }
    if (!wrong) {
        mark_clusters(CLOCK_ON);
        for (uint32_t c = 0u; !wrong && c < kClusters; ++c)
            if (!wait_ms(kRowMs, [=] {
                    return g.sram.rd32(CLOCK_POWER(c)) == 0u && g.sram.rd32(CLOCK_NOW(c)) == kSlowest;
                }))
                wrong = "a cluster does not come to its slowest row";
    }
    if (wrong) {
        mark_clusters(CLOCK_OFF); /* as Linux does: it then changes nothing for them */
        return wrong;
    }
    wrong = judge_at(slowest, "at the slowest rows");
    if (!wrong) wrong = ask_and_wait(g.rows);
    if (!wrong) wrong = judge_at(g.rows, "at the first rows");
    if (wrong) (void)ask_and_wait(slowest);
    /* Its log announces itself here too. Nobody reads it, and it does not wait for that. */
    if ((g.bells.rd32(kAnswered) & 1u << kClocks) != 0u) g.bells.wr32(kAnswerSeen, 1u << kClocks);
    return wrong;
}

void end(Outcome outcome, const char *why) noexcept {
    g.outcome = outcome;
    g.why = why;
    klog("[MT6893-CPU] the clock firmware was %s: %s\n",
         outcome == Outcome::Refused ? "left alone, the clocks are the bootloader's"
                                     : "started, but is NOT USED",
         why);
}

} // namespace

Outcome outcome() noexcept {
    return g.outcome;
}
const char *why() noexcept {
    return g.why;
}
uint32_t most_steps() noexcept {
    return g.most;
}

void run() noexcept {
    if (argument("malum_cpu", 0u) != 1u || !mt6893_safety::from_bootloader()) return;
    MmioRegion page;
    if (!page.map(CORES_PA, kBlock) || page.rd64(8u * CH_MAGIC) != CORES_MAGIC) return;
    const uint64_t sram = page.rd64(8u * CH_CSRAM_PA);
    if (sram == 0u || !g.sram.map(sram, kSramBytes)) return;
    if (right_guards() == 5u) return; /* Linux's table: mt6893_clock.cpp looks at it as ever */
    Supplies before;
    if (const char *wrong = look_first(page.rd64(8u * CH_MHZ), before)) return end(Outcome::Refused, wrong);
    if (const char *wrong = prepare_firmware(before)) {
        /* It was never told to start. Nobody shall take the table for Linux's. */
        for (uint32_t i = 0u; right_guards() != 0u && i < 5u; ++i)
            g.sram.wr32(kGuardAt[i], 0u);
        return end(Outcome::Refused, wrong);
    }
    if (const char *wrong = start_firmware()) return end(Outcome::Failed, wrong);
    g.outcome = Outcome::Started;
    klog("[MT6893-CPU] the clock firmware was started without Linux: %u %u %u MHz, no row above %u mV\n",
         kTable[0][g.rows[0]] & 0xFFFFu, kTable[1][g.rows[1]] & 0xFFFFu, kTable[2][g.rows[2]] & 0xFFFFu,
         g.most * kStep / 100u);
}

} // namespace malum::mt6893_clock_start
