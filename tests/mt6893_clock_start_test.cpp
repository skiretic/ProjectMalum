/* Host test of the clock firmware's start without Linux: the real mt6893_clock_start.cpp, and mt6893_clock.cpp after it, against a
 * model of the firmware, its memory and both power chips. The model's answers and times are those of the device under Linux.
 * With an argument, the memory after a good start is written to that file. */
#include <algorithm>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "vma2_kpi.hpp"

static int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, #cond, model::g_case);         \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace model {
const char *g_case = "";
uint32_t read(uint64_t pa);
void write(uint64_t pa, uint32_t v);
void note(uint64_t pa, uint64_t v);
} // namespace model

namespace malum {
struct FakeMmio {
    uint64_t base = 0u;
    size_t size = 0u;
    bool map(uint64_t pa, size_t bytes) {
        base = pa;
        size = bytes;
        return true;
    }
    uint32_t rd32(uint32_t off) const {
        CHECK(base != 0u && off + 4u <= size && off % 4u == 0u);
        return model::read(base + off);
    }
    uint64_t rd64(uint32_t off) const { return rd32(off) | static_cast<uint64_t>(rd32(off + 4u)) << 32; }
    void wr32(uint32_t off, uint32_t v) const {
        CHECK(base != 0u && off + 4u <= size && off % 4u == 0u);
        model::write(base + off, v);
    }
    void wr64(uint32_t off, uint64_t v) const { model::note(base + off, v); }
};
} // namespace malum
#define MALUM_HOST_TEST 1
#include "malum_platform.hpp"
#define MmioRegion FakeMmio
#include "../drivers/experimental/mt6893/mt6893_clock_start.cpp"
#include "../drivers/experimental/mt6893/mt6893_clock.cpp"
void malum::mt6893_backlight::panicked() noexcept {}

using namespace malum;
namespace clk = malum::mt6893_clock;
namespace begin = malum::mt6893_clock_start;
namespace safety = malum::mt6893_safety;
using begin::Outcome;

namespace model {
constexpr uint64_t kSram = 0x11BC00u, kSramEnd = kSram + 0x1400u;
constexpr uint64_t kBells = 0x10300000u, kBoxes = 0x1031FCE0u, kSpmi = 0x10027000u;
constexpr uint64_t kPage = CORES_PA;

std::map<uint64_t, uint32_t> g_regs;
uint64_t g_now_us;
std::string g_log, g_args;
bool g_bootloader, g_up;
uint32_t g_class, g_sram_writes, g_accesses;
void (*g_thread)(void *);
std::function<bool()> g_every;
std::jmp_buf g_out;
std::vector<uint32_t> g_messages; /* to the clocks' mailbox: the first words */

/* The firmware. */
struct Firmware {
    uint32_t silent_from = ~0u, refuse = ~0u,
             deaf_row = ~0u;  /* number of a message, all mailboxes; a row it does not take */
    uint32_t bus_fixed = ~0u; /* a bus that does as it likes */
    bool bus_starves = false; /* the supply follows only the A55 */
    uint32_t alive = 1u, too_much = 0u, too_little = 0u; /* 10 uV, once it runs */
    bool started = false, table = false, busy = false, spoils = false, spoils_late = false,
         ignores_marks = false, talks = false;
    uint32_t supplies = 0u; /* bit for each domain it was told about */
    uint32_t sent = 0u;
    uint64_t due[2] = {};
    uint32_t answer[2][4] = {};
    bool on[3] = {};
} fw;

/* The power chips, 10 uV: A78, A55. */
struct Rails {
    uint32_t core[2], memory[2], memory_set[2];
} rail;
uint64_t g_settled_us; /* the memory's supply reads as its old value until then */
uint32_t g_old_memory[2];
uint32_t g_spmi_state, g_spmi_answer;
bool g_spmi_dead, g_pmic_dead;
uint16_t g_pmic_id;
uint32_t g_most_seen[2];

void put64(uint64_t pa, uint64_t v) {
    g_regs[pa] = static_cast<uint32_t>(v);
    g_regs[pa + 4u] = static_cast<uint32_t>(v >> 32);
}
void note(uint64_t pa, uint64_t v) {
    CHECK(pa == kPage + 8u * CH_ROWS);
    put64(pa, v);
}
uint32_t &sram(uint32_t at) {
    return g_regs[kSram + at];
}

/* One of the firmware's looks at its memory, every ms. */
void look() {
    if (!fw.started) return;
    uint32_t want[2] = {65000u, 65000u};
    for (uint32_t c = 0u; c < 3u; ++c) {
        if (!fw.ignores_marks && sram(CLOCK_POWER(c)) != 0u) {
            fw.on[c] = sram(CLOCK_POWER(c)) == CLOCK_ON;
            sram(CLOCK_POWER(c)) = 0u;
        }
        const uint32_t row = sram(CLOCK_WANTED(c));
        CHECK(row < 16u);
        if (fw.on[c] && row != fw.deaf_row) sram(CLOCK_NOW(c)) = row & 15u;
        if (!fw.on[c]) continue;
        const uint32_t needs = (sram(CLOCK_TABLE(c) + 4u * (sram(CLOCK_NOW(c)) & 15u)) >> 16) * 625u;
        uint32_t &rail_wants = want[c == 0u ? 1u : 0u];
        if (needs > rail_wants) rail_wants = needs;
    }
    if (!fw.on[0] && !fw.on[1] && !fw.on[2]) return;
    /* The bus, as all 18875 entries of the device's own logs have it: second half, line of the A55, column of the faster A78. */
    const uint32_t faster = std::min(sram(CLOCK_NOW(1)), sram(CLOCK_NOW(2)));
    const uint32_t at = 16u * (16u + sram(CLOCK_NOW(0))) + faster;
    uint32_t bus = sram(0xFA0u + (at & ~3u)) >> 8u * (at & 3u) & 0xFFu;
    CHECK(bus < 16u);
    if (fw.bus_fixed != ~0u) bus = fw.bus_fixed;
    sram(0x360u) = bus;
    const uint32_t bus_needs = (sram(0x1C0u + 4u * (bus & 15u)) >> 16) * 625u;
    if (!fw.bus_starves && bus_needs > want[1]) want[1] = bus_needs;
    if (fw.talks) g_regs[kBells + 0x078u] |= 2u;
    for (uint32_t i = 0u; i < 2u; ++i) {
        rail.core[i] = want[i] + fw.too_much - (want[i] > 65000u ? fw.too_little : 0u);
        const uint32_t memory = rail.core[i] + 10000u > 105000u ? 105000u : rail.core[i] + 10000u;
        if (memory != rail.memory_set[i]) {
            g_old_memory[i] = rail.memory[i];
            g_settled_us = g_now_us + 3000u;
        }
        rail.memory[i] = rail.memory_set[i] = memory;
        if (rail.core[i] > g_most_seen[i]) g_most_seen[i] = rail.core[i];
        sram(i == 0u ? 0x330u : 0x32Cu) = rail.core[i];
    }
}

void message(uint32_t to) {
    const uint32_t number = fw.sent++;
    const uint32_t at = 0xA0u * to;
    uint32_t m[4];
    for (uint32_t i = 0u; i < 4u; ++i)
        m[i] = g_regs[kBoxes + at + 4u * i];
    if (to == 1u) g_messages.push_back(m[0]);
    if (number >= fw.silent_from) return;
    uint32_t answer[4] = {0u, m[0], m[1], m[2]};
    if (to == 0u) {
        CHECK(m[0] == 0xDEADu && !fw.table);
        answer[0] = fw.alive;
        answer[1] = answer[2] = answer[3] = 0u;
    } else if (m[0] == 0u) {
        CHECK(!fw.table && !fw.started);
        fw.table = true;
        if (fw.spoils) sram(0x14u) ^= 1u;
    } else if (m[0] == 10u) {
        CHECK(fw.table && !fw.started && m[1] < 4u && (fw.supplies & 1u << m[1]) == 0u);
        const uint32_t i = m[1] == 0u || m[1] == 3u ? 1u : 0u;
        CHECK(m[2] == rail.core[i] && m[3] == rail.memory[i]);
        fw.supplies |= 1u << m[1];
    } else {
        CHECK(m[0] == 1u && m[1] == 0u && m[2] == 0u && m[3] == 0u);
        CHECK(fw.supplies == 15u && !fw.started);
        for (uint32_t c = 0u; c < 3u; ++c)
            CHECK(sram(CLOCK_WANTED(c)) == 15u && sram(0x320u + 4u * c) == 15u);
        fw.started = true;
        if (fw.spoils_late) sram(0x14u) ^= 1u, sram(CLOCK_WANTED(1)) = 3u;
    }
    if (number == fw.refuse) answer[0] = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < 4u; ++i)
        fw.answer[to][i] = answer[i];
    fw.due[to] = g_now_us + 1500u;
}

uint32_t read(uint64_t pa) {
    if (pa < kPage || pa >= kPage + 0x1000u) ++g_accesses;
    if (pa == kBells + 0x150u) return fw.busy ? 3u : 0u;
    if (pa == kBells + 0x078u) {
        for (uint32_t to = 0u; to < 2u; ++to)
            if (fw.due[to] != 0u && g_now_us >= fw.due[to]) {
                fw.due[to] = 0u;
                g_regs[pa] |= 1u << to;
                for (uint32_t i = 0u; i < 4u; ++i)
                    g_regs[kBoxes + 0xA0u * to + 0x50u + 4u * i] = fw.answer[to][i];
            }
        return g_regs[pa];
    }
    if (pa == kSpmi + 0xCA8u) return g_spmi_state << 1;
    if (pa == kSpmi + 0xC94u) return g_spmi_answer | 0xABCDEF00u; /* one byte counts */
    return g_regs[pa];
}

void write(uint64_t pa, uint32_t v) {
    if (pa >= kSram && pa < kSramEnd) {
        ++g_sram_writes;
        g_regs[pa] = v;
        return;
    }
    if (pa == kBells + 0x154u) {
        CHECK(v == 1u || v == 2u);
        message(v - 1u);
    } else if (pa == kBells + 0x074u) {
        g_regs[kBells + 0x078u] &= ~v;
    } else if (pa == kSpmi + 0xC80u) {
        CHECK(g_spmi_state == 0u && (v == 0xC6001449u || v == 0xC700144Du)); /* reads, and only these */
        if (g_spmi_dead) return;
        g_spmi_state = 6u;
        g_spmi_answer = rail.core[v == 0xC6001449u ? 0u : 1u] / 625u;
    } else if (pa == kSpmi + 0xCA4u) {
        CHECK(v == 1u && g_spmi_state == 6u);
        g_spmi_state = 0u;
    } else {
        CHECK((pa >= kBoxes && pa < kBoxes + 16u) || (pa >= kBoxes + 0xA0u && pa < kBoxes + 0xB0u));
        g_regs[pa] = v;
    }
}

safety::Reading cool() {
    safety::Reading r = {};
    r.protects = r.soc_ok = r.board_ok = r.exact = r.battery_ok = true;
    r.soc_mc = 45000;
    r.board_mc = 33000;
    r.min_mc = 40000;
    r.mv = 4000;
    r.ma = -800;
    return r;
}

/* As the bootloader leaves it. */
void reset(const char *what) {
    g_case = what;
    g_regs.clear();
    g_log.clear();
    g_messages.clear();
    g_args = " malum_cpu=1 ";
    g_now_us = 1000000u;
    g_up = false;
    g_bootloader = true;
    g_class = 0x10u;
    g_sram_writes = g_accesses = 0u;
    g_thread = nullptr;
    g_every = nullptr;
    fw = {};
    rail = {{65000u, 100000u}, {75000u, 100000u}, {75000u, 100000u}};
    g_settled_us = 0u;
    g_spmi_state = 0u;
    g_spmi_dead = g_pmic_dead = false;
    g_pmic_id = 0x5930u;
    g_most_seen[0] = g_most_seen[1] = 0u;
    clk::g = {};
    begin::g = {};
    put64(kPage + 8u * CH_MAGIC, CORES_MAGIC);
    put64(kPage + 8u * CH_MASK, 0xFFu);
    put64(kPage + 8u * CH_CSRAM_PA, kSram);
    put64(kPage + 8u * CH_MHZ, 1350u | 1335ULL << 16 | 1370ULL << 32);
    uint32_t noise = 12345u;
    for (uint32_t at = 0u; at < 0x1400u; at += 4u)
        sram(at) = noise = noise * 1664525u + 1013904223u;
}
std::map<uint64_t, uint32_t> sram_now() {
    return {g_regs.lower_bound(kSram), g_regs.lower_bound(kSramEnd)};
}
bool logged(const char *text) {
    return g_log.find(text) != std::string::npos;
}
void run_thread(std::function<bool()> every) {
    g_every = std::move(every);
    CHECK(g_thread != nullptr);
    if (g_thread && setjmp(g_out) == 0) g_thread(nullptr);
    g_every = nullptr;
}
} // namespace model

namespace malum::mt6893_safety {
Reading last_reading() noexcept {
    Reading r = model::cool();
    r.now_ms = static_cast<uint32_t>(model::g_now_us / 1000u);
    r.at_ms = r.now_ms - r.now_ms % 100u;
    r.fast = model::g_up;
    return r;
}
void clocks_up(bool up) noexcept {
    model::g_up = up;
}
void panicked() noexcept {}
void set_clock_driver(const ClockDriver *) noexcept {}
bool from_bootloader() noexcept {
    return model::g_bootloader;
}
uint32_t chip_class() noexcept {
    return model::g_class;
}
} // namespace malum::mt6893_safety

namespace malum::mt6893_pmic {
Session::Session(uint32_t) noexcept : held_(true), ready_(!model::g_pmic_dead) {}
Session::~Session() noexcept {}
bool Session::read(uint16_t reg, uint16_t &value) noexcept {
    ++model::g_accesses;
    const auto code = [](uint32_t supply) { return static_cast<uint16_t>((supply - 50000u) / 625u); };
    const bool old = model::g_now_us < model::g_settled_us;
    switch (reg) {
    case 0x0008u:
        value = model::g_pmic_id;
        return true;
    case 0x1B44u:
    case 0x1B46u:
        value = static_cast<uint16_t>(code(model::rail.memory_set[(reg - 0x1B44u) / 2u]) | 0x80u);
        return true;
    case 0x1E90u:
    case 0x1EB0u: {
        const uint32_t i = reg == 0x1E90u ? 0u : 1u;
        value =
            static_cast<uint16_t>(code(old ? model::g_old_memory[i] : model::rail.memory[i]) << 8 | 0x55u);
        return true;
    }
    default:
        CHECK(!"another register of the power chip");
        return false;
    }
}
} // namespace malum::mt6893_pmic

using namespace model;

extern "C" {
void malum_darwin_iolog_tramp(const char *format, const uint64_t *args, size_t count) {
    uint64_t v[16] = {};
    char line[512];
    CHECK(count <= 10u);
    for (size_t i = 0; i < count && i < 16u; ++i)
        v[i] = args[i];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
    std::snprintf(line, sizeof(line), format, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9]);
#pragma clang diagnostic pop
    g_log += line;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = g_now_us;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
}
void kpi_IODelay(unsigned us) {
    g_now_us += us;
}
void kpi_IOSleep(unsigned ms) {
    for (unsigned i = 0u; i < ms; ++i) {
        g_now_us += 1000u;
        model::look();
    }
    if (g_every && !g_every()) std::longjmp(g_out, 1);
}
void *kpi_IOCreateThread(IOThreadFunc fn, void *) {
    g_thread = fn;
    return &g_thread;
}
int kpi_PE_parse_boot_argn(const char *name, void *value, int size) {
    const auto at = g_args.find(" " + std::string(name) + "=");
    if (at == std::string::npos) return 0;
    const int v = std::stoi(g_args.substr(at + std::strlen(name) + 2u));
    std::memcpy(value, &v, static_cast<size_t>(size));
    return 1;
}
}

static bool rows_are(uint32_t a, uint32_t b, uint32_t c) {
    return sram(CLOCK_WANTED(0)) == a && sram(CLOCK_WANTED(1)) == b && sram(CLOCK_WANTED(2)) == c;
}

static uint32_t crc(uint32_t from, uint32_t to) {
    uint32_t sum = ~0u;
    for (uint32_t at = from; at < to; at += 4u)
        for (uint32_t b = 0u; b < 32u; ++b)
            sum = (sum >> 1) ^ (((sum ^ sram(at) >> b) & 1u) != 0u ? 0xEDB88320u : 0u);
    return ~sum;
}

/* The limit that the first images had. */
constexpr const char *kLimit900 = " malum_cpu=1 malum_cpu_mv=900 ";

static void normal(const char *dump) {
    reset("a limit of 900 mV");
    g_args = kLimit900;
    begin::run();
    CHECK(begin::outcome() == Outcome::Started &&
          g_log.find("without Linux: 1350 1335 1370 MHz, no row above 900 mV") != std::string::npos);
    CHECK(logged("from the bootloader: A78 650 mV, their memory 750 (set to 750); A55 1000 mV, their memory "
                 "1000 (set to 1000)"));
    CHECK((g_messages == std::vector<uint32_t>{0u, 10u, 10u, 10u, 10u, 1u}));
    CHECK(g_now_us < 1500000u && rows_are(6u, 10u, 11u) && sram(0x2BCu) == 1u);
    CHECK(crc(0x10u, 0x250u) == 0xE05AAFCEu && logged("the bus is at row 8, by its table 8"));
    if (dump)
        if (FILE *f = std::fopen(dump, "wb")) {
            for (uint32_t at = 0u; at < 0x1400u; at += 4u)
                std::fprintf(f, "%04x = 0x%08x\n", at, sram(at));
            std::fclose(f);
        }
    /* malum_cpu=1 goes on from there, no further than the limit, and back in a panic. */
    clk::start();
    CHECK(logged("start at 1350 1335 1370 MHz") && !logged("not announced") && !logged("stay as they are"));
    run_thread([] { return g_now_us < 60000000u; });
    CHECK(rows_are(4u, 5u, 6u) && clk::state().runs && clk::state().at_top && !logged("GIVES UP"));
    CHECK(g_most_seen[0] == 90000u && g_most_seen[1] == 88125u && sram(0x360u) == 7u);
    for (uint32_t at = 0xFA0u; at < 0x11A0u; at += 4u) /* no pair of rows makes the bus want more */
        for (uint32_t b = 0u; b < 32u; b += 8u)
            CHECK(begin::kTable[3][sram(at) >> b & 15u] >> 16 <= 144u);
    malum_mt6893_panicked();
    CHECK(rows_are(6u, 10u, 11u));

    /* A firmware that later gives more than it should. */
    reset("too much later");
    g_args = kLimit900;
    begin::run();
    clk::start();
    run_thread([] {
        if (g_now_us > 30000000u) fw.too_much = 5000u;
        return g_now_us < 40000000u;
    });
    CHECK(logged("GIVES UP: a supply is above the limit") && rows_are(6u, 10u, 11u));

    reset("the whole table");
    begin::run();
    CHECK(logged("no row above 1050 mV"));
    clk::start();
    run_thread([] { return g_now_us < 60000000u; });
    CHECK(rows_are(0u, 0u, 0u) && g_most_seen[0] == 105000u && g_most_seen[1] == 100000u &&
          sram(0x360u) == 0u);
    /* What Linux's driver had left there on the device, before it worked out lower voltages. */
    CHECK(crc(0x10u, 0x250u) == 0xE05AAFCEu && crc(0xFA0u, 0x11A0u) == 0x089B72BAu);

    CHECK(!logged("only the A78 are fast"));
    /* Only the A78: the supply that the A55 share with the bus has to follow, and the log shows it, once. */
    for (const uint32_t cluster : {1u, 2u}) {
        reset("only the A78");
        begin::run();
        clk::start();
        clk::allow(1u << cluster);
        run_thread([] { return g_now_us < 60000000u; });
        CHECK(sram(CLOCK_WANTED(cluster)) == 0u && sram(CLOCK_WANTED(0)) == 6u);
        const auto at =
            g_log.find("only the A78 are fast: A55 and bus 1000 mV, A78 1050 mV, the bus at row 0");
        CHECK(at != std::string::npos && g_log.find("only the A78 are fast", at + 1u) == std::string::npos);
    }

    reset("the lowest limit");
    g_args = " malum_cpu=1 malum_cpu_mv=850 ";
    begin::run();
    clk::start();
    run_thread([] { return g_now_us < 60000000u; });
    CHECK(clk::state().runs && clk::state().at_top && g_most_seen[0] <= 85000u && g_most_seen[1] <= 85000u);

    reset("too little later");
    g_args = kLimit900;
    begin::run();
    clk::start();
    run_thread([] {
        if (g_now_us > 30000000u) fw.too_little = 4375u;
        return g_now_us < 40000000u;
    });
    CHECK(logged("GIVES UP: a supply is too low for its row") && rows_are(6u, 10u, 11u));

    /* The first rows: the lowest of --mhz, malum_cpu_mhz and what is calm. */
    reset("fast first clocks");
    put64(kPage + 8u * CH_MHZ, 2000u | 2600ULL << 16 | 2600ULL << 32);
    g_args = kLimit900;
    begin::run();
    CHECK(begin::outcome() == Outcome::Started && rows_are(6u, 10u, 11u) && g_most_seen[0] == 78750u);
    reset("fast first clocks, low limit");
    put64(kPage + 8u * CH_MHZ, 2000u | 2600ULL << 16 | 2600ULL << 32);
    g_args = " malum_cpu=1 malum_cpu_mhz=1000 ";
    begin::run();
    CHECK(begin::outcome() == Outcome::Started && rows_are(9u, 13u, 14u));
    clk::start();
    run_thread([] { return g_now_us < 30000000u; });
    CHECK(rows_are(9u, 13u, 14u) && clk::state().runs);

    reset("it announces its log after the start");
    fw.talks = true;
    begin::run();
    CHECK(begin::outcome() == Outcome::Started && (g_regs[kBells + 0x078u] & 2u) == 0u);
}

/* Refused: nothing was started, no table is left, and malum_cpu=1 leaves the clocks alone. */
static void refused(const char *why, const std::function<void()> &spoil, bool untouched = true) {
    reset(why);
    spoil();
    const auto before = sram_now();
    const uint64_t from = g_now_us;
    begin::run();
    CHECK(begin::outcome() == Outcome::Refused && logged(why) &&
          logged("left alone, the clocks are the bootloader's"));
    CHECK(!fw.started && g_now_us - from < 5000000u);
    CHECK(rail.core[0] <= 105000u || g_messages.empty());
    if (untouched) CHECK(g_sram_writes == 0u && sram_now() == before && g_messages.empty());
    CHECK(!untouched || g_messages.empty());
    const uint32_t writes = g_sram_writes;
    clk::start();
    CHECK(!g_thread && logged("the clocks stay as they are") && g_sram_writes == writes);
}

static void doubts() {
    refused("reads the same everywhere", [] {
        for (uint32_t at = 0u; at < 0x1400u; at += 4u)
            sram(at) = 0u;
    });
    refused("reads the same everywhere", [] {
        for (uint32_t at = 0u; at < 0x1400u; at += 4u)
            sram(at) = ~0u;
    });
    refused("a part of one", [] { sram(0x2A0u) = 0x55AA55AAu; });
    refused("not for this chip", [] { g_class = 0u; });
    refused("not for this chip", [] { g_class = 0x20u; });
    refused("malum_cpu_mv is out of range", [] { g_args = " malum_cpu=1 malum_cpu_mv=1100 "; });
    refused("malum_cpu_mv is out of range", [] { g_args = " malum_cpu=1 malum_cpu_mv=-1 "; });
    refused("no clock to begin with", [] { put64(kPage + 8u * CH_MHZ, 1350u); });
    refused("no clock to begin with", [] { g_args = " malum_cpu=1 malum_cpu_mhz=400 "; });
    for (const char *args :
         {" malum_cpu=1 malum_safety=0 ", " malum_cpu=1 malum_safety=2 ", " malum_cpu=1 malum_fan_max=60 "})
        refused("malum_safety=1 with the whole fan", [=] { g_args = args; });
    /* Supplies that would do, but are a working firmware's. */
    refused("may be working already", [] { rail = {{65000u, 65000u}, {75000u, 75000u}, {75000u, 75000u}}; });
    refused("may be working already",
            [] { rail = {{89375u, 100000u}, {99375u, 100000u}, {99375u, 100000u}}; });
    refused("has no clock", [] { g_regs[0x10001090u] = 1u; });
    refused("has no clock", [] { g_regs[0x10000090u] = 1u << 15; });
    refused("has no clock", [] { g_regs[0x10000110u] = 1u << 7; });
    refused("cores' power chip does not answer", [] { g_spmi_dead = true; });
    refused("cores' power chip does not answer", [] { g_spmi_state = 3u; });
    refused("main power chip does not answer", [] { g_pmic_dead = true; });
    refused("another main power chip", [] { g_pmic_id = 0x5910u; });
    refused("another main power chip", [] { g_pmic_id = 0xFFFFu; });
    /* The supplies. 750 mV for the first memory is right, 743.75 is not. */
    refused("cores is out of range", [] { rail.core[0] = 59375u; });
    refused("cores is out of range", [] { rail.core[1] = 105625u; });
    refused("cores is out of range", [] { rail.core[0] = 0u; });
    refused("memory's supply is out of range", [] { rail.memory[0] = rail.memory_set[0] = 74375u; });
    refused("memory's supply is out of range", [] { rail.memory[1] = rail.memory_set[1] = 105625u; });
    refused("not what it is set to", [] { rail.memory_set[0] = 85000u; });
    refused("do not fit together", [] { rail.core[0] = 80000u; });
    refused("do not fit together", [] { rail.memory[0] = rail.memory_set[0] = 90625u; });
    refused("does not take its messages", [] { fw.busy = true; });
    refused("an answer is there before", [] { g_regs[kBells + 0x078u] = 1u; });
    refused("the firmware does not answer", [] { fw.silent_from = 0u; });
    refused("it does not run", [] { fw.alive = 0u; });

    /* The table is there already, but not the word to start. */
    for (uint32_t n = 1u; n <= 5u; ++n) {
        refused("the firmware does not answer", [=] { fw.silent_from = n; }, false);
        CHECK(begin::right_guards() == 0u);
        refused("the firmware refuses a message", [=] { fw.refuse = n; }, false);
        CHECK(begin::right_guards() == 0u);
    }
    refused("the table has changed", [] { fw.spoils = true; }, false);
    refused("an answer is there before", [] { g_regs[kBells + 0x078u] = 2u; }, false);
}

/* After the start: the slowest rows, nobody asks for more, and no cluster is ever called off while its cores run. */
static void failed(const char *why, const std::function<void()> &spoil) {
    reset(why);
    g_args = kLimit900;
    spoil();
    const uint64_t from = g_now_us;
    begin::run();
    CHECK(begin::outcome() == Outcome::Failed && logged(why) && logged("NOT USED"));
    CHECK(logged("a restart brings the clocks back") && g_now_us - from < 10000000u &&
          rows_are(15u, 15u, 15u));
    for (uint32_t c = 0u; c < 3u; ++c)
        CHECK(sram(CLOCK_POWER(c)) == CLOCK_ON || (sram(CLOCK_POWER(c)) == 0u && fw.on[c]));
    clk::start();
    CHECK(!g_thread && logged("the clocks stay as they are") && rows_are(15u, 15u, 15u));
}

static void faults() {
    failed("the firmware does not answer", [] { fw.silent_from = 6u; });
    /* The clusters are marked as running, and the slowest rows asked for, before the table is looked at. */
    failed("the table has changed", [] { fw.spoils_late = true; });
    failed("does not come to its slowest row", [] { fw.ignores_marks = true; });
    failed("does not come to its slowest row", [] { fw.deaf_row = 15u; });
    failed("a cluster does not follow", [] { fw.deaf_row = 10u; });
    failed("a supply is above the limit", [] { fw.too_much = 25625u; });
    failed("a supply is too low for its row", [] { fw.too_little = 4375u; });
    failed("cores is out of range", [] { fw.too_much = 40625u; });
    const auto bus = [](uint32_t row) {
        fw.bus_fixed = row;
        fw.bus_starves = true;
    };
    failed("the bus is above the limit", [=] { bus(6u); });
    failed("a supply is too low for the bus", [=] { bus(7u); });
    failed("a row that does not exist", [=] { bus(16u); });
    /* What was seen on the device is fine: 37.5 mV below the table. */
    reset("a little less");
    g_args = kLimit900;
    fw.too_little = 3750u;
    begin::run();
    CHECK(begin::outcome() == Outcome::Started);
    /* The clusters count, but the log has it. */
    reset("odd answer to the start");
    fw.refuse = 6u;
    begin::run();
    CHECK(begin::outcome() == Outcome::Started && logged("UNUSUAL answer to the start: 0xffffffff 0x1 0 0"));
}

/* Whatever the limit, a bus that gives way is not slower than one of the maker's two halves has it for the same rows. */
static void bus_rows() {
    for (uint32_t mv = begin::kLeastMv; mv <= begin::kMostMv; mv += 5u) {
        const uint32_t most = mv * 100u / 625u;
        uint32_t top[3] = {};
        for (uint32_t c = 0u; c < 3u; ++c)
            while (begin::kTable[c][top[c]] >> 16 > most)
                ++top[c];
        for (uint32_t small = top[0]; small < 16u; ++small)
            for (uint32_t big = std::min(top[1], top[2]); big < 16u; ++big) {
                const uint32_t row = begin::bus_row(16u + small, big, most);
                CHECK(begin::kTable[3][row] >> 16 <= most);
                CHECK(row <=
                      std::max(begin::bus_row(small, big, 168u), begin::bus_row(16u + small, big, 168u)));
            }
    }
}

/* A warm restart: the table of the time before is still there, the firmware is new and has no table. */
static void kept_table() {
    const auto keep = [] {
        const uint32_t rows[4] = {6u, 10u, 11u, 8u};
        for (uint32_t i = 0u; i < 5u; ++i)
            sram(clk::kGuardAt[i]) = clk::kGuard[i];
        for (uint32_t c = 0u; c < 4u; ++c) {
            for (uint32_t r = 0u; r < 16u; ++r)
                sram(CLOCK_TABLE(c) + 4u * r) = begin::kTable[c][r] - (10u << 16);
            sram(CLOCK_NOW(c)) = rows[c];
        }
        for (uint32_t c = 0u; c < 3u; ++c) {
            sram(CLOCK_WANTED(c)) = rows[c];
            sram(CLOCK_POWER(c)) = 0u;
        }
        put64(kPage + 8u * CH_CLUSTERS, 6u);
    };
    refused("a table from before the restart", keep);
    refused("a table from before the restart", [&] {
        keep();
        g_args = " malum_cpu=1 malum_cpu_mhz=1400 ";
    });
    reset("kept table, cleared by the loader"); /* clock_memory.h */
    keep();
    for (uint32_t i = 0u; i < 5u; ++i)
        sram(clk::kGuardAt[i]) = 0u;
    put64(kPage + 8u * CH_CLUSTERS, 0u);
    begin::run();
    clk::start();
    run_thread([] { return g_now_us < 60000000u; });
    CHECK(begin::outcome() == Outcome::Started && fw.started && rows_are(0u, 0u, 0u) && clk::state().runs);
}

/* Linux was here: not one access, and mt6893_clock.cpp as ever. */
static void linux_was_here() {
    const auto linux_left = [] {
        const uint32_t rows[3] = {6u, 10u, 11u};
        for (uint32_t i = 0u; i < 5u; ++i)
            sram(clk::kGuardAt[i]) = clk::kGuard[i];
        for (uint32_t c = 0u; c < 3u; ++c) {
            for (uint32_t r = 0u; r < 16u; ++r) /* lower voltages */
                sram(CLOCK_TABLE(c) + 4u * r) = begin::kTable[c][r] - (10u << 16);
            sram(CLOCK_WANTED(c)) = sram(CLOCK_NOW(c)) = rows[c];
            sram(CLOCK_POWER(c)) = 0u;
            fw.on[c] = true;
        }
        for (uint32_t r = 0u; r < 16u; ++r)
            sram(CLOCK_TABLE(3u) + 4u * r) = begin::kTable[3][r];
        for (uint32_t i = 0u; i < 128u; ++i) {
            const uint64_t digits = begin::kBusRows[i / 4u] >> (48u - 16u * (i % 4u));
            sram(0xFA0u + 4u * i) = static_cast<uint32_t>((digits >> 12 & 15u) | (digits >> 8 & 15u) << 8 |
                                                          (digits >> 4 & 15u) << 16 | (digits & 15u) << 24);
        }
        put64(kPage + 8u * CH_CLUSTERS, 6u);
        fw.started = true;
    };
    {
        reset("Linux");
        g_bootloader = false;
        linux_left();
        const auto before = sram_now();
        begin::run();
        CHECK(begin::outcome() == Outcome::NotOurs && g_log.empty() && sram_now() == before);
        CHECK(g_sram_writes == 0u && g_messages.empty() && g_accesses == 0u);
        clk::start();
        run_thread([] { return g_now_us < 60000000u; });
        CHECK(rows_are(0u, 0u, 0u) && !logged("GIVES UP"));
    }
    reset("Linux, garbage");
    g_bootloader = false;
    begin::run();
    clk::start();
    CHECK(g_accesses == 1u && !g_thread && g_sram_writes == 0u && logged("a guard word is wrong"));
    for (const char *args : {" ", " malum_cpu=0 ", " malum_cpu=2 "}) {
        reset("not asked for");
        g_args = args;
        begin::run();
        CHECK(begin::outcome() == Outcome::NotOurs && g_accesses == 0u && g_log.empty());
    }
    reset("no clock firmware");
    put64(kPage + 8u * CH_CSRAM_PA, 0u);
    begin::run();
    CHECK(begin::outcome() == Outcome::NotOurs && g_accesses == 0u);
}

int main(int argc, char **argv) {
    normal(argc > 1 ? argv[1] : nullptr);
    doubts();
    faults();
    bus_rows();
    kept_table();
    linux_was_here();
    if (g_failures == 0) std::puts("ok");
    return g_failures != 0;
}
