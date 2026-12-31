// SPDX-License-Identifier: MIT
/* Host test of the MT6893 microSD driver. The real mt6893_sd_power.cpp and mt6893_msdc.cpp run against a model of
 * the clock gates, I2C5 with its DMA, the MT6360 card supplies, MSDC1 with descriptor DMA, and an SD card.
 * The model is built from the same register facts as the driver, so it checks the driver's logic, order and
 * error handling, not those facts.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/mt6893_msdc_proto.hpp and mt6893_sd_power_proto.hpp. */
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include "mt6893_gpt.hpp"
#include "vma2_kpi.hpp"

static int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace model {
uint32_t read(uint64_t pa);
void write(uint64_t pa, uint32_t value);
} // namespace model

namespace malum {
struct FakeMmio {
    uint64_t base = 0u;
    bool map(uint64_t pa, size_t) {
        base = pa;
        return true;
    }
    bool valid() const { return base != 0u; }
    uint32_t rd32(uint32_t off) const { return model::read(base + off); }
    void wr32(uint32_t off, uint32_t v) const { model::write(base + off, v); }
    uint16_t rd16(uint32_t off) const { return static_cast<uint16_t>(model::read(base + off)); }
    void wr16(uint32_t off, uint16_t v) const { model::write(base + off, v); }
};
} // namespace malum
namespace malum {
void test_cache_clean(void *va, size_t len) noexcept;
}
#define MmioRegion FakeMmio
#define cpu_cache_clean_inv test_cache_clean
#include "../drivers/experimental/mt6893/mt6893_i2c.cpp"
#include "../drivers/experimental/mt6893/mt6893_sd_power.cpp"
#include "../drivers/experimental/mt6893/mt6893_msdc.cpp"

using namespace malum;
namespace msdc = malum::mt6893_msdc;
namespace power = malum::mt6893_sd;

namespace malum {
struct IOMemoryDescriptor {
    std::vector<uint8_t> bytes;
    IODirection direction;
};
struct IOLock {
    bool held;
};
struct OSMetaClass {
    uint8_t bytes[64];
};
} // namespace malum

namespace model {
constexpr uint64_t kRam = 0x1C0000000ULL; /* above 4 GiB, as on the device */
constexpr size_t kRamBytes = 0x100000u;
alignas(16384) uint8_t g_ram[kRamBytes]; /* as the CPU sees it, through its cache */
uint8_t g_dram[kRamBytes];               /* as devices see it */
uint8_t g_clean[kRamBytes];              /* what each cache line held when both were last the same */
bool g_uncached[kRamBytes / 4096u];
size_t g_ram_used;
uint64_t g_now_us;
std::string g_boot_args;
std::string g_media_name;
bool g_has_node;
int g_node_refs;
std::string g_log;
bool g_registered, g_lock_held;

uint8_t *ram(uint64_t pa, size_t bytes) {
    if (pa < kRam || pa + bytes > kRam + kRamBytes) {
        CHECK(!"DMA outside the driver's memory");
        std::abort();
    }
    return (g_uncached[(pa - kRam) / 4096u] ? g_ram : g_dram) + (pa - kRam);
}

/* Clean and invalidate: a line that the CPU changed goes to memory, any other is read from there again. */
void cache_clean(void *va, size_t len) {
    const size_t start = static_cast<size_t>(static_cast<uint8_t *>(va) - g_ram);
    CHECK(start < kRamBytes && len <= kRamBytes - start);
    for (size_t at = start & ~size_t{63u}; at < start + len; at += 64u) {
        if (std::memcmp(g_ram + at, g_clean + at, 64u) != 0)
            std::memcpy(g_dram + at, g_ram + at, 64u);
        else
            std::memcpy(g_ram + at, g_dram + at, 64u);
        std::memcpy(g_clean + at, g_ram + at, 64u);
    }
}

/* Clocks and pins */
std::map<uint64_t, uint32_t> g_plain;
bool gated(uint32_t status, uint32_t bit) {
    return (g_plain[power::kInfraAoPhys + status] & bit) != 0u;
}

/* A multiplexer takes the selected input over only on an update strobe, and only while its gate is open. The card's
 * also stays on an input that has stopped. That is the likely reason for a start that failed on the device. */
uint32_t g_msdc_input, g_i2c_input, g_accesses;
constexpr uint64_t kMsdcPll = power::kApmixedPhys + 0x350u; /* control, multiplier; power at + 0xC */
std::chrono::steady_clock::time_point g_pll_since; /* enabled at. Real time, as udelay() waits in real time */
bool g_pll_dead;
uint32_t selected(const power::Mux &m) {
    return (g_plain[power::kTopckgenPhys + m.value] >> m.shift) & m.mask;
}
bool mux_open(const power::Mux &m) {
    return (g_plain[power::kTopckgenPhys + m.value] & m.gate) == 0u;
}
bool input_runs(uint32_t input) {
    if (input == 2u) return (g_plain[power::kApmixedPhys + 0x340u] & 1u) != 0u; /* MAINPLL / 12 */
    return input == 4u && !g_pll_dead && (g_plain[kMsdcPll] & 1u) && (g_plain[kMsdcPll + 0xCu] & 3u) == 1u &&
           std::chrono::steady_clock::now() - g_pll_since >= std::chrono::microseconds(19); /* MSDCPLL / 2 */
}
bool card_source_runs() {
    return !gated(0x94u, 1u << 16) && mux_open(power::kMuxMsdc1) && input_runs(g_msdc_input);
}

/* GIC: Linux leaves the I2C5 interrupt enabled, and a disable takes a while to have effect. */
constexpr uint64_t kGicDisable = power::kGicdPhys + 0x190u;
constexpr uint32_t kGicI2c5 = 1u << 21;
uint32_t g_gic_busy;
bool g_gic_stuck;

/* MT6360 supplies */
uint8_t g_ldo[64];
uint32_t g_ldo_writes;
uint32_t g_i2c_errors, g_bad_crc_replies, g_i2c_transfers;

/* Card */
constexpr uint32_t kCardBlocks = 131072u; /* 64 MiB: CSD 2.0 C_SIZE = 127 */
std::vector<uint8_t> g_media;
/* The only blocks that a test lets the driver write; none by default. Every write command is held against this. */
uint64_t g_may_first, g_may_last;
bool g_may_write;
uint32_t g_write_commands, g_stray_writes;
uint32_t g_busy;          /* looks at DAT0 until the card has stored what it got */
uint32_t g_busy_after;    /* and how many each write takes */
uint32_t g_program_error; /* so many writes are found to have failed while they are stored */
uint32_t g_partial;       /* blocks that a failing write still stores */
uint32_t g_writes_left;   /* then the card is gone, in the middle of a write */
bool g_card_dead;
/* What goes wrong with a command. */
enum Fault { kNone, kNotReceived, kAnswerLost, kAnswerDamaged, kErrorBits };
std::function<Fault(uint32_t index)> g_command_fault;
uint32_t g_illegal; /* commands that the card's state does not allow: a driver that keeps track sends none */
bool g_illegal_ok;
uint32_t g_arg_flip; /* bits that the next write command's argument register gets wrong */
bool g_drop_writes;  /* the card says all is well and stores nothing */
std::vector<uint8_t> g_undo;
uint64_t g_undo_at;
struct Card {
    bool present = true, app = false, selected = false, ready = false;
    uint32_t refuse_wide = 0u; /* 1: with an error bit, 2: without an answer */
    uint32_t state = 0u, error = 0u, width = 1u, read_at = 0u, write_at = 0u, power_cycles = 0u;
    bool high_speed = false, ddr = false, at_1v8 = false, sdr104 = false;
    uint32_t count = 0u; /* CMD23 */
    bool counted = false;
    uint32_t switching = 0u; /* to 1.8 V: 1 = lines low, waits for the clock to stop; 2 = stopped */
    uint64_t stopped_us = 0u;
} g_card;
/* What the card and the board can do. */
bool g_offers_1v8, g_offers_ddr, g_offers_sdr104, g_switch_fails, g_no_switch;
bool g_slow = true;                        /* malum_sd_ddr=0, but for the tests that ask for DDR50 */
uint32_t g_silent_delays;                  /* here it is damaged, and no CRC error tells */
uint32_t g_good_delays;                    /* bit n: DDR50 data arrives intact at receive delay n */
uint32_t g_ddr_bad_after;                  /* so many DDR50 transfers work, then none */
uint32_t g_fast_delays;                    /* bit n: SDR104 data arrives intact at receive delay n */
uint32_t g_fast_answers;                   /* and so do answers */
bool g_silent_fast_only, g_pads_stuck;     /* g_silent_delays is for SDR104; a write to the pads is lost */
uint32_t g_fast_bad_after, g_fast_bad_for; /* so many SDR104 transfers work, then so many fail */
uint32_t g_other_card;                     /* the next card to be powered has another serial number */
bool card_powered() {
    return (g_ldo[power::kLdo5Control] & 0x40u) && (g_ldo[power::kLdo3Control] & 0x40u);
}

/* MSDC1 */
uint32_t g_msdc[256];
uint32_t &reg(uint32_t off) {
    return g_msdc[off / 4u];
}
uint32_t g_fail_data, g_fail_events, g_hang_data, g_writes, g_transfers;
bool g_dma_stuck;
uint32_t g_resp[4], g_data_block, g_pending;
uint8_t g_small[64];

bool g_ldo2_dead;
void ldo_apply(uint8_t r, uint8_t v) {
    ++g_ldo_writes;
    const bool before = card_powered();
    if (r == power::kLdo3Voltage && before) { /* only in the middle of the switch, and only to 1.8 V */
        CHECK(v == power::kLdo3At1v8 && g_card.switching == 2u);
    }
    g_ldo[r] = v;
    if (r == power::kLdo2Control) /* as on the device: only with bit 7, in the normal mode */
        g_ldo[r] = static_cast<uint8_t>((v & ~4u) | (!g_ldo2_dead && (v & 0xF0u) == 0xC0u ? 4u : 0u));
    if (r == power::kLdo3Control || r == power::kLdo5Control) {
        g_ldo[r] = static_cast<uint8_t>((v & ~4u) | ((v & 0x40u) ? 4u : 0u));
        if (before && !card_powered()) {
            CHECK((reg(msdc::kRegCfg) & msdc::kCfgClockOn) == 0u); /* no clock into an unpowered card */
        }
        if (!before && card_powered()) {
            CHECK(g_ldo[power::kLdo3Voltage] == power::kLdo3At3v3); /* a card starts at 3.3 V */
            const uint32_t cycles = g_card.power_cycles, refuse_wide = g_card.refuse_wide;
            g_card = {};
            g_card.refuse_wide = refuse_wide;
            g_card.power_cycles = cycles + 1u;
        }
    }
}

/* The charger and the USB-C port controller, plain bytes: only for test_five_volts(). */
std::map<uint32_t, uint8_t> g_bytes; /* the address as on the bus, and the register */
void charger_transfer() {
    const uint64_t dma = power::kI2c5DmaPhys, i2c = power::kI2c5Phys;
    const uint32_t address = g_plain[i2c + 0x04u];
    CHECK(address == 0x34u * 2u || address == 0x4Eu * 2u);
    const uint32_t tx_len = g_plain[dma + 0x24u];
    const uint8_t *tx =
        ram((static_cast<uint64_t>(g_plain[dma + 0x54u]) << 32) | g_plain[dma + 0x1Cu], tx_len);
    if (g_plain[i2c + 0x10u] & 0x10u)
        *ram((static_cast<uint64_t>(g_plain[dma + 0x58u]) << 32) | g_plain[dma + 0x20u], 1u) =
            g_bytes[address << 8 | tx[0]];
    else
        g_bytes[address << 8 | tx[0]] = tx[1];
    g_plain[i2c + 0x0Cu] |= 1u;
}
bool g_channel_dead;  /* no reset ends it */
bool g_channel_stays; /* the DMA channel is still busy after a joined read */
bool g_cold_bus; /* never used by Linux: the timing is the first stage's */
void i2c_start() {
    using namespace power;
    const uint64_t dma = kI2c5DmaPhys, i2c = kI2c5Phys;
    CHECK(mux_open(kMuxI2c) && g_i2c_input == selected(kMuxI2c));
    CHECK(!gated(kGateI2c5.status, kGateI2c5.bit) && !gated(kGateApDma.status, kGateApDma.bit));
    CHECK(g_plain[i2c + 0x20u] == (g_cold_bus ? 0x1Bu : 0x1234u) &&
          g_plain[i2c + 0x2Cu] == (g_cold_bus ? 0x23u : 0x77u)); /* the timing survives resets */
    CHECK(g_plain[dma + 0x08u] == 1u);
    g_plain[i2c + 0x24u] = 0u; /* over at once */
    CHECK(malum::mt6893_i2c::g_state.bus[1].taken == 1u); /* the USB port's driver uses the bus, too */
    ++g_i2c_transfers;
    if (!g_channel_stays || (g_plain[i2c + 0x10u] & 0x10u) == 0u) g_plain[dma + 0x08u] = 0u;
    uint32_t &events = g_plain[i2c + 0x0Cu];
    if (g_i2c_errors) {
        --g_i2c_errors;
        events |= 3u;
        return;
    }
    if (g_plain[i2c + 0x04u] != 0xC8u) return charger_transfer();
    const uint32_t tx_len = g_plain[dma + 0x24u];
    CHECK(tx_len == g_plain[i2c + 0x14u]);
    const uint8_t *tx =
        ram((static_cast<uint64_t>(g_plain[dma + 0x54u]) << 32) | g_plain[dma + 0x1Cu], tx_len);
    if (g_plain[i2c + 0x10u] & 0x10u) { /* write, then read */
        const uint32_t rx_len = g_plain[dma + 0x28u];
        CHECK(tx_len == 1u && rx_len == 2u && g_plain[i2c + 0x44u] == 2u && g_plain[i2c + 0x18u] == 2u);
        uint8_t *rx = ram((static_cast<uint64_t>(g_plain[dma + 0x58u]) << 32) | g_plain[dma + 0x20u], rx_len);
        const uint8_t covered[3] = {0xC9u, tx[0], g_ldo[tx[0] & 63u]};
        rx[0] = covered[2];
        rx[1] = crc8(covered, 3u);
        if (g_bad_crc_replies) {
            --g_bad_crc_replies;
            rx[1] ^= 0x55u;
        }
    } else {
        CHECK(tx_len == 4u && g_plain[i2c + 0x18u] == 1u);
        const uint8_t covered[3] = {0xC8u, tx[0], tx[1]};
        CHECK(crc8(covered, 3u) == tx[2]);
        ldo_apply(tx[0] & 63u, tx[1]);
    }
    events |= 1u;
}

void raise(uint32_t bits) {
    reg(msdc::kRegInt) |= bits;
}
void answer(uint32_t r1) {
    g_resp[0] = r1;
    raise(msdc::kIntCmdReady);
}

void start_program() {
    g_card.state = 7u;
    g_busy = g_busy_after + 1u;
}

/* No answer, and the next status says why. */
void illegal() {
    ++g_illegal;
    g_card.error |= 1u << 22;
    raise(msdc::kIntCmdTimeout);
}

void store(uint64_t at, const uint8_t *data, size_t bytes) {
    g_undo_at = at;
    g_undo.assign(&g_media.at(at), &g_media.at(at) + bytes);
    if (!g_drop_writes) std::memcpy(&g_media.at(at), data, bytes);
}

void execute(uint32_t raw);
bool fast_clock() {
    return (reg(msdc::kRegCfg) & msdc::kCfgModeMask) == msdc::kCfgModeFull;
}
void send_command(uint32_t raw) {
    using namespace msdc;
    const uint32_t index = raw & 63u;
    const Fault fault = g_command_fault ? g_command_fault(index) : kNone;
    if (fault == kNotReceived) return raise(kIntCmdTimeout);
    execute(raw);
    if (fault == kAnswerLost || fault == kAnswerDamaged) {
        reg(kRegInt) &= ~(kIntCmdReady | kIntCmdTimeout);
        raise(fault == kAnswerLost ? kIntCmdTimeout : kIntRespCrc);
    } else if (fault == kErrorBits && (reg(kRegInt) & kIntCmdReady)) {
        g_resp[0] |= 1u << 19;
        if (index == 12u && !g_undo.empty())
            std::memcpy(&g_media.at(g_undo_at), g_undo.data(), g_undo.size());
    }
    if (index == 12u) g_undo.clear();
}

void execute(uint32_t raw) {
    using namespace msdc;
    const uint32_t index = raw & 63u, type = (raw >> 7) & 7u, arg = reg(kRegSdcArg);
    CHECK((reg(kRegCfg) & kCfgClockOn) && card_source_runs());
    CHECK((reg(kRegSdcSts) & kStsCmdBusy) == 0u);
    if (!g_card.present || !card_powered() || g_card_dead) return raise(kIntCmdTimeout);
    const bool app = g_card.app;
    g_card.app = false;
    /* These name the card by the address it got from CMD3. Another card, or one that was reset, keeps silent. */
    const uint32_t address = g_card.state >= 3u ? 0xAAAAu : 0u;
    if ((index == 7u || index == 9u || index == 13u || index == 55u) && arg >> 16 != address)
        return raise(kIntCmdTimeout);
    if (index == 13u && address == 0u) return raise(kIntCmdTimeout);
    if ((index == 6u || index == 16u || index == 51u) && g_card.state != 4u) return illegal();
    if (g_busy) CHECK(index == 13u || index == 12u); /* nothing else while it stores data */
    if (g_card.state < 3u && !g_illegal_ok)
        CHECK(card_hz(182000000u, (reg(kRegCfg) >> 8) & 0xFFFu) <= 400000u);
    const uint32_t status = (g_card.state << 9) | (g_card.state == 7u ? 0u : 0x100u) | g_card.error;
    const bool data = (raw & (3u << 11)) != 0u;
    CHECK(g_card.switching == 0u); /* no command before the switch is complete */
    const bool host_ddr = (reg(kRegCfg) & kCfgModeMask) == kCfgModeDdr;
    if (fast_clock()) {
        CHECK(g_card.sdr104 && g_msdc_input == 4u && ((reg(kRegCfg) >> 8) & 0xFFFu) == 0u);
        CHECK((g_plain[power::kSdPadPhys] & power::kDriveMask) == power::kDrive8mA);
        CHECK((reg(kRegSdcCfg) >> 24) == 160u && ((reg(kRegSdcCfg) >> 2) & 0x1FFFu) == 520u);
    } else {
        CHECK((reg(kRegSdcCfg) >> 24) == 40u && ((reg(kRegSdcCfg) >> 2) & 0x1FFFu) == 130u);
    }
    CHECK(!host_ddr || ((reg(kRegCfg) >> 8) & 0xFFFu) == 0u);
    if (data) {
        CHECK(g_illegal_ok || host_ddr == g_card.ddr);
        CHECK(((raw & (1u << 12)) != 0u) == (reg(kRegBlkNum) > 1u));
        CHECK(g_illegal_ok || (reg(kRegSdcCfg) & kSdcWidthMask) == (g_card.width == 4u ? kSdcWidth4 : 0u));
        g_pending = index;
        g_data_block = (raw >> 16) & 0xFFFu;
    }
    g_card.error = 0u;
    const uint32_t count = g_card.count; /* only for the very next command */
    g_card.count = 0u;
    if (count) CHECK(g_illegal_ok || (index == 25u && count == reg(kRegBlkNum)));
    g_card.counted = count != 0u && index == 25u;
    switch (index) {
    case 0u: {
        g_card.state = 0u;
        g_card.selected = g_card.ready = false;
        raise(kIntCmdReady);
        return;
    }
    case 8u:
        return answer(arg & 0xFFFu);
    case 55u:
        g_card.app = true;
        return answer(status | 0x20u);
    case 41u:
        CHECK(app && type == 3u);
        CHECK((arg & (1u << 24)) == 0u || !g_slow || g_boot_args.find("malum_sd_ddr=1") != std::string::npos);
        g_resp[0] = 0x40FF8000u | (g_card.ready ? 0x80000000u : 0u);
        if (g_card.ready && g_offers_1v8) g_resp[0] |= arg & (1u << 24);
        g_card.ready = true; /* ready at the second question */
        return raise(kIntCmdReady);
    case 11u:
        CHECK(raw == 0x4000008Bu && arg == 0u && g_offers_1v8 && !g_card.at_1v8 && g_card.state == 0u);
        g_card.switching = g_no_switch ? 0u : 1u;
        return answer(status);
    case 2u:
        g_resp[3] = 0x03534453u; /* SanDisk, "SD", "SD128", 8.0 */
        g_resp[2] = 0x44313238u;
        g_resp[1] = 0x80000000u;
        g_resp[0] = 0x00000001u + (g_other_card << 24);
        g_card.state = 2u;
        return raise(kIntCmdReady);
    case 3u:
        g_card.state = 3u;
        return answer(0xAAAA0500u);
    case 9u:
        CHECK(arg == 0xAAAA0000u && type == 2u);
        g_resp[3] = 0x400E0032u;
        g_resp[2] = 0x5B590000u;
        g_resp[1] = ((kCardBlocks / 1024u - 1u) << 16) | 0x7F80u;
        g_resp[0] = 0x0A404001u;
        return raise(kIntCmdReady);
    case 7u:
        g_card.state = 4u;
        return answer(status);
    case 6u:
        if (app) {
            if (arg == 2u && g_card.refuse_wide == 2u) return raise(kIntCmdTimeout);
            if (arg == 2u && g_card.refuse_wide == 1u) return answer(status | (1u << 22));
            CHECK(arg == 0u || arg == 2u);
            g_card.width = arg == 2u ? 4u : 1u;
        } else {
            std::memset(g_small, 0, sizeof(g_small));
            const bool can_ddr = g_offers_ddr && g_card.at_1v8, can_104 = g_offers_sdr104 && g_card.at_1v8;
            CHECK((arg & 0x7FFFFFF0u) == 0x00FFFFF0u);
            const uint32_t function = arg & 15u;
            CHECK(function == 1u ||
                  ((function == 3u || function == 4u) && g_card.at_1v8 && g_card.width == 4u));
            g_small[13] = static_cast<uint8_t>((can_ddr ? 0x17u : 0x03u) | (can_104 ? 8u : 0u));
            g_small[16] = (function == 4u && !can_ddr) || (function == 3u && !can_104)
                              ? 0xFu
                              : static_cast<uint8_t>(function);
            if (arg >> 31) {
                g_card.high_speed = function == 1u;
                g_card.ddr = function == 4u && can_ddr;
                g_card.sdr104 = function == 3u && can_104;
            }
        }
        return answer(status);
    case 51u: {
        CHECK(app);
        const uint8_t scr[8] = {0x02u, 0x35u, 0x80u, 0x03u};
        std::memcpy(g_small, scr, sizeof(scr));
        return answer(status);
    }
    case 13u:
        return answer(status);
    case 23u:
        if (g_card.state != 4u) return illegal();
        CHECK(type == 1u && arg > 1u && arg <= 1024u);
        g_card.count = arg;
        return answer(status);
    case 12u:
        CHECK(raw & (1u << 14));
        if (g_card.state != 5u && g_card.state != 6u) return illegal();
        if (g_card.state == 6u)
            start_program();
        else
            g_card.state = 4u;
        return answer(status);
    case 17u:
    case 18u:
    case 24u:
    case 25u:
        if (g_card.state != 4u) return illegal();
        CHECK(g_data_block == 512u && type == 1u);
        if (index >= 24u) {
            ++g_write_commands;
            const uint64_t end = static_cast<uint64_t>(arg) + reg(kRegBlkNum);
            if (!g_may_write || arg < g_may_first || end > g_may_last + 1u) ++g_stray_writes;
            CHECK(g_stray_writes == 0u);
        }
        CHECK(((index & 1u) == 0u) == (index == 18u || index == 24u));
        if ((status & (1u << 22)) == 0u) g_card.state = index < 20u ? 5u : 6u;
        g_card.read_at = g_card.write_at = arg;
        return answer(status);
    default:
        CHECK(!"unexpected command");
    }
}

void run_dma() {
    using namespace msdc;
    CHECK(reg(kRegDmaCtrl) & kDmaDescriptorMode);
    CHECK(reg(kRegPatch2) & 2u); /* 36-bit addresses on */
    const uint64_t gpd_pa = (static_cast<uint64_t>(reg(kRegDmaSaHigh) & 15u) << 32) | reg(kRegDmaSa);
    uint32_t gpd[8], bd[4];
    std::memcpy(gpd, ram(gpd_pa, 32u), 32u);
    CHECK((gpd[0] & 3u) == 3u);
    std::memcpy(bd, ram((static_cast<uint64_t>(gpd[0] >> 28) << 32) | gpd[2], 16u), 16u);
    (void)ram((static_cast<uint64_t>((gpd[0] >> 24) & 15u) << 32) | gpd[1], 32u);
    auto sums_up = [](const uint32_t *words) {
        const auto *b = reinterpret_cast<const uint8_t *>(words);
        uint32_t sum = 0u;
        for (int i = 0; i < 16; ++i)
            sum += b[i];
        return (sum & 0xFFu) == 0xFFu;
    };
    CHECK(sums_up(gpd) && sums_up(bd) && (bd[0] & 1u));
    const uint32_t bytes = bd[3] & 0xFFFFFFu;
    CHECK(bytes == g_data_block * reg(kRegBlkNum));
    uint8_t *data = ram((static_cast<uint64_t>(bd[0] >> 28) << 32) | bd[2], bytes);
    ++g_transfers;
    const bool writing = g_pending == 24u || g_pending == 25u;
    if (writing && g_writes_left && --g_writes_left == 0u) {
        g_card_dead = true;
        store(static_cast<uint64_t>(g_card.write_at) * 512u, data, std::min(bytes, g_partial * 512u));
        return; /* and no event */
    }
    if ((g_hang_data || g_fail_data) && writing) {
        const uint32_t stored = std::min(bytes, g_partial * 512u);
        store(static_cast<uint64_t>(g_card.write_at) * 512u, data, stored);
        if (g_pending == 24u) start_program();
    }
    if ((g_hang_data || g_fail_data) && g_pending == 17u) g_card.state = 4u;
    if (g_hang_data) {
        --g_hang_data;
        reg(kRegDmaCfg) |= kDmaActive;
        return;
    }
    if (g_fail_data) {
        --g_fail_data;
        if (!writing) std::memset(data, 0xEE, bytes);
        return raise(g_fail_events);
    }
    if (g_card.ddr &&
        g_pending !=
            6u) { /* CMD6's own answer still comes the old way. Both delay lines at the same step, in the open part of the window */
        const uint32_t control = g_plain[kMsdcTopPhys], cmd = g_plain[kMsdcTopPhys + 4u];
        const uint32_t delay = (control >> 7) & 31u;
        CHECK(delay == ((cmd >> 5) & 31u) && control == (0xA000u | (delay << 7)) &&
              cmd == (0x800u | (delay << 5)));
        if (g_ddr_bad_after && --g_ddr_bad_after == 0u) g_good_delays = 0u;
        if (((g_good_delays >> delay) & 1u) == 0u) {
            if (g_pending == 17u || g_pending == 18u) std::memset(data, 0x77, bytes);
            if (g_pending == 17u) g_card.state = 4u;
            if (g_pending == 24u) start_program();
            return raise(kIntDataCrc);
        }
    }
    if (fast_clock()) {
        const uint32_t delay = (g_plain[kMsdcTopPhys] >> 7) & 31u;
        bool bad = ((g_fast_delays >> delay) & 1u) == 0u;
        if (g_fast_bad_after != 0u)
            --g_fast_bad_after;
        else if (g_fast_bad_for != 0u)
            --g_fast_bad_for, bad = true;
        if (bad) {
            if (!writing) std::memset(data, 0x77, bytes);
            if (g_pending == 17u) g_card.state = 4u;
            if (g_pending == 24u) start_program();
            return raise(kIntDataCrc);
        }
    }
    const uint64_t at = static_cast<uint64_t>(g_card.read_at) * 512u;
    if (g_pending == 17u || g_pending == 18u) {
        std::memcpy(data, &g_media.at(at), bytes);
        if ((g_silent_fast_only ? fast_clock() : g_card.ddr) &&
            ((g_silent_delays >> ((g_plain[kMsdcTopPhys] >> 7) & 31u)) & 1u))
            data[bytes / 2u] ^= 4u;
        CHECK(at + bytes <= g_media.size());
        if (g_pending == 17u) g_card.state = 4u;
    } else if (g_pending == 24u || g_pending == 25u) {
        CHECK(at + bytes <= g_media.size());
        store(at, data, bytes);
        ++g_writes;
        if (g_pending == 24u || g_card.counted) start_program();
    } else {
        std::memcpy(data, g_small, bytes);
    }
    raise(kIntXferDone);
}

bool is_msdc(uint64_t pa) {
    return pa >= msdc::kMsdcPhys && pa < msdc::kMsdcPhys + 0x400u;
}

uint32_t read(uint64_t pa) {
    ++g_accesses;
    using namespace msdc;
    using namespace power;
    if (!is_msdc(pa)) {
        if (pa == power::kGpioPhys + 0x200u) return g_card.present ? 0u : 1u << 23;
        if (pa == power::kGicdPhys && g_gic_busy) return --g_gic_busy, 1u << 31;
        return g_plain[pa];
    }
    CHECK(!gated(0x94u, 1u << 4)); /* reading a stopped block would hang the bus */
    const uint32_t off = static_cast<uint32_t>(pa - kMsdcPhys);
    if (off == kRegPs) {
        if (g_busy && --g_busy == 0u) {
            g_card.state = 4u;
            if (g_program_error) {
                --g_program_error;
                g_card.error |= 1u << 19;
            }
        }
        if (g_card.switching == 2u && (reg(kRegCfg) & kCfgClockOn) != 0u) {
            CHECK(g_now_us - g_card.stopped_us >= 5000u);
            if (g_ldo[kLdo3Voltage] == kLdo3At1v8 && !g_switch_fails) {
                g_card.switching = 0u;
                g_card.at_1v8 = true;
            }
        }
        return g_busy || g_card.switching ? 0u : kPsDat0;
    }
    if (off == kRegCfg) return reg(off) | (card_source_runs() ? kCfgClockStable : 0u);
    if (off >= kRegResp0 && off < kRegResp0 + 16u) return g_resp[(off - kRegResp0) / 4u];
    return reg(off);
}

void write(uint64_t pa, uint32_t v) {
    ++g_accesses;
    using namespace msdc;
    using namespace power;
    if (pa == kSdPadPhys && g_pads_stuck && (v & kDriveMask) != kDrive8mA) return;
    if (is_msdc(pa)) {
        CHECK(!gated(0x94u, 1u << 4));
        const uint32_t off = static_cast<uint32_t>(pa - kMsdcPhys);
        if (off == kRegInt) {
            reg(off) &= ~v;
        } else if (off == kRegCfg) {
            if ((reg(off) ^ v) & 0x7FFF00u) CHECK(gated(0x94u, 1u << 16) && !(v & kCfgClockOn));
            reg(off) = v & ~(kCfgClockStable | (card_source_runs() ? kCfgReset : 0u));
            if (g_card.switching == 1u && !(v & kCfgClockOn)) {
                g_card.switching = 2u;
                g_card.stopped_us = g_now_us;
            }
        } else if (off == kRegSdcCfg) {
            CHECK(!gated(0x94u, 1u << 16)); /* as on the device so far */
            reg(off) = v;
        } else if (off == kRegFifoCs) {
            reg(off) = 0u;
        } else if (off == kRegSdcArg) {
            reg(off) = v ^ g_arg_flip;
            g_arg_flip = 0u;
        } else if (off == kRegSdcCmd) {
            send_command(v);
        } else if (off == kRegDmaCtrl) {
            reg(off) = v & ~(kDmaStart | kDmaStop);
            if ((v & kDmaStop) && !g_dma_stuck) reg(kRegDmaCfg) &= ~kDmaActive;
            if (v & kDmaStart) run_dma();
        } else {
            reg(off) = v;
        }
        return;
    }
    for (const Gate &g : {kGateMsdc1Bus, kGateApDma, kGateI2c5}) {
        if (pa == kInfraAoPhys + g.stop) g_plain[kInfraAoPhys + g.status] |= v;
        if (pa == kInfraAoPhys + g.run) g_plain[kInfraAoPhys + g.status] &= ~v;
    }
    for (const Mux &m : {kMuxMsdc1, kMuxI2c}) {
        if (pa == kTopckgenPhys + m.set) g_plain[kTopckgenPhys + m.value] |= v;
        if (pa == kTopckgenPhys + m.clear) g_plain[kTopckgenPhys + m.value] &= ~v;
    }
    if (pa == kMsdcPll && (v & ~g_plain[pa] & 1u)) {
        CHECK((g_plain[kMsdcPll + 0xCu] & 3u) == 1u); /* it has power and is not isolated */
        g_pll_since = std::chrono::steady_clock::now();
    }
    if (pa == kMsdcPll + 0xCu) CHECK(!(~v & g_plain[pa] & 2u) || (g_plain[pa] & 1u)); /* power comes first */
    CHECK(pa != kMsdcPll + 4u && pa != kApmixedPhys + 0x340u && pa != kApmixedPhys + 0x344u);
    if (pa == kTopckgenPhys + kMuxMsdc1.update && (v & kMuxMsdc1.update_bit) && mux_open(kMuxMsdc1) &&
        input_runs(g_msdc_input))
        g_msdc_input = selected(kMuxMsdc1);
    if (pa == kTopckgenPhys + kMuxI2c.update && (v & kMuxI2c.update_bit) && mux_open(kMuxI2c))
        g_i2c_input = selected(kMuxI2c);
    if (pa == kGicDisable) {
        if (!g_gic_stuck) g_plain[pa] &= ~v;
        g_gic_busy = 3u;
        return;
    }
    if (pa == kI2c5Phys + 0x08u && v != 0u) /* or the first event would interrupt for ever */
        CHECK((g_plain[kGicDisable] & kGicI2c5) == 0u && g_gic_busy == 0u);
    if (pa == kI2c5Phys + 0x0Cu) {
        g_plain[pa] &= ~v;
        return;
    }
    g_plain[pa] = v;
    if (pa == kI2c5Phys + 0x24u && (v & 1u)) i2c_start();
    if (pa == kI2c5DmaPhys + 0x0Cu && (v & 3u)) {
        if (!g_channel_dead) g_plain[kI2c5DmaPhys + 0x08u] = 0u;
        if (v & 1u) g_plain[pa] = 0u;
    }
}

/* What an orderly Linux shutdown leaves behind: gates closed, supplies off, signalling still set to 1.8 V. */
void reset() {
    using namespace power;
    CHECK(g_illegal == 0u || g_illegal_ok);
    g_illegal = g_arg_flip = 0u;
    g_illegal_ok = g_drop_writes = false;
    g_command_fault = nullptr;
    g_undo.clear();
    std::memset(g_ram, 0, sizeof(g_ram));
    std::memset(g_dram, 0, sizeof(g_dram));
    std::memset(g_clean, 0, sizeof(g_clean));
    std::memset(g_uncached, 0, sizeof(g_uncached));
    g_plain.clear();
    g_plain[kInfraAoPhys + 0x94u] = g_plain[kInfraAoPhys + 0xD8u] = g_plain[kInfraAoPhys + 0xACu] = ~0u;
    g_plain[kTopckgenPhys + 0x80u] = (4u << 16) | (1u << 23);
    g_plain[kTopckgenPhys + 0xB0u] = (1u << 15) | (1u << 8); /* selected while closed: not in use yet */
    g_msdc_input = 4u;
    g_i2c_input = 0u;
    g_plain[kGicDisable] = kGicI2c5 | 1u;
    g_gic_busy = 0u;
    g_gic_stuck = false;
    g_plain[kApmixedPhys + 0x340u] = 1u;
    g_plain[kApmixedPhys + 0x344u] = 84u << 14;     /* 26 MHz x 84 = 2184 MHz */
    g_plain[kMsdcPll] = 0u;                         /* off: the card was its last user */
    g_plain[kMsdcPll + 4u] = (2u << 24) | 0xEC4ECu; /* 26 MHz x 59.08 / 4 = 384 MHz */
    g_plain[kMsdcPll + 0xCu] = 2u;
    g_pll_since = {};
    g_pll_dead = false;
    g_plain[kGpioPhys + 0x360u] = 0x11111000u;
    g_plain[kGpioPhys + 0x370u] = 1u;
    g_plain[kI2c5Phys + 0x20u] = 0x1234u;
    g_plain[kI2c5Phys + 0x2Cu] = 0x77u;
    std::memset(g_ldo, 0, sizeof(g_ldo));
    g_ldo[kLdo3Voltage] = 0x3Au;
    g_ldo[kLdo5Voltage] = 0x70u;
    g_card = {};
    g_offers_1v8 = g_offers_ddr = true;
    g_offers_sdr104 = false;
    g_fast_delays = 0xFFFFFC00u; /* as measured on the device */
    g_fast_answers = 0xFFFFFC3Fu;
    g_fast_bad_after = g_fast_bad_for = 0u;
    g_silent_fast_only = g_pads_stuck = false;
    g_plain[power::kSdPadPhys] = 0x01252011u;
    g_switch_fails = g_no_switch = false;
    g_silent_delays = 0u;
    g_good_delays = ~0u;
    g_ddr_bad_after = g_other_card = 0u;
    std::memset(g_msdc, 0, sizeof(g_msdc));
    g_msdc[msdc::kRegSdcCfg / 4u] = msdc::kSdcWidth4;
    g_i2c_errors = g_bad_crc_replies = g_fail_data = g_hang_data = g_writes = g_transfers = 0u;
    g_dma_stuck = false;
    g_ram_used = 0u;
    g_boot_args.clear();
    g_has_node = true;
    g_node_refs = 0;
    g_log.clear();
    g_registered = false;
    static const std::vector<uint8_t> media = [] {
        std::vector<uint8_t> v(static_cast<size_t>(kCardBlocks) * 512u);
        for (size_t i = 0; i < v.size(); ++i)
            v[i] = static_cast<uint8_t>((i * 31u) ^ (i >> 9));
        return v;
    }();
    g_media = media;
    g_may_write = g_card_dead = false;
    g_write_commands = g_stray_writes = g_busy = g_program_error = g_partial = g_writes_left = 0u;
    g_busy_after = 3u;
    msdc::g_ctl = {};
    power::g_top = power::g_infra = power::g_gpio = power::g_apmixed = power::g_pads = {};
    malum::mt6893_i2c::g_state = {};
}
} // namespace model

namespace model {
/* A card with a GPT, of which the driver may write the third partition. */
constexpr uint64_t kFirst = 24576u, kLast = 98303u;
/* The nested disk ends 1024 blocks before its partition does. */
constexpr uint64_t kNested = 8192u;
void share_card(const std::string &name = "macOS") {
    const auto gpt = testgpt::make(kCardBlocks, testgpt::shared(name));
    std::memcpy(g_media.data(), gpt.primary.data(), gpt.primary.size());
    std::memcpy(&g_media[g_media.size() - gpt.backup.size()], gpt.backup.data(), gpt.backup.size());
    const auto disk = testgpt::nested(kNested);
    std::memcpy(&g_media[kFirst * 512u], disk.data(), disk.size());
    g_boot_args = "rd=md0 malum_sd_write=" + testgpt::kMacId;
    g_may_first = kFirst;
    g_may_last = kLast;
    g_may_write = true;
}
/* Everything but the window is as it was. */
bool outside_unchanged(const std::vector<uint8_t> &before) {
    return std::memcmp(g_media.data(), before.data(), kFirst * 512u) == 0 &&
           std::memcmp(&g_media[(kLast + 1u) * 512u], &before[(kLast + 1u) * 512u],
                       before.size() - (kLast + 1u) * 512u) == 0;
}

} // namespace model
void malum::test_cache_clean(void *va, size_t len) noexcept {
    model::cache_clean(va, len);
}

/* The first stage's use of the driver (boards/experimental/retroid-pocket-4-pro/boot/start): with the bootloader's leftovers instead of Linux's. */
#include "../boards/experimental/retroid-pocket-4-pro/boot/start/bare.h"
#include "../boards/experimental/retroid-pocket-4-pro/boot/start/store.h"
#define g_descriptors (*reinterpret_cast<msdc::DescriptorSet *>(&model::g_ram[0x8000]))
namespace {
uint64_t dma_address(const void *at) noexcept {
    return model::kRam + static_cast<uint64_t>(static_cast<const uint8_t *>(at) - model::g_ram);
}
} // namespace
static uint8_t *const g_bounce = &model::g_ram[0x10000];
#include "../boards/experimental/retroid-pocket-4-pro/boot/start/card.inc"

/* Kernel functions */
extern "C" {
const uint64_t kpi_vtable_IOBlockStorageDevice[1024] = {};
const uint64_t kpi_vtable_OSMetaClass[256] = {};
const OSMetaClass kpi_gMetaClass_IOBlockStorageDevice = {};
uint8_t g_resources[64], g_node[64];

void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *a, size_t n) {
    uint64_t v[12] = {};
    for (size_t i = 0; i < n && i < 12u; ++i)
        v[i] = a[i];
    char line[512];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
    std::snprintf(line, sizeof(line), fmt, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10],
                  v[11]);
#pragma clang diagnostic pop
    model::g_log += line;
    if (std::getenv("MT6893_TEST_LOG")) std::fputs(line, stdout);
}
void kpi_IODelay(unsigned us) {
    model::g_now_us += us;
}
void kpi_IOSleep(unsigned ms) {
    model::g_now_us += ms * 1000u;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = ++model::g_now_us;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns / 1000u;
}
int kpi_assert_wait_deadline(void *event, uint32_t, uint64_t deadline) {
    CHECK(event != nullptr);
    if (deadline > model::g_now_us) model::g_now_us = deadline;
    return kThreadWaiting;
}
int kpi_thread_block(void (*)(void *, int)) {
    return 0;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
}
void kpi_IOFreeData(void *p, size_t) {
    std::free(p);
}
void *kpi_IOMallocData(size_t n) {
    return std::malloc(n);
}
IOLock *kpi_IOLockAlloc() {
    return new IOLock{false};
}
void kpi_IOLockLock(IOLock *l) {
    CHECK(!l->held);
    l->held = true;
}
void kpi_IOLockUnlock(IOLock *l) {
    l->held = false;
}
char *kpi_PE_boot_args() {
    return model::g_boot_args.data();
}
/* As XNU does it: a bare name is the number 1, a value that is not a number is copied as text, whatever the caller
 * wanted, and the last of several wins. */
int kpi_PE_parse_boot_argn(const char *name, void *out, int size) {
    int found = 0;
    std::istringstream words((model::g_slow ? "malum_sd_ddr=0 " : "") + model::g_boot_args);
    for (std::string word; words >> word;) {
        const size_t equals = word.find('=');
        if (word.substr(0, equals) != name) continue;
        const std::string value = equals == std::string::npos ? "1" : word.substr(equals + 1u);
        char *end = nullptr;
        const int number = static_cast<int>(std::strtoll(value.c_str(), &end, 0));
        if (!value.empty() && *end == '\0')
            std::memcpy(out, &number, sizeof(number));
        else
            std::snprintf(static_cast<char *>(out), static_cast<size_t>(size), "%s", value.c_str());
        found = 1;
    }
    return found;
}
uintptr_t kpi_ml_io_map(uint64_t pa, uint64_t n) {
    (void)model::ram(pa, n);
    for (uint64_t at = pa - model::kRam; at < pa - model::kRam + n; at += 4096u)
        model::g_uncached[at / 4096u] = true;
    return reinterpret_cast<uintptr_t>(model::g_ram + (pa - model::kRam));
}
IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(IOOptionBits, size_t n, size_t align) {
    model::g_ram_used = (model::g_ram_used + align - 1u) & ~(align - 1u);
    if (model::g_ram_used + n > model::kRamBytes) return nullptr;
    auto *p = model::g_ram + model::g_ram_used;
    model::g_ram_used += n;
    return reinterpret_cast<IOBufferMemoryDescriptor *>(p);
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *b) {
    return b;
}
IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *, IODirection) {
    return 0;
}
IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *, IODirection) {
    return 0;
}
addr64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(IOMemoryDescriptor *m, IOByteCount, IOByteCount *n,
                                                          IOOptionBits) {
    *n = model::kRamBytes;
    return model::kRam + static_cast<uint64_t>(reinterpret_cast<uint8_t *>(m) - model::g_ram);
}
OSDictionary *kpi_IOBSDNameMatching(const char *name, OSDictionary *) {
    CHECK(model::g_registered);
    model::g_media_name = name;
    return reinterpret_cast<OSDictionary *>(g_resources);
}
void *kpi_IOService_getMatchingServices(OSDictionary *) {
    return g_resources;
}
const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *o, const char *) {
    return o;
}
OSObject *kpi_OSCollectionIterator_getNextObject(void *) {
    const bool there = model::g_media_name == "disk0" || model::g_media_name == "disk0s1";
    return there ? reinterpret_cast<OSObject *>(g_resources) : nullptr;
}
OSObject *kpi_IORegistryEntry_copyProperty(const void *, const char *) {
    return reinterpret_cast<OSObject *>(g_resources);
}
uint64_t kpi_OSNumber_unsigned64BitValue(const OSObject *) {
    return 4194304u;
}
void kpi_OSObject_release(const OSObject *o) {
    if (reinterpret_cast<const uint8_t *>(o) == g_node) --model::g_node_refs;
}
const IORegistryPlane *kpi_IORegistryEntry_getPlane(const char *name) {
    return std::strcmp(name, "IODeviceTree") == 0 ? reinterpret_cast<const IORegistryPlane *>(g_node)
                                                  : nullptr;
}
IORegistryEntry *kpi_IORegistryEntry_fromPath(const char *path, const IORegistryPlane *, char *, int *,
                                              IORegistryEntry *) {
    if (!model::g_has_node || std::strcmp(path, "/arm-io/mt6893-msdc1") != 0) return nullptr;
    ++model::g_node_refs;
    return reinterpret_cast<IORegistryEntry *>(g_node);
}
IODirection kpi_IOMemoryDescriptor_getDirection(const IOMemoryDescriptor *m) {
    return m->direction;
}
IOByteCount kpi_IOMemoryDescriptor_getLength(const IOMemoryDescriptor *m) {
    return m->bytes.size();
}
IOByteCount kpi_IOMemoryDescriptor_readBytes(IOMemoryDescriptor *m, IOByteCount at, void *out,
                                             IOByteCount n) {
    std::memcpy(out, m->bytes.data() + at, n);
    return n;
}
IOByteCount kpi_IOMemoryDescriptor_writeBytes(IOMemoryDescriptor *m, IOByteCount at, const void *in,
                                              IOByteCount n) {
    std::memcpy(m->bytes.data() + at, in, n);
    return n;
}
void *kpi_OSMetaClass_preModLoad(const char *) {
    return nullptr;
}
int kpi_OSMetaClass_postModLoad(void *) {
    return 0;
}
void kpi_OSMetaClass_ctor(OSMetaClass *, const char *, const OSMetaClass *, unsigned) {}
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *) {}
void kpi_IOBlockStorageDevice_ctor(void *, const OSMetaClass *) {}
bool kpi_IOBlockStorageDevice_init(void *, OSDictionary *) {
    return true;
}
void kpi_IORegistryEntry_setName(void *, const char *, const IORegistryPlane *) {}
bool kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) {
    return true;
}
bool kpi_IORegistryEntry_setPropU64(void *, const char *, uint64_t, unsigned) {
    return true;
}
bool kpi_IORegistryEntry_setPropObj(void *, const char *, OSObject *) {
    return true;
}
OSObject *kpi_OSDictionary_withCapacity(unsigned) {
    return nullptr;
}
bool kpi_OSDictionary_setObject(OSObject *, const char *, const OSObject *) {
    return true;
}
OSObject *kpi_OSString_withCString(const char *) {
    return nullptr;
}
IOService *kpi_IOService_getResourceService() {
    return reinterpret_cast<IOService *>(g_resources);
}
bool kpi_IOService_attach(IOService *, IOService *) {
    return true;
}
bool kpi_IOService_start(IOService *, IOService *) {
    return true;
}
void kpi_IOService_registerService(IOService *, IOOptionBits) {
    model::g_registered = true;
}
}

namespace {
struct Result {
    int calls = 0;
    IOReturn status = 0;
    uint64_t bytes = 0u;
};
void completed(void *target, void *, IOReturn status, uint64_t bytes) {
    auto *r = static_cast<Result *>(target);
    ++r->calls;
    r->status = status;
    r->bytes = bytes;
    CHECK(!msdc::g_ctl.lock->held); /* the callback may start the next request */
}

IOReturn request(IOMemoryDescriptor &m, uint64_t block, uint64_t count, Result &result) {
    IOStorageCompletion completion{&result, completed, nullptr};
    using Fn = IOReturn (*)(void *, IOMemoryDescriptor *, uint64_t, uint64_t, IOStorageAttributes *,
                            IOStorageCompletion *);
    auto fn = reinterpret_cast<Fn>(msdc::g_vptr[kpi::kSlotBlkDoAsyncReadWrite]);
    return fn(nullptr, &m, block, count, nullptr, &completion);
}

bool logged(const char *text) {
    return model::g_log.find(text) != std::string::npos;
}

void test_start_and_read() {
    model::reset();
    CHECK(msdc::register_service());
    CHECK(model::g_node_refs == 0);
    CHECK(model::g_card.power_cycles == 1u && model::g_ldo[power::kLdo3Voltage] == power::kLdo3At3v3);
    CHECK(model::g_ldo[power::kLdo5Voltage] == 0x70u); /* the card supply's voltage is not touched */
    CHECK(model::g_msdc_input == power::kMsdc1FromMsdcPll);
    CHECK(model::g_plain[model::kGicDisable] == 1u); /* only the I2C5 interrupt was turned off */
    CHECK(model::g_card.high_speed && model::g_card.width == 4u);
    CHECK(msdc::g_ctl.block_count == model::kCardBlocks && msdc::g_ctl.card_clock_hz == 47999984u);
    CHECK(logged("SanDisk") && logged("whole card, read only"));
    CHECK(!model::g_registered); /* no APFS on it: only after the root is found */
    msdc::root_device_resolved();
    CHECK(model::g_registered);

    IOMemoryDescriptor m{std::vector<uint8_t>(300u * 512u), kIODirectionIn};
    Result r;
    CHECK(request(m, 77u, 300u, r) == kIOReturnSuccess);
    CHECK(r.calls == 1 && r.status == kIOReturnSuccess && r.bytes == 300u * 512u);
    CHECK(std::memcmp(m.bytes.data(), &model::g_media[77u * 512u], m.bytes.size()) == 0);
    Result last;
    IOMemoryDescriptor one{std::vector<uint8_t>(512u), kIODirectionIn};
    CHECK(request(one, model::kCardBlocks - 1u, 1u, last) == kIOReturnSuccess &&
          last.status == kIOReturnSuccess);
}

void test_requests_are_checked() {
    model::reset();
    CHECK(msdc::register_service());
    Result r;
    IOMemoryDescriptor m{std::vector<uint8_t>(1024u), kIODirectionIn};
    CHECK(request(m, model::kCardBlocks, 1u, r) == kIOReturnBadArgument);
    CHECK(request(m, model::kCardBlocks - 1u, 2u, r) == kIOReturnBadArgument);
    CHECK(request(m, 0u, 3u, r) == kIOReturnBadArgument);
    CHECK(request(m, 0u, 0u, r) == kIOReturnBadArgument);
    CHECK(request(m, ~0ULL, 2u, r) == kIOReturnBadArgument);
    m.direction = kIODirectionOut;
    CHECK(request(m, 0u, 2u, r) == kIOReturnNotWritable);
    m.direction = kIODirectionIn;
    model::g_card.present = false;
    CHECK(request(m, 0u, 2u, r) == kIOReturnOffline);
    CHECK(r.calls == 0 && model::g_writes == 0u);
}

IOReturn synchronize() {
    using Fn = IOReturn (*)(void *);
    return reinterpret_cast<Fn>(msdc::g_vptr[kpi::kSlotBlkDoSynchronizeCache])(nullptr);
}
bool write_protected() {
    using Fn = IOReturn (*)(void *, bool *);
    bool out = false;
    CHECK(reinterpret_cast<Fn>(msdc::g_vptr[kpi::kSlotBlkReportWriteProtection])(nullptr, &out) == 0);
    return out;
}

uint64_t asked(uint32_t slot) {
    using Fn = IOReturn (*)(void *, uint64_t *);
    uint64_t out = 0u;
    CHECK(reinterpret_cast<Fn>(msdc::g_vptr[slot])(nullptr, &out) == 0);
    return out;
}

void test_nested_disk() {
    using namespace model;
    reset();
    share_card();
    const std::vector<uint8_t> before = g_media;
    CHECK(msdc::register_service());
    CHECK(logged("partition 3 'macOS': 8192 blocks of 4096 bytes from sector 24576, WRITABLE"));
    CHECK(!write_protected() && g_write_commands == 0u);
    CHECK(asked(kpi::kSlotBlkReportBlockSize) == 4096u &&
          asked(kpi::kSlotBlkReportMaxValidBlock) == kNested - 1u);
    /* macOS may do what it likes to its own disk, partition table and last block included. */
    for (const auto &[block, count] : {std::pair<uint64_t, uint64_t>{0u, 1u},
                                       {0u, 40u},
                                       {kNested - 1u, 1u},
                                       {kNested - 40u, 40u},
                                       {5001u, 16u}}) {
        IOMemoryDescriptor m{std::vector<uint8_t>(count * 4096u, static_cast<uint8_t>(block + count)),
                             kIODirectionOut};
        for (size_t i = 0; i < m.bytes.size(); i += 512u)
            m.bytes[i] = static_cast<uint8_t>(i / 512u);
        Result r;
        CHECK(request(m, block, count, r) == kIOReturnSuccess && r.status == kIOReturnSuccess);
        CHECK(r.calls == 1 && r.bytes == count * 4096u && g_busy == 0u && g_card.state == 4u);
        CHECK(std::memcmp(&g_media[24576u * 512u + block * 4096u], m.bytes.data(), m.bytes.size()) == 0);
        IOMemoryDescriptor back{std::vector<uint8_t>(count * 4096u), kIODirectionIn};
        Result b;
        CHECK(request(back, block, count, b) == kIOReturnSuccess && b.status == kIOReturnSuccess &&
              back.bytes == m.bytes);
    }
    CHECK(outside_unchanged(before));
    CHECK(std::memcmp(&g_media[(kFirst + kNested * 8u) * 512u], &before[(kFirst + kNested * 8u) * 512u],
                      8192u * 512u) == 0); /* and the rest of the partition behind the nested disk */
    const uint32_t commands = g_write_commands, transfers = g_transfers;
    const std::vector<uint8_t> after = g_media;
    for (const IODirection dir : {kIODirectionOut, kIODirectionIn}) {
        for (const auto &[block, count, bytes] : {std::tuple<uint64_t, uint64_t, size_t>{kNested, 1u, 4096u},
                                                  {kNested - 1u, 2u, 8192u},
                                                  {~0ULL, 1u, 4096u},
                                                  {1ULL << 61, 1u, 4096u}, /* 8 times this is sector 0 */
                                                  {(1ULL << 61) - 1024u, 1u, 4096u},
                                                  {0u, (1ULL << 61) + 1u, 4096u},
                                                  {0u, 0u, 0u},
                                                  {1u, 1u, 512u}, /* buffers that are not whole blocks */
                                                  {1u, 1u, 4095u},
                                                  {1u, 1u, 4608u},
                                                  {1u, 1u, 8192u},
                                                  {1u, 2u, 4096u}}) {
            IOMemoryDescriptor m{std::vector<uint8_t>(bytes, 0xEEu), dir};
            Result r;
            CHECK(request(m, block, count, r) == kIOReturnBadArgument && r.calls == 0);
        }
    }
    CHECK(g_write_commands == commands && g_transfers == transfers && g_media == after);
    CHECK(synchronize() == kIOReturnSuccess);

    /* The same disk, read only. */
    reset();
    share_card();
    g_may_write = false;
    g_boot_args = "rd=md0 malum_sd_read=" + testgpt::kMacId;
    CHECK(msdc::register_service() && logged("from sector 24576, read only") && write_protected());
    IOMemoryDescriptor m{std::vector<uint8_t>(4096u), kIODirectionIn};
    Result r;
    CHECK(request(m, 7u, 1u, r) == kIOReturnSuccess && r.status == kIOReturnSuccess);
    CHECK(std::memcmp(m.bytes.data(), &g_media[24576u * 512u + 7u * 4096u], 4096u) == 0);
    m.direction = kIODirectionOut;
    Result w;
    CHECK(request(m, 7u, 1u, w) == kIOReturnNotWritable && w.calls == 0 && g_write_commands == 0u);
}

void test_last_check_alone() {
    using namespace model;
    reset();
    share_card();
    const std::vector<uint8_t> before = g_media;
    CHECK(msdc::register_service());
    for (const auto &[lba, blocks] : {std::pair<uint32_t, uint32_t>{0u, 1u},
                                      {static_cast<uint32_t>(kFirst) - 1u, 2u},
                                      {static_cast<uint32_t>(kLast), 2u},
                                      {16384u, 128u}}) {
        CHECK(!msdc::data_command(blocks > 1u ? 25u : 24u, lba, true, 512u, blocks) && logged("not sent"));
        CHECK(!msdc::transfer_once(lba, blocks, true));
        g_log.clear();
        CHECK(!msdc::transfer_blocks(lba, blocks, true) &&
              !logged("supply was")); /* stopped before issue() */
    }
    /* A block count that changes between the driver and the register. */
    reg(msdc::kRegBlkNum) = 2u;
    CHECK(!msdc::issue(msdc::encode_data_cmd(24u, true, 512u, 1u), static_cast<uint32_t>(kLast), true));
    reg(msdc::kRegBlkNum) = 128u;
    CHECK(!msdc::issue(msdc::encode_data_cmd(25u, true, 512u, 2u), static_cast<uint32_t>(kLast) - 1u, true));
    for (const uint8_t index : {27u, 28u, 32u, 33u, 38u, 42u, 56u}) /* CSD, write protection, erase, lock */
        CHECK(!msdc::command(index, static_cast<uint32_t>(kFirst), msdc::RespType::R1));
    CHECK(g_write_commands == 0u && g_media == before);
    /* A disk that is set up wrongly: the request check, too, looks at the card's sectors. */
    msdc::g_ctl.disk.offset = 16384u;
    IOMemoryDescriptor m{std::vector<uint8_t>(4096u, 1u), kIODirectionOut};
    Result bad, good;
    CHECK(request(m, 0u, 1u, bad) == kIOReturnNotWritable && g_write_commands == 0u);
    msdc::g_ctl.disk.offset = kFirst;
    CHECK(request(m, 9u, 1u, good) == kIOReturnSuccess && good.status == kIOReturnSuccess);
}

void test_no_disk() {
    using namespace model;
    const std::string id = testgpt::kMacId;
    const auto no_disk = [](const char *why, const std::function<void()> &change) {
        reset();
        share_card();
        g_may_write = false;
        change();
        const std::vector<uint8_t> before = g_media;
        CHECK(!msdc::register_service() && logged("no disk for macOS: ") && logged(why) &&
              !logged("WRITABLE"));
        if (!logged(why)) std::fprintf(stderr, "wanted %s, log was:\n%s", why, g_log.c_str());
        msdc::root_device_resolved();
        CHECK(!g_registered && !msdc::g_ctl.window.open && g_write_commands == 0u && g_media == before);
        CHECK(!msdc::transfer_blocks(kFirst, 1u, true));
    };
    for (const std::string &args :
         {std::string("=1"), std::string("=no"), std::string("=0"), std::string(""), "=" + id + "x",
          "=" + id + " malum_sd_write=" + id, "=" + id + " malum_sd_read=" + id})
        no_disk("not one partition GUID", [&] { g_boot_args = "malum_sd_write" + args; });
    no_disk("not of our own type", [] { g_boot_args = "malum_sd_write=" + testgpt::kDebianId; });
    no_disk("not of our own type", [] { g_boot_args = "malum_sd_read=" + testgpt::kBootId; });
    no_disk("no partition has this GUID",
            [] { g_boot_args = "malum_sd_write=0A1B2C3D-4E5F-6071-8293-A4B5C6D7E8F8"; });
    no_disk("primary GPT header", [] { g_media[512u + 40u] ^= 1u; });
    no_disk("backup GPT header", [] { g_media[g_media.size() - 512u + 40u] ^= 1u; });
    no_disk("wrong CRC", [] { g_media[1024u + 128u * 2u + 32u] ^= 8u; });
    no_disk("no plain protective MBR", [] { std::memset(g_media.data(), 0, 34u * 512u); });
    no_disk("holds no nested disk", [] { std::memset(&g_media[kFirst * 512u], 0, 8192u); });
    no_disk("larger than its partition", [] {
        const auto disk = testgpt::nested(9217u);
        std::memcpy(&g_media[kFirst * 512u], disk.data(), disk.size());
    });
    no_disk("nested disk's GPT header", [] { g_media[kFirst * 512u + 4096u + 41u] ^= 1u; });

    no_disk("malum_sd_power=0", [] {
        g_boot_args += " malum_sd_power=0";
        g_ldo[power::kLdo3Control] = g_ldo[power::kLdo5Control] = 0x44u; /* supplies already on */
    });

    /* Without an argument: the whole card, never writable. */
    reset();
    share_card();
    g_may_write = false;
    g_boot_args = "rd=md0";
    const std::vector<uint8_t> before = g_media;
    CHECK(msdc::register_service() && logged("whole card, read only") && write_protected());
    CHECK(asked(kpi::kSlotBlkReportBlockSize) == 512u &&
          asked(kpi::kSlotBlkReportMaxValidBlock) == kCardBlocks - 1u);
    for (const uint64_t block : {uint64_t{0u}, uint64_t{16384u}, kFirst, kLast}) {
        IOMemoryDescriptor m{std::vector<uint8_t>(512u, 0xA5u), kIODirectionOut};
        Result r;
        CHECK(request(m, block, 1u, r) == kIOReturnNotWritable && r.calls == 0);
    }
    CHECK(logged("refused write 1: 1 sectors at 0 ") && g_write_commands == 0u && g_media == before);
    CHECK(synchronize() == kIOReturnSuccess);
}

void test_write_errors() {
    using namespace model;
    reset();
    share_card();
    const std::vector<uint8_t> before = g_media;
    CHECK(msdc::register_service());
    uint8_t fill = 1u;
    const auto write = [&](uint32_t blocks) {
        IOMemoryDescriptor m{std::vector<uint8_t>(blocks * 4096u, ++fill), kIODirectionOut};
        Result r;
        CHECK(request(m, 9u, blocks, r) == kIOReturnSuccess && r.calls == 1 && g_busy == 0u);
        const bool stored = std::memcmp(&g_media[(kFirst + 72u) * 512u], m.bytes.data(), m.bytes.size()) == 0;
        CHECK(r.status != kIOReturnSuccess || stored); /* success means that it is on the card */
        return r.status;
    };
    for (const uint32_t blocks : {40u, 1u}) {
        for (const uint32_t events : {msdc::kIntDataCrc, msdc::kIntDataTimeout, msdc::kIntDmaProtect}) {
            for (g_partial = 0u; g_partial < 200u; g_partial += 5u) {
                g_fail_data = 1u;
                g_fail_events = events;
                CHECK(write(blocks) == kIOReturnSuccess);
            }
        }
        g_hang_data = 1u;
        CHECK(write(blocks) == kIOReturnSuccess);
        g_program_error = 1u; /* found only after the data was accepted */
        CHECK(write(blocks) == kIOReturnSuccess && g_program_error == 0u);
        g_program_error = 3u;
        CHECK(write(blocks) == kIOReturnIOError && g_program_error == 0u);
        CHECK(write(blocks) == kIOReturnSuccess);
    }
    /* CMD24 is never needed for 4096-byte blocks, but the write test uses it. */
    for (uint32_t i = 0u; i < msdc::kBlockSize; ++i)
        msdc::g_ctl.bounce_va[i] = 0x3Cu;
    g_fail_data = g_program_error = 1u;
    g_fail_events = msdc::kIntDataCrc;
    CHECK(msdc::transfer_blocks(kLast, 1u, true) && g_media[kLast * 512u] == 0x3Cu && g_busy == 0u);
    g_busy_after = 1500u; /* a slow card, more than a second */
    CHECK(write(8u) == kIOReturnSuccess && write(1u) == kIOReturnSuccess);
    CHECK(outside_unchanged(before));

    g_busy_after = 100000000u; /* never done */
    IOMemoryDescriptor m{std::vector<uint8_t>(4096u, 0x77u), kIODirectionOut};
    Result r;
    CHECK(request(m, 9u, 1u, r) == kIOReturnSuccess && r.status == kIOReturnIOError);
    CHECK(logged("no more writes") && synchronize() == kIOReturnIOError);
    const uint32_t commands = g_write_commands;
    Result again;
    CHECK(request(m, 9u, 1u, again) == kIOReturnSuccess && again.status == kIOReturnIOError);
    CHECK(g_write_commands == commands);
}

/* Random requests, sizes, places and failures. The model holds every write command against the partition; here every
 * request is held against its own sum, and every finished one against the card's contents. */
void test_random_writes() {
    using namespace model;
    for (uint32_t seed = 1u; seed <= 6u; ++seed) {
        std::mt19937_64 rng(seed);
        reset();
        share_card();
        CHECK(msdc::register_service());
        std::vector<uint8_t> expected = g_media;
        const bool dies = seed > 3u;
        uint32_t done = 0u, refused = 0u, failed = 0u;
        if (dies) g_writes_left = static_cast<uint32_t>(100u + rng() % 200u);
        for (int n = 0; n < 1500; ++n) {
            const uint64_t count = 1u + rng() % ((rng() & 7u) ? 4u : 60u);
            uint64_t block = rng() % kNested;
            if (rng() % 3u == 0u)
                block = kNested - count + rng() % 5u - 2u; /* the last block, and one or two over */
            if (rng() % 8u == 0u) block = rng() % 40u;
            if (rng() % 8u == 0u) block = (1ULL << 61) * (rng() % 8u) + kNested + rng() % 20000u;
            if (rng() % 40u == 0u) block = rng();
            uint64_t bytes = count * 4096u;
            const bool odd = rng() % 10u == 0u;
            if (odd) bytes = (rng() & 1u) ? bytes + 512u * (1u + rng() % 7u) : bytes - 1u - rng() % 4096u;
            g_partial = static_cast<uint32_t>(rng() % 130u);
            g_busy_after = static_cast<uint32_t>(rng() % 6u);
            g_fail_events = (rng() & 1u) ? msdc::kIntDataCrc : msdc::kIntDataTimeout;
            const uint32_t luck = static_cast<uint32_t>(rng() % 40u);
            g_fail_data = luck < 3u ? luck + 1u : 0u;
            g_hang_data = luck == 3u;
            g_program_error = luck > 3u && luck < 8u ? luck - 3u : 0u;
            IOMemoryDescriptor m{std::vector<uint8_t>(bytes), kIODirectionOut};
            for (size_t i = 0; i < m.bytes.size(); ++i)
                m.bytes[i] = static_cast<uint8_t>(static_cast<size_t>(n) + i / 512u);
            const uint32_t commands = g_write_commands;
            Result r;
            const IOReturn rc = request(m, block, count, r);
            if (odd || static_cast<unsigned __int128>(block) + count > kNested) {
                CHECK(rc == kIOReturnBadArgument && r.calls == 0 && g_write_commands == commands);
                ++refused;
                continue;
            }
            CHECK(rc == kIOReturnSuccess && r.calls == 1);
            const uint64_t at = 24576u * 512u + block * 4096u;
            if (r.status == kIOReturnSuccess) {
                std::memcpy(&expected[at], m.bytes.data(), m.bytes.size());
                ++done;
            } else { /* old or new data, sector by sector, and nothing else */
                ++failed;
                for (uint64_t b = 0u; b < bytes; b += 512u) {
                    uint8_t *const now = &g_media[at + b], *const old = &expected[at + b];
                    CHECK(std::memcmp(now, old, 512u) == 0 || std::memcmp(now, &m.bytes[b], 512u) == 0);
                    std::memcpy(old, now, 512u);
                }
            }
        }
        CHECK(g_media == expected && g_stray_writes == 0u && g_card_dead == dies);
        CHECK(done > 50u && refused > 200u && failed > 0u);
    }
}

void scratch_card(const std::string &run) {
    model::share_card("MALUM-SCRATCH");
    model::g_boot_args += " malum_sd_write_test=" + run;
}

void test_scratch_test() {
    using namespace model;
    reset();
    scratch_card("7");
    const std::vector<uint8_t> before = g_media;
    CHECK(!msdc::register_service() && logged("run 7: 0 of 11 writes outside") && logged("run 7 PASSED"));
    CHECK(outside_unchanged(before) && g_write_commands >= 21u && !g_registered);
    uint64_t words[3];
    std::memcpy(words, &g_media[kLast * 512u], sizeof(words));
    CHECK(words[0] == msdc::kTestMark && words[1] == kLast && words[2] == 7u);
    const std::vector<uint8_t> once = g_media;

    /* The same card again: not with the same number, and a card that stores nothing does not pass with a new one. */
    const auto again = [&](const char *run, bool drop) {
        reset();
        g_media = once;
        g_boot_args = "rd=md0 malum_sd_write=" + testgpt::kMacId + " malum_sd_write_test=" + run;
        g_may_first = kFirst;
        g_may_last = kLast;
        g_may_write = true;
        g_drop_writes = drop;
        CHECK(!msdc::register_service());
    };
    again("7", false);
    CHECK(logged("no write test") && !logged("PASSED") && g_write_commands == 0u);
    again("8", true);
    CHECK(logged("DIFFERENT DATA") && logged("run 8 FAILED") && !logged("PASSED") && g_media == once);
    again("8", false);
    CHECK(logged("run 8 PASSED"));

    reset();
    scratch_card("1");
    g_program_error = 1000u;
    CHECK(!msdc::register_service() && logged("FAILED") && !logged("PASSED"));

    reset(); /* read only wins */
    share_card("MALUM-SCRATCH");
    g_may_write = false;
    g_boot_args = "rd=md0 malum_sd_write_test=1 malum_sd_read=" + testgpt::kMacId;
    CHECK(!msdc::register_service() && logged("no write test") && g_write_commands == 0u);
    for (const char *run : {"no", "0", "", "-1", "1x", "1000000000", "1 malum_sd_write_test=2"}) {
        reset();
        scratch_card(run);
        CHECK(msdc::register_service() && g_write_commands == 0u);
    }
    reset();
    share_card("macOS"); /* a real installation is never the target */
    g_boot_args += " malum_sd_write_test=1";
    CHECK(!msdc::register_service() && logged("no write test") && g_write_commands == 0u);
}

void test_write_speed() {
    using namespace model;
    reset();
    share_card("MALUM-SCRATCH");
    std::memset(&g_media[kFirst * 512u], 0xA5, 65536u); /* no disk in it, as on the real card */
    g_boot_args += " malum_sd_write_speed=1";
    const std::vector<uint8_t> before = g_media;
    CHECK(!msdc::register_service() && !g_registered);
    CHECK(logged("1024 blocks: ok") && logged("1024 blocks, not aligned: ok") &&
          logged("1024 blocks, CMD23: ok") && !msdc::g_ctl.use_count);
    CHECK(outside_unchanged(before) && !msdc::can_write());
    reset();
    share_card("macos"); /* never a real installation */
    g_boot_args += " malum_sd_write_speed=1";
    CHECK(!msdc::register_service() && logged("no speed test") && g_write_commands == 0u);
}

/* The window is wrong by one sector: the test must notice without writing anything out there. */
void test_probes_do_not_write() {
    using namespace model;
    for (const uint64_t shift : {0u, 1u}) {
        reset();
        share_card("MALUM-SCRATCH");
        CHECK(msdc::register_service());
        g_boot_args = "rd=md0";
        const std::vector<uint8_t> before = g_media;
        g_log.clear();
        msdc::g_ctl.block_count = kLast + 1u;           /* now the two places at the card's end lie inside */
        msdc::g_ctl.window.first = shift ? kFirst : 1u; /* and two at its start */
        msdc::write_test(9u);
        CHECK(logged(shift ? " 2 of 11" : " 4 of 11") && logged("write test FAILED") && !logged("PASSED"));
        CHECK(g_write_commands == 0u && g_media == before);
    }
}

IOReturn write_blocks(uint64_t block, uint64_t count, uint8_t fill) {
    IOMemoryDescriptor m{std::vector<uint8_t>(count * 4096u, fill), kIODirectionOut};
    Result r;
    CHECK(request(m, block, count, r) == kIOReturnSuccess && r.calls == 1);
    const bool stored =
        std::memcmp(&model::g_media[24576u * 512u + block * 4096u], m.bytes.data(), m.bytes.size()) == 0;
    CHECK(r.status != kIOReturnSuccess || stored);
    return r.status;
}
IOReturn read_blocks(uint64_t block, uint64_t count) {
    IOMemoryDescriptor m{std::vector<uint8_t>(count * 4096u), kIODirectionIn};
    Result r;
    CHECK(request(m, block, count, r) == kIOReturnSuccess && r.calls == 1);
    const bool same =
        std::memcmp(&model::g_media[24576u * 512u + block * 4096u], m.bytes.data(), m.bytes.size()) == 0;
    CHECK(r.status != kIOReturnSuccess || same);
    return r.status;
}

/* Writes with CMD23 instead of CMD12, with every kind of failure. */
void test_counted_writes() {
    using namespace model;
    for (const uint32_t failing : {0u, 23u, 25u, 13u}) {
        for (const Fault fault : {kNotReceived, kAnswerLost, kAnswerDamaged, kErrorBits}) {
            reset();
            share_card();
            CHECK(msdc::register_service() && msdc::g_ctl.takes_count);
            msdc::g_ctl.use_count = true;
            g_illegal_ok = failing != 0u;
            const std::vector<uint8_t> before = g_media;
            uint32_t left = 1u, stops = 0u;
            g_command_fault = [&](uint32_t index) {
                stops += index == 12u;
                return failing && index == failing && left && left-- ? fault : kNone;
            };
            CHECK(write_blocks(20u, 40u, 0x3Cu) == kIOReturnSuccess);
            CHECK(outside_unchanged(before) && (failing || stops == 0u));
            CHECK(write_blocks(90u, 1u, 0x3Du) == kIOReturnSuccess &&
                  read_blocks(20u, 40u) == kIOReturnSuccess);
            g_command_fault = nullptr;
        }
    }
}

void test_command_faults() {
    using namespace model;
    reset();
    share_card();
    const std::vector<uint8_t> before = g_media;
    CHECK(msdc::register_service());
    uint32_t left = 0u, which = 0u;
    Fault fault = kNone;
    g_command_fault = [&](uint32_t index) { return index == which && left ? (--left, fault) : kNone; };
    uint8_t fill = 0u;
    for (const uint32_t index : {12u, 13u, 25u}) {
        for (const Fault f : {kNotReceived, kAnswerLost, kAnswerDamaged, kErrorBits}) {
            which = index;
            fault = f;
            left = 1u;
            const uint32_t commands = g_write_commands;
            CHECK(write_blocks(20u, 3u, ++fill) == kIOReturnSuccess && left == 0u && g_busy == 0u);
            CHECK(g_write_commands - commands ==
                  (index == 25u && f == kNotReceived ? 1u : 2u)); /* written again */
        }
    }
    for (const uint32_t index : {12u, 18u}) {
        for (const Fault f : {kNotReceived, kAnswerLost, kAnswerDamaged}) {
            which = index;
            fault = f;
            left = 1u;
            CHECK(read_blocks(20u, 3u) == kIOReturnSuccess && left == 0u);
            CHECK(read_blocks(30u, 3u) == kIOReturnSuccess);
        }
    }
    for (const uint32_t index : {17u, 24u}) {
        for (const Fault f : {kNotReceived, kAnswerLost, kAnswerDamaged}) {
            which = index;
            fault = f;
            left = 1u;
            CHECK(msdc::transfer_blocks(kFirst + 9u, 1u, index == 24u) && left == 0u);
        }
    }
    /* The card says at the end of the write that it did not store the data. */
    which = 12u;
    fault = kErrorBits;
    left = 3u;
    CHECK(write_blocks(40u, 2u, 0x99u) == kIOReturnIOError && left == 0u);
    /* This one request failed; the card is fine, so later ones go on. */
    CHECK(synchronize() == kIOReturnSuccess && write_blocks(41u, 1u, 0x9Au) == kIOReturnSuccess);
    CHECK(outside_unchanged(before) && g_illegal == 0u);

    /* The argument register does not hold what was written to it: inside the window, and out of it. */
    for (const uint32_t flip : {8u, 1u << 16, 1u << 31}) {
        const std::vector<uint8_t> now = g_media;
        for (uint32_t i = 0u; i < 512u; ++i)
            msdc::g_ctl.bounce_va[i] = 0x31u;
        const uint32_t commands = g_write_commands;
        g_arg_flip = flip;
        CHECK(!msdc::data_command(24u, static_cast<uint32_t>(kFirst) + 800u, true, 512u, 1u));
        CHECK(g_write_commands == commands && g_media == now);
    }
}

void test_random_command_faults() {
    using namespace model;
    uint32_t ok = 0u, failed = 0u, off = 0u;
    for (uint32_t seed = 1u; seed <= 24u; ++seed) {
        std::mt19937_64 rng(seed);
        reset();
        share_card();
        CHECK(msdc::register_service());
        const std::vector<uint8_t> before = g_media;
        const uint32_t rate = seed % 3u == 0u ? 3u : 40u;
        g_illegal_ok = true; /* after a card that did not come back, reads still try */
        g_command_fault = [&](uint32_t index) {
            const bool mine = index == 12u || index == 13u || (index >= 17u && index <= 25u);
            return mine && rng() % rate == 0u ? static_cast<Fault>(1u + rng() % 4u) : kNone;
        };
        for (int n = 0; n < 200; ++n) {
            const uint64_t count = 1u + rng() % 60u, block = rng() % (kNested - count);
            if (rng() % 20u == 0u) {
                g_fail_data = 1u;
                g_fail_events = msdc::kIntDataCrc;
                g_partial = static_cast<uint32_t>(rng() % 1024u);
            }
            ++(write_blocks(block, count, static_cast<uint8_t>(rng())) == kIOReturnSuccess ? ok : failed);
            (void)read_blocks(block, count);
        }
        off += msdc::g_ctl.write_failed ? 1u : 0u;
        CHECK(outside_unchanged(before) && g_stray_writes == 0u);
    }
    CHECK(ok > 1000u && failed > 100u && off < 24u);
}

/* Another card, powered but never set up, while card detect says "present" all the time. */
void test_swapped_card() {
    using namespace model;
    for (const uint32_t after : {0u, 1u, 5u, 9u}) {
        reset();
        share_card();
        CHECK(msdc::register_service());
        const std::vector<uint8_t> before = g_media;
        uint32_t seen = 0u;
        uint32_t at_swap = 0u;
        g_command_fault = [&](uint32_t) {
            if (seen++ == after) {
                g_card = {};
                g_busy = 0u;
                at_swap = g_write_commands;
            }
            return kNone;
        };
        g_illegal_ok = true;
        CHECK(write_blocks(100u, 600u, 0x5Au) == kIOReturnIOError);
        CHECK(write_blocks(100u, 600u, 0x5Bu) == kIOReturnIOError && synchronize() == kIOReturnIOError);
        CHECK(g_card.state == 0u && g_stray_writes == 0u && outside_unchanged(before));
        CHECK(g_write_commands - at_swap <= 1u && msdc::g_ctl.write_failed); /* sent once, never answered */
    }
}

void test_ddr50() {
    using namespace model;
    const auto start = [](const std::function<void()> &change = [] {}) {
        reset();
        share_card();
        g_boot_args += " malum_sd_ddr=1";
        change();
        return msdc::register_service();
    };
    g_slow = false; /* it is the default, and malum_sd_ddr=0 the way back */
    reset();
    CHECK(msdc::register_service() && logged("DDR50 at 1.8 V") && g_card.power_cycles == 1u);
    reset();
    g_boot_args = "malum_sd_ddr=0";
    CHECK(msdc::register_service() && logged("High Speed, ") && !g_card.at_1v8 && g_card.power_cycles == 1u);
    g_slow = true;
    CHECK(start() && g_card.ddr && g_card.at_1v8 && !g_card.high_speed && g_card.width == 4u);
    CHECK(logged("DDR50 at 1.8 V, 47999984 Hz") && logged("8 reads are right at receive delay 16"));
    CHECK(g_ldo[power::kLdo3Voltage] == power::kLdo3At1v8 && g_ldo[power::kLdo5Voltage] == 0x70u);
    CHECK(g_card.power_cycles == 1u);
    const std::vector<uint8_t> before = g_media;
    for (uint64_t block : {0u, 5u, 6000u})
        CHECK(write_blocks(block, 300u, static_cast<uint8_t>(block + 3u)) == kIOReturnSuccess &&
              read_blocks(block, 300u) == kIOReturnSuccess);
    CHECK(outside_unchanged(before));

    /* Step 16, whatever the others do, or not DDR50 at all. */
    CHECK(start([] { g_good_delays = 1u << 16; }) && logged("at receive delay 16") && g_card.ddr);
    CHECK(start([] { g_silent_delays = ~(1u << 16); }) && logged("at receive delay 16") && g_card.ddr);
    const auto slow = [&](const char *why, const std::function<void()> &change) {
        CHECK(start(change) && logged("trying High Speed") && logged("High Speed, 47999984 Hz"));
        CHECK(logged(why));
        if (!logged(why)) std::fprintf(stderr, "%s:\n%s", why, g_log.c_str());
        CHECK(!g_card.ddr && !g_card.at_1v8 && g_card.high_speed && g_card.power_cycles == 2u);
        CHECK(g_ldo[power::kLdo3Voltage] == power::kLdo3At3v3 && !msdc::g_ctl.ddr);
        CHECK(g_plain[msdc::kMsdcTopPhys] == 0xA000u && g_plain[msdc::kMsdcTopPhys + 4u] == 0x800u);
        CHECK(write_blocks(9u, 20u, 0x44u) == kIOReturnSuccess && read_blocks(0u, 200u) == kIOReturnSuccess);
    };
    slow("read 1 of 8 failed or differs", [] { g_good_delays = 0u; });
    slow("read 1 of 8 failed or differs", [] { g_good_delays = ~(1u << 16); });
    slow("read 8 of 8 failed or differs", [] { g_ddr_bad_after = 8u; });
    slow("offers no DDR50", [] { g_offers_ddr = false; });
    slow("the switch to 1.8 V failed", [] { g_switch_fails = true; });
    slow("the switch to 1.8 V failed", [] { g_no_switch = true; });
    slow("read 1 of 8 failed or differs", [] { g_silent_delays = 1u << 16; });
    slow("setup failed", [] { g_ddr_bad_after = 9u; });
    /* A card without 1.8 V: High Speed at once. */
    CHECK(start([] { g_offers_1v8 = false; }) && g_card.power_cycles == 1u &&
          logged("High Speed, 47999984 Hz"));
    /* Not asked for, or no way back to 3.3 V */
    reset();
    share_card();
    CHECK(msdc::register_service() && !g_card.at_1v8 && logged("High Speed"));
    reset();
    g_boot_args = "malum_sd_ddr=1 malum_sd_power=0 malum_sd_ddr=1";
    g_ldo[power::kLdo3Control] = g_ldo[power::kLdo5Control] = 0x44u;
    CHECK(msdc::register_service() && !g_card.at_1v8 && logged("High Speed"));

    /* It stops working in use: the same request goes on in High Speed, with its own data. */
    for (const bool write : {true, false}) {
        CHECK(start());
        const std::vector<uint8_t> old = g_media;
        g_ddr_bad_after = 2u;
        g_partial = 40u;
        const IOReturn status = write ? write_blocks(50u, 400u, 0x6Bu) : read_blocks(50u, 400u);
        CHECK(status == kIOReturnSuccess && logged("DDR50 fails: starting the card again in High Speed"));
        CHECK(g_card.power_cycles == 2u && !g_card.ddr && g_card.high_speed && !msdc::g_ctl.write_failed);
        CHECK(outside_unchanged(old) && (write || g_media == old));
        CHECK(write_blocks(500u, 4u, 0x6Cu) == kIOReturnSuccess && synchronize() == kIOReturnSuccess);
    }
    /* But never on another card. */
    CHECK(start());
    const std::vector<uint8_t> old = g_media;
    g_ddr_bad_after = 1u;
    g_other_card = 1u;
    const uint32_t commands = g_write_commands;
    CHECK(write_blocks(50u, 4u, 0x6Du) == kIOReturnIOError && logged("did not come back"));
    CHECK(g_write_commands - commands == 3u && g_media == old); /* the three attempts in DDR50 */
    CHECK(write_blocks(50u, 4u, 0x6Eu) == kIOReturnIOError && read_blocks(50u, 4u) == kIOReturnIOError);
    CHECK(g_media == old && synchronize() == kIOReturnIOError);

    /* The write test, too. */
    reset();
    share_card("MALUM-SCRATCH");
    g_boot_args += " malum_sd_ddr=1 malum_sd_write_test=4";
    CHECK(!msdc::register_service() && logged("run 4 PASSED") && logged("DDR50 at 1.8 V"));
}

/* malum_sd_sdr104=1: SDR104, then DDR50, then High Speed. */
void test_sdr104() {
    using namespace model;
    g_slow = false;
    const uint32_t linux_drive = 0x01252011u;
    const auto start = [](const std::function<void()> &change = [] {}) {
        reset();
        share_card();
        g_boot_args += " malum_sd_sdr104=1";
        g_offers_sdr104 = true;
        g_illegal_ok = true; /* a command that got through although its answer did not */
        g_command_fault = [](uint32_t) {
            const uint32_t delay = (g_plain[msdc::kMsdcTopPhys + 4u] >> 5) & 31u;
            return fast_clock() && ((g_fast_answers >> delay) & 1u) == 0u ? kAnswerLost : kNone;
        };
        change();
        return msdc::register_service();
    };
    const auto in_sdr104 = [] {
        return g_card.sdr104 && fast_clock() && msdc::g_ctl.mode == msdc::Mode::Sdr104;
    };
    const auto in_ddr50 = [&] {
        return g_card.ddr && g_card.at_1v8 && msdc::g_ctl.mode == msdc::Mode::Ddr50 &&
               g_plain[power::kSdPadPhys] == linux_drive;
    };
    const auto in_high_speed = [&] {
        return g_card.high_speed && !g_card.at_1v8 && msdc::g_ctl.mode == msdc::Mode::HighSpeed &&
               g_plain[power::kSdPadPhys] == linux_drive;
    };
    const auto works = [] {
        const std::vector<uint8_t> old = g_media;
        for (uint64_t block : {0u, 5u, 6000u})
            CHECK(write_blocks(block, 300u, static_cast<uint8_t>(block + 3u)) == kIOReturnSuccess &&
                  read_blocks(block, 300u) == kIOReturnSuccess);
        CHECK(outside_unchanged(old) && synchronize() == kIOReturnSuccess);
    };

    /* Off by default: not even asked for, and the pins stay as they are. */
    reset();
    share_card();
    g_offers_sdr104 = true;
    CHECK(msdc::register_service() && in_ddr50() && !logged("SDR104") && !power::g_pads.valid());

    CHECK(start() && in_sdr104() && g_card.power_cycles == 1u && logged("SDR104 at 1.8 V, 1919999"));
    CHECK(logged("answers 0xfffffc3f, reads 0xfffffc00: delay 20 of 22 steps and 20 of 22"));
    works();
    CHECK(in_sdr104() && !logged("failed"));
    /* Data and answers each get their own delay. */
    CHECK(start([] { g_fast_answers = 0x0000FFFFu, g_fast_delays = 0xFFFF0000u >> 4; }) && !in_sdr104());
    CHECK(start([] { g_fast_answers = 0x00FFFFFFu, g_fast_delays = 0xFFFFFF00u; }) && in_sdr104());
    works();

    CHECK(start([] { g_fast_answers = 0x0000FFFFu, g_fast_delays = 0xFFFFFF00u; }) && in_sdr104() &&
          logged("delay 7 of 16 steps and 11 of 8")); /* neither works for the other */
    works();

    /* It does not work at the start: DDR50. */
    const auto ddr50 = [&](const char *why, const std::function<void()> &change) {
        CHECK(start(change) && in_ddr50() && g_card.power_cycles == 2u);
        CHECK(logged(why) && logged("no SDR104, trying DDR50") && logged("DDR50 at 1.8 V"));
        works();
    };
    ddr50("offers no SDR104", [] { g_offers_sdr104 = false; });
    ddr50("not safe", [] { g_fast_delays = 0u; });
    ddr50("not safe", [] { g_fast_delays = 0x7Fu << 10; });
    ddr50("not safe", [] { g_fast_answers = 0x7Fu << 10; });
    ddr50("setup failed", [] { g_fast_bad_after = 55u, g_fast_bad_for = 1u; });
    ddr50("setup failed", [] { /* silent at speed */
                               g_command_fault = [](uint32_t) { return fast_clock() ? kNotReceived : kNone; };
    });
    ddr50("setup failed", [] { /* hangs until its power goes */
                               g_command_fault = [](uint32_t) {
                                   return g_card.sdr104 ? kNotReceived : kNone;
                               };
    });
    /* Neither does DDR50, or it is not wanted. */
    CHECK(start([] { g_fast_delays = g_good_delays = 0u; }) && in_high_speed() && g_card.power_cycles == 3u);
    works();
    CHECK(start([] { g_fast_delays = 0u, g_boot_args += " malum_sd_ddr=0"; }) && in_high_speed() &&
          g_card.power_cycles == 2u);
    CHECK(start([] { g_offers_1v8 = false; }) && in_high_speed() && g_card.power_cycles == 1u);
    /* No power cycle, no 1.8 V. */
    reset();
    g_offers_sdr104 = true;
    g_boot_args = "malum_sd_sdr104=1 malum_sd_power=0";
    g_ldo[power::kLdo3Control] = g_ldo[power::kLdo5Control] = 0x44u;
    CHECK(msdc::register_service() && in_high_speed());

    /* It stops working in use: the same request goes on in DDR50, with its own data. */
    for (const bool write : {true, false}) {
        CHECK(start() && in_sdr104());
        const std::vector<uint8_t> old = g_media;
        g_fast_bad_after = 1u;
        g_fast_bad_for = ~0u;
        CHECK((write ? write_blocks(50u, 400u, 0x6Bu) : read_blocks(50u, 400u)) == kIOReturnSuccess);
        CHECK(in_ddr50() && g_card.power_cycles == 2u && !msdc::g_ctl.write_failed);
        CHECK(logged("SDR104 fails: starting the card again in DDR50"));
        CHECK(outside_unchanged(old) && (write || g_media == old));
        works();
        /* And then DDR50 does. */
        g_ddr_bad_after = 1u;
        CHECK(write_blocks(50u, 400u, 0x6Cu) == kIOReturnSuccess && in_high_speed());
        works();
    }
    /* DDR50 does not start either. */
    CHECK(start() && in_sdr104());
    g_fast_bad_for = ~0u;
    g_good_delays = 0u;
    CHECK(write_blocks(50u, 400u, 0x6Du) == kIOReturnSuccess && in_high_speed() && g_card.power_cycles == 3u);
    works();
    /* The stop command of a write gets lost: the card is still busy or waiting when the fall-back begins. */
    CHECK(start() && in_sdr104());
    g_command_fault = [](uint32_t index) { return index == 12u && fast_clock() ? kNotReceived : kNone; };
    CHECK(write_blocks(50u, 400u, 0x6Eu) == kIOReturnSuccess && in_ddr50() && g_stray_writes == 0u);
    works();
    /* It stops working before macOS has a disk: while the partitions are looked up. */
    CHECK(start([] { g_fast_bad_after = 1000u; }) && in_sdr104());
    const uint32_t all = 1000u - g_fast_bad_after;
    for (uint32_t good = all - 3u; good < all; ++good) {
        CHECK(start([&] { g_fast_bad_after = good, g_fast_bad_for = ~0u; }) && in_ddr50());
        CHECK(logged("SDR104 fails: starting") && !logged("no SDR104"));
        works();
    }
    /* A flush asks again if the answer got lost, and goes on in DDR50 if none comes; an error that is told counts. */
    static uint32_t lose;
    CHECK(start() && in_sdr104() && write_blocks(50u, 4u, 0x31u) == kIOReturnSuccess);
    g_command_fault = [](uint32_t index) { return index == 13u && lose && lose-- ? kAnswerLost : kNone; };
    lose = 1u;
    CHECK(synchronize() == kIOReturnSuccess && lose == 0u && in_sdr104() && msdc::g_ctl.errors == 1u);
    lose = 3u;
    CHECK(synchronize() == kIOReturnSuccess && in_ddr50());
    lose = 0u;
    works();
    CHECK(start() && in_sdr104());
    for (const uint32_t error : {1u << 19, (1u << 19) | (1u << 23)}) {
        g_card.error = error;
        CHECK(synchronize() == kIOReturnIOError && in_sdr104());
    }
    /* The question itself is damaged: no answer, and the next one says why. */
    g_command_fault = [](uint32_t index) {
        if (index != 13u || !lose || !lose--) return kNone;
        g_card.error |= 1u << 23;
        return kNotReceived;
    };
    lose = 1u;
    CHECK(synchronize() == kIOReturnSuccess && lose == 0u && in_sdr104());
    /* A card that stays busy fails the flush once, not three times over. */
    g_busy = ~0u;
    const uint64_t asked_at = g_now_us;
    CHECK(synchronize() == kIOReturnIOError && g_now_us - asked_at < 4000000u);
    g_busy = 0u;
    /* Lost for good while malum_sd_check reads: no disk of 0 blocks. */
    static uint32_t before_check;
    before_check = all - 3u + 4u; /* no lookups yet, but 4 more delays where answers come through */
    CHECK(!start([] {
        g_boot_args = "malum_sd_sdr104=1 malum_sd_check=0:64";
        g_fast_answers = ~0u;
        g_fast_bad_after = before_check, g_fast_bad_for = ~0u;
        g_command_fault = [](uint32_t) {
            if (g_card.sdr104 && g_fast_bad_after == 0u) g_other_card = 1u;
            return kNone;
        };
    }));
    CHECK(logged("did not come back") && !g_registered);
    /* Damage that no CRC tells: such delays are not used. */
    ddr50("not safe", [] {
        g_silent_delays = ~0u << 10;
        g_good_delays = ~0u;
        g_silent_fast_only = true;
    });
    /* The card is taken out during a write. */
    CHECK(start() && in_sdr104());
    g_command_fault = [](uint32_t index) {
        if (index == 24u || index == 25u) g_card.present = false;
        return g_card.present ? kNone : kNotReceived;
    };
    CHECK(write_blocks(50u, 4u, 0x32u) == kIOReturnIOError && g_card.power_cycles == 1u);
    /* The end begins while the card is being calmed: no new start. */
    CHECK(start() && in_sdr104());
    g_command_fault = [](uint32_t index) {
        if (index == 13u && !fast_clock()) msdc::g_ctl.closing = true;
        return kNone;
    };
    g_fast_bad_for = ~0u;
    CHECK(write_blocks(50u, 4u, 0x33u) == kIOReturnIOError && g_card.power_cycles == 1u);
    /* The pins cannot be set back: the slower modes go on anyway. */
    CHECK(start([] { g_pads_stuck = true, g_fast_delays = 0u; }) && logged("keep their drive strength") &&
          msdc::g_ctl.mode == msdc::Mode::Ddr50 && g_card.power_cycles == 2u);

    /* Errors far apart do not add up. */
    CHECK(start() && in_sdr104());
    for (uint32_t n = 0u; n < 6u; ++n) {
        g_fast_bad_for = 1u;
        CHECK(read_blocks(50u, 4u) == kIOReturnSuccess);
        msdc::g_ctl.transfers += 5000u;
    }
    CHECK(in_sdr104());
    /* Single errors are repeated, but the fourth ends SDR104 although every request was good. */
    CHECK(start() && in_sdr104());
    for (uint32_t n = 1u; n <= 4u; ++n) {
        CHECK(in_sdr104());
        g_fast_bad_for = 1u;
        CHECK((n & 1u ? write_blocks(50u, 4u, static_cast<uint8_t>(n)) : read_blocks(50u, 4u)) ==
              kIOReturnSuccess);
    }
    CHECK(in_ddr50() && g_card.power_cycles == 2u);
    works();

    /* Never on another card. */
    CHECK(start() && in_sdr104());
    const std::vector<uint8_t> old = g_media;
    g_fast_bad_for = ~0u;
    g_other_card = 1u;
    CHECK(write_blocks(50u, 4u, 0x6Du) == kIOReturnIOError && logged("did not come back"));
    CHECK(write_blocks(50u, 4u, 0x6Eu) == kIOReturnIOError && read_blocks(50u, 4u) == kIOReturnIOError);
    CHECK(g_media == old && synchronize() == kIOReturnIOError);

    /* The window is the same in SDR104, down to the last check. */
    CHECK(start() && in_sdr104());
    const uint32_t sent = g_write_commands;
    msdc::g_ctl.after_cmd55 = false;
    reg(msdc::kRegBlkNum) = 1u;
    for (const uint64_t at : {kFirst - 1u, g_may_last + 1u, uint64_t{0u}})
        CHECK(!msdc::issue(msdc::encode_data_cmd(24u, true, 512u, 1u), static_cast<uint32_t>(at), true));
    CHECK(g_write_commands == sent && g_stray_writes == 0u);
    /* And outside SDR104 nothing can choose it. */
    reset();
    share_card();
    g_offers_sdr104 = true;
    CHECK(msdc::register_service() && in_ddr50());
    reg(msdc::kRegBlkNum) = 1u;
    CHECK(!msdc::issue(msdc::encode_data_cmd(6u, false, 64u, 1u), msdc::kSwitchToSdr104, true));

    /* The write test, too. */
    reset();
    share_card("MALUM-SCRATCH");
    g_offers_sdr104 = true;
    g_boot_args += " malum_sd_sdr104=1 malum_sd_write_test=4";
    g_fast_answers = ~0u;
    CHECK(!msdc::register_service() && logged("run 4 PASSED") && logged("SDR104 at 1.8 V"));
    g_slow = true;
}

/* A DMA that goes on for ever may still read the bounce buffer. */
void test_stuck_write_dma() {
    using namespace model;
    reset();
    share_card();
    CHECK(msdc::register_service());
    g_hang_data = 1u;
    g_dma_stuck = true;
    CHECK(write_blocks(10u, 8u, 0xAAu) == kIOReturnIOError && msdc::g_ctl.dma_stuck);
    const uint32_t commands = g_write_commands;
    CHECK(write_blocks(500u, 8u, 0xBBu) == kIOReturnIOError && read_blocks(500u, 8u) == kIOReturnIOError);
    CHECK(msdc::g_ctl.bounce_va[100] == 0xAAu && g_write_commands == commands);
    CHECK(!msdc::can_write() && synchronize() == kIOReturnIOError);
}

void test_card_that_refuses_four_lines() {
    for (const uint32_t how : {1u, 2u}) {
        model::reset();
        model::g_card.refuse_wide = how;
        CHECK(msdc::register_service() && model::g_card.width == 1u && logged(", 1 bit,"));
        IOMemoryDescriptor m{std::vector<uint8_t>(8u * 512u), kIODirectionIn};
        Result r;
        CHECK(request(m, 40u, 8u, r) == kIOReturnSuccess && r.status == kIOReturnSuccess);
        CHECK(std::memcmp(m.bytes.data(), &model::g_media[40u * 512u], m.bytes.size()) == 0);
    }
}

void test_use() {
    model::reset();
    msdc::DiskUse use{};
    CHECK(!msdc::take_use(use));
    CHECK(msdc::register_service() && msdc::take_use(use) && use.requests[0] == 0u && use.busy_us == 0u);
    IOMemoryDescriptor m{std::vector<uint8_t>(8u * 512u), kIODirectionIn};
    const uint64_t start = model::g_now_us;
    for (int i = 0; i < 3; ++i) {
        Result r;
        CHECK(request(m, 40u, 8u, r) == kIOReturnSuccess && r.status == kIOReturnSuccess);
    }
    const uint64_t passed = model::g_now_us - start;
    CHECK(msdc::take_use(use) && use.requests[0] == 3u && use.bytes[0] == 3u * 4096u &&
          use.requests[1] == 0u);
    CHECK(use.busy_us != 0u && use.busy_us <= use.wait_us[0] && use.wait_us[0] <= passed);
    CHECK(use.longest_us * 3u >= use.wait_us[0] && use.longest_us <= use.wait_us[0]);
    CHECK(msdc::take_use(use) && use.requests[0] == 3u && use.longest_us == 0u);
}

void test_check() {
    model::reset();
    model::g_boot_args = "rd=md0 malum_sd_check=0:300,131071:1,131071:2";
    CHECK(msdc::register_service());
    char want[80];
    std::snprintf(want, sizeof(want), "check 0:300 read, CRC-32 %#010x,",
                  msdc::crc32(0u, model::g_media.data(), 300u * 512u));
    CHECK(logged(want));
    std::snprintf(want, sizeof(want), "check 131071:1 read, CRC-32 %#010x,",
                  msdc::crc32(0u, &model::g_media[131071u * 512u], 512u));
    CHECK(logged(want) && !logged("check 131071:2"));
    msdc::root_device_resolved();
    CHECK(logged("disk0: 4194304 bytes") && logged("disk0s1: ") && !logged("disk0s2: "));
    CHECK(model::g_writes == 0u);
}

void test_transfer_errors() {
    model::reset();
    CHECK(msdc::register_service());
    IOMemoryDescriptor m{std::vector<uint8_t>(8u * 512u), kIODirectionIn};
    for (const uint32_t blocks : {8u, 1u}) {
        for (const uint32_t events : {msdc::kIntDataCrc, msdc::kIntDataTimeout, msdc::kIntDmaProtect}) {
            model::g_fail_data = 1u;
            model::g_fail_events = events;
            m.bytes.assign(blocks * 512u, 0u);
            Result r;
            CHECK(request(m, 40u, blocks, r) == kIOReturnSuccess && r.status == kIOReturnSuccess);
            CHECK(std::memcmp(m.bytes.data(), &model::g_media[40u * 512u], blocks * 512u) == 0);
        }
    }
    m.bytes.assign(8u * 512u, 0u);
    model::g_hang_data = 1u; /* no event at all */
    Result hang;
    CHECK(request(m, 40u, 8u, hang) == kIOReturnSuccess && hang.status == kIOReturnSuccess);
    model::g_fail_data = 100u;
    model::g_fail_events = msdc::kIntDataCrc;
    const uint32_t before = model::g_transfers;
    Result r;
    CHECK(request(m, 40u, 8u, r) == kIOReturnSuccess);
    CHECK(r.calls == 1 && r.status == kIOReturnIOError && r.bytes == 0u && model::g_transfers - before == 3u);
    model::g_fail_data = 0u;
    Result again;
    CHECK(request(m, 40u, 8u, again) == kIOReturnSuccess && again.status == kIOReturnSuccess);
}

void test_stuck_dma_ends_all_transfers() {
    model::reset();
    CHECK(msdc::register_service());
    IOMemoryDescriptor m{std::vector<uint8_t>(8u * 512u), kIODirectionIn};
    model::g_hang_data = 1u;
    model::g_dma_stuck = true;
    const uint32_t before = model::g_transfers;
    for (int i = 0; i < 2; ++i) {
        Result r;
        CHECK(request(m, 40u, 8u, r) == kIOReturnSuccess && r.status == kIOReturnIOError);
    }
    CHECK(model::g_transfers - before == 1u);
}

void test_start_failures() {
    const auto fails_with = [](const char *text) {
        const bool failed = !msdc::register_service();
        CHECK(failed && logged(text));
        if (!logged(text)) std::fprintf(stderr, "log was:\n%s", model::g_log.c_str());
        msdc::root_device_resolved();
        CHECK(!model::g_registered && model::g_writes == 0u);
    };
    model::reset(); /* another machine, such as QEMU's: no register may be touched */
    model::g_has_node = false;
    model::g_accesses = 0u;
    fails_with("no /arm-io/mt6893-msdc1");
    CHECK(model::g_accesses == 0u && !power::g_top.valid());
    model::reset();
    model::g_boot_args = "malum_sd=0 malum_sd=1"; /* the last one counts */
    CHECK(msdc::register_service());
    model::reset();
    model::g_boot_args = "malum_sd=1 malum_sd=0";
    const uint32_t transfers = model::g_i2c_transfers;
    fails_with("off");
    CHECK(model::g_i2c_transfers == transfers);
    model::reset();
    model::g_card.present = false;
    fails_with("no card in the slot");
    model::reset();
    model::g_plain[power::kGpioPhys + 0x360u] = 0x11011000u;
    fails_with("GPIO53 has function 0");
    model::reset();
    model::g_plain[model::kMsdcPll + 4u] = 0u;
    fails_with("MSDCPLL is not usable");
    model::reset();
    model::g_pll_dead = true; /* it does not tick although all is switched on */
    fails_with("controller reset timed out");
    CHECK(logged("now: gates 0xfffeffef, msdc mux 0x40000, msdcpll 0x1 0x20ec4ec power 0x1"));
    model::reset();
    model::g_plain[power::kI2c5Phys + 0x20u] = 0u;
    fails_with("I2C5 is not usable");
    model::reset();
    model::g_gic_stuck = true;
    fails_with("STILL ON");
    model::reset();
    model::g_i2c_errors = 1000u;
    fails_with("cannot reach the card supplies");
    model::reset();
    model::g_bad_crc_replies = 1000u;
    fails_with("cannot reach the card supplies");
    model::reset();
    model::g_boot_args = "malum_sd_power=0"; /* supplies stay off, as Linux left them */
    fails_with("no answer from an SD card");
    model::reset();
    model::g_fail_data = 1000u;
    model::g_fail_events = msdc::kIntDataCrc;
    fails_with("card setup failed");
}

void test_recoverable_start() {
    model::reset();
    model::g_i2c_errors = 1u;
    model::g_bad_crc_replies = 1u;
    model::g_boot_args = "rd=md0";
    CHECK(msdc::register_service());
}
} // namespace

/* Linux's driver stops its clocks 50 ms after the last command, so its shutdown leaves each of them open or closed. */
void test_clocks_as_linux_left_them() {
    using namespace power;
    for (uint32_t state = 0u; state < 32u; ++state) {
        model::reset();
        uint32_t &mux = model::g_plain[kTopckgenPhys + kMuxMsdc1.value];
        uint32_t &gates = model::g_plain[kInfraAoPhys + kGateMsdc1Bus.status];
        if (state & 1u) { /* MSDCPLL is on */
            model::g_plain[model::kMsdcPll] = model::g_plain[model::kMsdcPll + 0xCu] = 1u;
        }
        if (state & 2u) mux &= ~kMuxMsdc1.gate;
        if (state & 4u) gates &= ~kGateMsdc1Source.bit;
        if (state & 8u) gates &= ~kGateMsdc1Bus.bit;
        if (state & 16u) { /* another input, though Linux never uses one */
            mux ^= 6u << 16;
            model::g_msdc_input = 2u;
        }
        CHECK(msdc::register_service() && logged("High Speed, 47999984 Hz"));
        CHECK(model::g_msdc_input == kMsdc1FromMsdcPll && (model::g_plain[model::kMsdcPll] & 1u) != 0u);
    }
}

/* The end of a halt: the running request finishes its piece, nothing starts after it, and nothing claims to be done. */
void test_quiesce() {
    model::reset();
    model::share_card();
    CHECK(msdc::register_service());
    msdc::root_device_resolved();
    Result r;
    IOMemoryDescriptor m{std::vector<uint8_t>(4096u, 0x5Au), kIODirectionOut};
    CHECK(request(m, 100u, 1u, r) == kIOReturnSuccess && r.status == kIOReturnSuccess);
    msdc::g_ctl.active = 1u; /* one is still under way */
    const uint64_t start = model::g_now_us;
    CHECK(!msdc::quiesce(50u) && model::g_now_us - start >= 50000u && model::g_now_us - start < 60000u);
    msdc::g_ctl.active = 0u;
    CHECK(msdc::quiesce(50u));
    const uint32_t commands = model::g_write_commands, transfers = model::g_transfers;
    CHECK(request(m, 101u, 1u, r) == kIOReturnOffline && synchronize() == kIOReturnOffline);
    CHECK(!msdc::can_write() && !msdc::transfer_blocks(model::kFirst + 9u, 1u, true));
    m.direction = kIODirectionIn;
    CHECK(request(m, 100u, 1u, r) == kIOReturnOffline);
    CHECK(model::g_write_commands == commands && model::g_transfers == transfers && msdc::g_ctl.active == 0u);
    /* A long write that was running when it began: the first piece is on the card, the caller hears of an error. */
    model::reset();
    model::share_card();
    CHECK(msdc::register_service());
    constexpr uint32_t kPiece = msdc::kBounceBytes;
    IOMemoryDescriptor big{std::vector<uint8_t>(3u * kPiece, 0x77u), kIODirectionOut};
    const auto close_at = [](uint32_t command) {
        model::g_command_fault = [command](uint32_t index) {
            if (index == command) __atomic_store_n(&msdc::g_ctl.closing, true, __ATOMIC_SEQ_CST);
            return model::kNone;
        };
    };
    close_at(25u);
    CHECK(request(big, 200u, 3u * kPiece / 4096u, r) == kIOReturnSuccess && r.status == kIOReturnIOError &&
          r.bytes == kPiece);
    CHECK(msdc::quiesce(1u) && model::g_stray_writes == 0u && model::g_busy == 0u);

    /* DDR50 that fails while the end begins: no new start of the card. If that is under way already, it ends within the
     * time that stop_devices() waits, and nothing is written after it. */
    for (const bool under_way : {false, true}) {
        model::reset();
        model::share_card();
        model::g_boot_args += " malum_sd_ddr=1";
        CHECK(msdc::register_service() && msdc::g_ctl.ddr);
        model::g_ddr_bad_after = 1u;
        close_at(under_way ? 0u : 25u);
        const uint32_t writes = model::g_write_commands;
        const uint64_t began = model::g_now_us;
        CHECK(request(big, 200u, 3u * kPiece / 4096u, r) == kIOReturnSuccess &&
              r.status == kIOReturnIOError && r.bytes == 0u);
        CHECK(model::g_now_us - began < 4000000u && model::g_write_commands - writes == 3u);
        CHECK(model::g_card.power_cycles == (under_way ? 2u : 1u) && msdc::g_ctl.ddr == !under_way);
        CHECK(logged("DDR50 fails") == under_way);
        CHECK(msdc::quiesce(1u) && model::g_stray_writes == 0u && model::g_busy == 0u);
    }
}

/* As the bootloader leaves it: the bus was never used, its supplies are off, the card's PLL and clocks too. */
void test_first_stage() {
    const auto start = [] {
        model::reset();
        model::g_ram_used = 0x20000u; /* the bus's buffer comes after the first stage's own */
        for (const uint32_t reg : {0x20u, 0x28u, 0x2Cu, 0x3Cu})
            model::g_plain[power::kI2c5Phys + reg] = 0u;
        model::g_cold_bus = true;
    };
    uint8_t *const big = &model::g_ram[0x40000];
    start();
    CHECK(card_start() == model::kCardBlocks && model::g_card.high_speed && model::g_card.width == 4u);
    CHECK(card_read(nullptr, 7000u, 100u, big) == 0); /* straight into place */
    CHECK(std::memcmp(big, &model::g_media[7000u * 512u], 100u * 512u) == 0 && big[100u * 512u] == 0u);
    std::vector<uint8_t> odd(300u * 512u + 1u);
    uint8_t *const to = odd.data() + ((reinterpret_cast<uintptr_t>(odd.data()) & 63u) == 0u ? 1 : 0);
    CHECK(card_read(nullptr, 5u, 300u, to) == 0 &&
          std::memcmp(to, &model::g_media[5u * 512u], 300u * 512u) == 0);
    CHECK(card_read(nullptr, model::kCardBlocks - 1u, 2u, to) != 0 && card_read(nullptr, ~0ULL, 1u, to) != 0);
    CHECK(model::g_write_commands == 0u);

    /* Only the two places of the state, and only one block. */
    const std::vector<uint8_t> before = model::g_media;
    const std::vector<uint8_t> state(512u, 0xA5u);
    CHECK(card_write_state(33u, 0u, state.data()) != 0 && card_write_state(8192u, 9u, state.data()) != 0);
    CHECK(model::g_write_commands == 0u);
    model::g_may_write = true;
    model::g_may_first = model::g_may_last = 8192u + STORE_STATE_AT(1u);
    CHECK(card_write_state(8192u, STORE_STATE_AT(1u), state.data()) == 0 && model::g_write_commands == 1u);
    CHECK(!msdc::g_ctl.window.open && !msdc::transfer_blocks(8192u, 1u, true));
    CHECK(std::memcmp(&model::g_media[model::g_may_first * 512u], state.data(), 512u) == 0);
    std::memcpy(&model::g_media[model::g_may_first * 512u], &before[model::g_may_first * 512u], 512u);
    CHECK(model::g_media == before);

    /* A read that fails once is repeated by the driver, one that keeps failing is reported. */
    model::g_fail_events = msdc::kIntDataCrc;
    model::g_fail_data = 1u;
    CHECK(card_read(nullptr, 64u, 8u, big) == 0 &&
          std::memcmp(big, &model::g_media[64u * 512u], 8u * 512u) == 0);
    model::g_fail_data = 1000u;
    CHECK(card_read(nullptr, 64u, 8u, big) != 0);
    model::g_fail_data = 0u;
    card_stop();
    CHECK((model::reg(msdc::kRegCfg) & msdc::kCfgClockOn) == 0u);

    start();
    model::g_card.present = false;
    CHECK(card_start() == 0u);
    card_stop();
    start();
    model::g_i2c_errors = 1000u;
    CHECK(card_start() == 0u);
    card_stop();
    model::g_cold_bus = false;
}

/* The bus's owner lets 5 V go on only after both chips have said, in this session, that there is no voltage. */
void test_five_volts() {
    using malum::mt6893_i2c::Session;
    constexpr uint32_t kBoost = 0x6811u, kEvents = 0x68E0u, kPower = 0x9C1Eu;
    const uint8_t on[2] = {0x11u, 1u}, off[2] = {0x11u, 0u};
    for (uint32_t what = 0u; what < 6u; ++what) {
        model::reset();
        model::g_bytes = {{kBoost, uint8_t{0u}}, {kEvents, uint8_t{0u}}, {kPower, uint8_t{8u}}};
        if (what == 1u) model::g_bytes[kEvents] = 0x80u;
        if (what == 2u) model::g_bytes[kPower] = 0x0Cu;
        const auto look = [](Session &bus) {
            uint8_t value = 0u;
            CHECK(bus.read(0x34u, 0xE0u, &value, 1u) && bus.read(0x4Eu, 0x1Eu, &value, 1u));
        };
        if (what == 3u) { /* another session's look does not count */
            Session before(malum::mt6893_i2c::Bus::I2c5);
            look(before);
        }
        Session bus(malum::mt6893_i2c::Bus::I2c5);
        if (what != 3u && what != 4u) look(bus);
        CHECK(bus.write(0x34u, on, 2u) == (what == 0u || what == 5u));
        CHECK(model::g_bytes[kBoost] == (what == 0u || what == 5u ? 1u : 0u));
        CHECK(!bus.write(0x34u, on, 2u)); /* once for each look */
        CHECK(bus.write(0x34u, off, 2u) && model::g_bytes[kBoost] == 0u);
    }
    model::reset();
}

/* What the first runs on the device are to count, and what a read does whose channel stays busy. */
void test_bus_counts() {
    using malum::mt6893_i2c::Session;
    for (const bool strict : {false, true}) {
        model::reset();
        model::g_boot_args = strict ? "malum_i2c_log=1 malum_i2c_strict=1" : "malum_i2c_log=1";
        model::g_bytes = {{0x6812u, uint8_t{0x5Au}}};
        Session bus(malum::mt6893_i2c::Bus::I2c5);
        uint8_t value = 0u;
        for (uint32_t i = 0u; i < 10u; ++i)
            CHECK(bus.read(0x34u, 0x12u, &value, 1u) && value == 0x5Au);
        CHECK(logged("I2C5: 10 errands, 0 failed, 0 not stored") &&
              logged("good ones: events 0x1, start bit left 0, channel in reset 0"));
        CHECK(!logged("stayed busy"));
        model::g_channel_stays = true;
        value = 0u;
        CHECK(bus.read(0x34u, 0x12u, &value, 1u) == !strict && value == (strict ? 0u : 0x5Au));
        CHECK(logged("stayed busy after a read from 0x34, 1 so far"));
        CHECK(logged("failed: not stored") == strict);
        model::g_channel_stays = false;
        value = 0u;
        CHECK(bus.read(0x34u, 0x12u, &value, 1u) && value == 0x5Au);
    }
    model::reset();
    model::g_bytes = {{0x6812u, uint8_t{0x5Au}}};
    uint8_t bytes[33] = {};
    Session bus(malum::mt6893_i2c::Bus::I2c5);
    const uint32_t transfers = model::g_i2c_transfers;
    CHECK(!bus.read(0x34u, 0x12u, bytes, 0u) && !bus.read(0x34u, 0x12u, bytes, 17u));
    CHECK(!bus.receive(0x34u, bytes, 33u) && !bus.receive(0x34u, bytes, 0u));
    CHECK(model::g_i2c_transfers == transfers && !logged("errands")); /* silent by default */
    /* A channel that somebody left running and that nothing stops: no session, and nothing is sent. */
    model::reset();
    model::g_plain[power::kI2c5DmaPhys + 0x08u] = 1u;
    model::g_channel_dead = true;
    CHECK(!Session(malum::mt6893_i2c::Bus::I2c5).ready() && logged("its DMA channel does not stop"));
    model::g_channel_dead = false;
    CHECK(Session(malum::mt6893_i2c::Bus::I2c5).ready() && model::g_i2c_transfers == transfers);
    model::reset();
}

void test_touch_supply() {
    using namespace power;
    const auto start = [](uint8_t control, uint8_t volts) {
        model::reset();
        model::g_ldo[kLdo2Control] = control;
        model::g_ldo[kLdo2Voltage] = volts;
        model::g_ldo_writes = 0u;
    };
    for (const uint8_t volts : {0x8Au, 0x8Du, 0x90u}) { /* as after Linux: nothing is written */
        start(0xC4u, volts);
        CHECK(supply_touchscreen() && model::g_ldo_writes == 0u && !logged("supply was"));
    }
    start(0x30u, 0x40u); /* off, in the mode with the least power, and at 1.8 V: the voltage first */
    const uint64_t began = model::g_now_us;
    CHECK(supply_touchscreen() && model::g_ldo_writes == 2u && model::g_ldo[kLdo2Control] == 0xC4u &&
          model::g_ldo[kLdo2Voltage] == 0x8Au && model::g_now_us - began >= 100000u);
    CHECK(model::g_ldo[kLdo3Control] == 0u && model::g_ldo[kLdo5Control] == 0u);
    start(0x80u, 0x40u); /* as the bootloader leaves it */
    CHECK(supply_touchscreen() && model::g_ldo[kLdo2Control] == 0xC4u);
    for (const uint8_t control : {0x01u, 0x4Cu}) { /* a bit that nobody knows */
        start(control, 0x40u);
        CHECK(supply_touchscreen() == ((control & 4u) != 0u) && model::g_ldo_writes == 0u &&
              logged("unknown settings"));
    }
    start(0xC4u, 0x40u);
    CHECK(supply_touchscreen() && model::g_ldo_writes == 1u && model::g_ldo[kLdo2Voltage] == 0x8Au);
    start(0x30u, 0x8Au);
    CHECK(supply_touchscreen() && model::g_ldo_writes == 1u && model::g_ldo[kLdo2Control] == 0xC4u);
    start(0xB0u, 0x8Au);
    CHECK(supply_touchscreen() && model::g_ldo[kLdo2Control] == 0xC4u);

    start(0x30u, 0x40u);
    model::g_ldo2_dead = true;
    CHECK(!supply_touchscreen() && logged("did not come up"));
    model::g_ldo2_dead = false;
    start(0x30u, 0x40u);
    model::g_i2c_errors = 1000u;
    CHECK(!supply_touchscreen() && model::g_ldo_writes == 0u && logged("cannot be read"));
    start(0x30u, 0x40u);
    model::g_bad_crc_replies = 1000u;
    CHECK(!supply_touchscreen() && model::g_ldo_writes == 0u);
    model::reset();
}

int main() {
    test_first_stage();
    test_touch_supply();
    test_five_volts();
    test_bus_counts();
    test_quiesce();
    test_start_and_read();
    test_requests_are_checked();
    test_nested_disk();
    test_last_check_alone();
    test_no_disk();
    test_write_errors();
    test_random_writes();
    test_scratch_test();
    test_write_speed();
    test_counted_writes();
    test_probes_do_not_write();
    test_command_faults();
    test_random_command_faults();
    test_swapped_card();
    test_stuck_write_dma();
    test_ddr50();
    test_sdr104();
    model::reset();
    test_card_that_refuses_four_lines();
    test_use();
    test_check();
    test_transfer_errors();
    test_stuck_dma_ends_all_transfers();
    test_start_failures();
    test_clocks_as_linux_left_them();
    test_recoverable_start();
    if (g_failures) return 1;
    std::puts("mt6893 sd driver: ok");
    return 0;
}
