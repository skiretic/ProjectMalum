/* Host test of the MT6893 microSD driver. The real mt6893_sd_power.cpp and mt6893_msdc.cpp run against a model of
 * the clock gates, I2C5 with its DMA, the MT6360 card supplies, MSDC1 with descriptor DMA, and an SD card.
 * The model is built from the same register facts as the driver, so it checks the driver's logic, order and
 * error handling, not those facts. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>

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
#define MmioRegion FakeMmio
#include "../malum-kext/mt6893_sd_power.cpp"
#include "../malum-kext/mt6893_msdc.cpp"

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
constexpr uint64_t kRam = 0x1C0000000ULL; /* above 4 GiB, as on the handheld */
constexpr size_t kRamBytes = 0x40000u;
alignas(16384) uint8_t g_ram[kRamBytes];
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
    return g_ram + (pa - kRam);
}

/* Clocks and pins */
std::map<uint64_t, uint32_t> g_plain;
bool gated(uint32_t status, uint32_t bit) {
    return (g_plain[power::kInfraAoPhys + status] & bit) != 0u;
}

/* A multiplexer takes the selected input over only on an update strobe, and only while its gate is open. */
uint32_t g_msdc_input, g_i2c_input, g_accesses;
uint32_t selected(const power::Mux &m) {
    return (g_plain[power::kTopckgenPhys + m.value] >> m.shift) & m.mask;
}
bool mux_open(const power::Mux &m) {
    return (g_plain[power::kTopckgenPhys + m.value] & m.gate) == 0u;
}
bool card_source_runs() { /* MAINPLL / 12; Linux's MSDCPLL is off */
    return !gated(0x94u, 1u << 16) && mux_open(power::kMuxMsdc1) && g_msdc_input == power::kMsdc1FromMainPll;
}

/* GIC: Linux leaves the I2C5 interrupt enabled, and a disable takes a while to have effect. */
constexpr uint64_t kGicDisable = power::kGicdPhys + 0x190u;
constexpr uint32_t kGicI2c5 = 1u << 21;
uint32_t g_gic_busy;
bool g_gic_stuck;

/* MT6360 supplies */
uint8_t g_ldo[64];
uint32_t g_i2c_errors, g_bad_crc_replies, g_i2c_transfers;

/* Card */
constexpr uint32_t kCardBlocks = 8192u; /* 4 MiB: CSD 2.0 C_SIZE = 7 */
std::vector<uint8_t> g_media;
struct Card {
    bool present = true, app = false, selected = false, ready = false;
    uint32_t refuse_wide = 0u; /* 1: with an error bit, 2: without an answer */
    uint32_t state = 0u, error = 0u, width = 1u, read_at = 0u, write_at = 0u, power_cycles = 0u;
    bool high_speed = false;
} g_card;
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

void ldo_apply(uint8_t r, uint8_t v) {
    const bool before = card_powered();
    g_ldo[r] = v;
    if (r == power::kLdo3Control || r == power::kLdo5Control) {
        g_ldo[r] = static_cast<uint8_t>((v & ~4u) | ((v & 0x40u) ? 4u : 0u));
        if (before && !card_powered()) {
            CHECK((reg(msdc::kRegCfg) & msdc::kCfgClockOn) == 0u); /* no clock into an unpowered card */
        }
        if (!before && card_powered()) {
            const uint32_t cycles = g_card.power_cycles, refuse_wide = g_card.refuse_wide;
            g_card = {};
            g_card.refuse_wide = refuse_wide;
            g_card.power_cycles = cycles + 1u;
        }
    }
}

void i2c_start() {
    using namespace power;
    const uint64_t dma = kI2c5DmaPhys, i2c = kI2c5Phys;
    CHECK(mux_open(kMuxI2c) && g_i2c_input == selected(kMuxI2c));
    CHECK(!gated(kGateI2c5.status, kGateI2c5.bit) && !gated(kGateApDma.status, kGateApDma.bit));
    CHECK(g_plain[i2c + 0x20u] == 0x1234u &&
          g_plain[i2c + 0x2Cu] == 0x77u); /* Linux's timing survives resets */
    CHECK(g_plain[dma + 0x08u] == 1u);
    ++g_i2c_transfers;
    g_plain[dma + 0x08u] = 0u;
    uint32_t &events = g_plain[i2c + 0x0Cu];
    if (g_i2c_errors) {
        --g_i2c_errors;
        events |= 3u;
        return;
    }
    CHECK(g_plain[i2c + 0x04u] == 0xC8u);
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

void send_command(uint32_t raw) {
    using namespace msdc;
    const uint32_t index = raw & 63u, type = (raw >> 7) & 7u, arg = reg(kRegSdcArg);
    CHECK((reg(kRegCfg) & kCfgClockOn) && card_source_runs());
    CHECK((reg(kRegSdcSts) & kStsCmdBusy) == 0u);
    const bool app = g_card.app;
    g_card.app = false;
    if (!g_card.present || !card_powered()) return raise(kIntCmdTimeout);
    if (g_card.state < 3u) CHECK(card_hz(182000000u, (reg(kRegCfg) >> 8) & 0xFFFu) <= 400000u);
    const uint32_t status = (g_card.state << 9) | 0x100u | g_card.error;
    const bool data = (raw & (3u << 11)) != 0u;
    if (data) {
        CHECK(((raw & (1u << 12)) != 0u) == (reg(kRegBlkNum) > 1u));
        CHECK((reg(kRegSdcCfg) & kSdcWidthMask) == (g_card.width == 4u ? kSdcWidth4 : 0u));
        g_pending = index;
        g_data_block = (raw >> 16) & 0xFFFu;
    }
    g_card.error = 0u;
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
        CHECK(app && type == 3u && (arg & (1u << 24)) == 0u); /* no 1.8 V request */
        g_resp[0] = 0x40FF8000u | (g_card.ready ? 0x80000000u : 0u);
        g_card.ready = true; /* ready at the second question */
        return raise(kIntCmdReady);
    case 2u:
        g_resp[3] = 0x03534453u; /* SanDisk, "SD", "SD128", 8.0 */
        g_resp[2] = 0x44313238u;
        g_resp[1] = 0x80000000u;
        g_resp[0] = 0x00000001u;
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
            g_small[16] = 1u;
            g_card.high_speed = true;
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
    case 12u:
        CHECK(raw & (1u << 14));
        if (g_card.state == 4u) { /* illegal here: no answer, and the next status says so */
            g_card.error = 1u << 22;
            return raise(kIntCmdTimeout);
        }
        g_card.state = 4u;
        return answer(status);
    case 17u:
    case 18u:
    case 24u:
    case 25u:
        CHECK(g_card.state == 4u && g_data_block == 512u && type == 1u);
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
    if ((g_hang_data || g_fail_data) && (g_pending == 17u || g_pending == 24u)) g_card.state = 4u;
    if (g_hang_data) {
        --g_hang_data;
        reg(kRegDmaCfg) |= kDmaActive;
        return;
    }
    if (g_fail_data) {
        --g_fail_data;
        std::memset(data, 0xEE, bytes);
        return raise(g_fail_events);
    }
    const uint64_t at = static_cast<uint64_t>(g_card.read_at) * 512u;
    if (g_pending == 17u || g_pending == 18u) {
        std::memcpy(data, &g_media.at(at), bytes);
        CHECK(at + bytes <= g_media.size());
        if (g_pending == 17u) g_card.state = 4u;
    } else if (g_pending == 24u || g_pending == 25u) {
        CHECK(at + bytes <= g_media.size());
        std::memcpy(&g_media.at(at), data, bytes);
        ++g_writes;
        if (g_pending == 24u) g_card.state = 4u;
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
    if (!is_msdc(pa)) {
        if (pa == power::kGpioPhys + 0x200u) return g_card.present ? 0u : 1u << 23;
        if (pa == power::kGicdPhys && g_gic_busy) return --g_gic_busy, 1u << 31;
        return g_plain[pa];
    }
    CHECK(!gated(0x94u, 1u << 4)); /* reading a stopped block would hang the bus */
    const uint32_t off = static_cast<uint32_t>(pa - kMsdcPhys);
    if (off == kRegPs) return kPsDat0;
    if (off == kRegCfg) return reg(off) | (card_source_runs() ? kCfgClockStable : 0u);
    if (off >= kRegResp0 && off < kRegResp0 + 16u) return g_resp[(off - kRegResp0) / 4u];
    return reg(off);
}

void write(uint64_t pa, uint32_t v) {
    ++g_accesses;
    using namespace msdc;
    using namespace power;
    if (is_msdc(pa)) {
        CHECK(!gated(0x94u, 1u << 4));
        const uint32_t off = static_cast<uint32_t>(pa - kMsdcPhys);
        if (off == kRegInt) {
            reg(off) &= ~v;
        } else if (off == kRegCfg) {
            if ((reg(off) ^ v) & 0x7FFF00u) CHECK(gated(0x94u, 1u << 16) && !(v & kCfgClockOn));
            reg(off) = v & ~(kCfgReset | kCfgClockStable);
        } else if (off == kRegFifoCs) {
            reg(off) = 0u;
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
    if (pa == kTopckgenPhys + kMuxMsdc1.update && (v & kMuxMsdc1.update_bit) && mux_open(kMuxMsdc1))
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
}

/* What an orderly Linux shutdown leaves behind: gates closed, supplies off, signalling still set to 1.8 V. */
void reset() {
    using namespace power;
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
    g_plain[kApmixedPhys + 0x344u] = 84u << 14; /* 26 MHz x 84 = 2184 MHz */
    g_plain[kGpioPhys + 0x360u] = 0x11111000u;
    g_plain[kGpioPhys + 0x370u] = 1u;
    g_plain[kI2c5Phys + 0x20u] = 0x1234u;
    g_plain[kI2c5Phys + 0x2Cu] = 0x77u;
    std::memset(g_ldo, 0, sizeof(g_ldo));
    g_ldo[kLdo3Voltage] = 0x3Au;
    g_ldo[kLdo5Voltage] = 0x70u;
    g_card = {};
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
    g_media.assign(static_cast<size_t>(kCardBlocks) * 512u, 0u);
    for (size_t i = 0; i < g_media.size(); ++i)
        g_media[i] = static_cast<uint8_t>((i * 31u) ^ (i >> 9));
    msdc::g_ctl = {};
    power::g_top = power::g_infra = power::g_gpio = power::g_apmixed = power::g_gicd = power::g_i2c =
        power::g_i2c_dma = {};
    power::g_i2c_buffer = {};
}
} // namespace model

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
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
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
/* As XNU does it: a bare name is the number 1, and a value that is not a number is copied as text, whatever the
 * caller wanted. */
int kpi_PE_parse_boot_argn(const char *name, void *out, int size) {
    std::istringstream words(model::g_boot_args);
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
        return 1;
    }
    return 0;
}
uintptr_t kpi_ml_io_map(uint64_t pa, uint64_t n) {
    return reinterpret_cast<uintptr_t>(model::ram(pa, n));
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
    CHECK(model::g_msdc_input == power::kMsdc1FromMainPll);
    CHECK(model::g_plain[model::kGicDisable] == 1u); /* only the I2C5 interrupt was turned off */
    CHECK(model::g_card.high_speed && model::g_card.width == 4u);
    CHECK(msdc::g_ctl.block_count == model::kCardBlocks && msdc::g_ctl.card_clock_hz == 45500000u);
    CHECK(logged("SanDisk") && logged("read only"));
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
    CHECK(request(m, 0u, 2u, r) == kIOReturnLockedWrite);
    m.direction = kIODirectionIn;
    model::g_card.present = false;
    CHECK(request(m, 0u, 2u, r) == kIOReturnOffline);
    CHECK(r.calls == 0 && model::g_writes == 0u);
}

void test_writes_need_the_boot_arg() {
    model::reset();
    model::g_boot_args = "-v malum_sd_write=1";
    CHECK(msdc::register_service());
    CHECK(logged("WRITABLE"));
    IOMemoryDescriptor m{std::vector<uint8_t>(200u * 512u, 0xA5u), kIODirectionOut};
    const std::vector<uint8_t> before = model::g_media;
    Result r;
    CHECK(request(m, 1000u, 200u, r) == kIOReturnSuccess && r.status == kIOReturnSuccess);
    CHECK(std::memcmp(&model::g_media[1000u * 512u], m.bytes.data(), m.bytes.size()) == 0);
    CHECK(std::memcmp(model::g_media.data(), before.data(), 1000u * 512u) == 0);
    CHECK(std::memcmp(&model::g_media[1200u * 512u], &before[1200u * 512u], before.size() - 1200u * 512u) ==
          0);
}

void test_other_values_keep_the_card_read_only() {
    for (const char *args : {"malum_sd_write=no", "malum_sd_write=off", "malum_sd_write=0", "malum_sd_write",
                             "malum_sd_write=2", "malum_sd_write=1 malum_sd_write=0"}) {
        model::reset();
        model::g_boot_args = args;
        CHECK(msdc::register_service() && logged("read only"));
        IOMemoryDescriptor m{std::vector<uint8_t>(512u, 0xA5u), kIODirectionOut};
        Result r;
        CHECK(request(m, 1000u, 1u, r) == kIOReturnLockedWrite && model::g_writes == 0u);
    }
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

void test_check() {
    model::reset();
    model::g_boot_args = "rd=md0 malum_sd_check=0:300,8191:1,8191:2";
    CHECK(msdc::register_service());
    char want[80];
    std::snprintf(want, sizeof(want), "check 0:300 read, CRC-32 %#010x,",
                  msdc::crc32(0u, model::g_media.data(), 300u * 512u));
    CHECK(logged(want));
    std::snprintf(want, sizeof(want), "check 8191:1 read, CRC-32 %#010x,",
                  msdc::crc32(0u, &model::g_media[8191u * 512u], 512u));
    CHECK(logged(want) && !logged("check 8191:2"));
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
            Result r;
            CHECK(request(m, 40u, blocks, r) == kIOReturnSuccess && r.status == kIOReturnSuccess);
            CHECK(std::memcmp(m.bytes.data(), &model::g_media[40u * 512u], blocks * 512u) == 0);
        }
    }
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
    model::g_boot_args = "malum_sd=0";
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
    model::g_plain[power::kApmixedPhys + 0x340u] = 0u;
    fails_with("MAINPLL is not usable");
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

int main() {
    test_start_and_read();
    test_requests_are_checked();
    test_writes_need_the_boot_arg();
    test_other_values_keep_the_card_read_only();
    test_card_that_refuses_four_lines();
    test_check();
    test_transfer_errors();
    test_stuck_dma_ends_all_transfers();
    test_start_failures();
    test_recoverable_start();
    if (g_failures) return 1;
    std::puts("mt6893 sd driver: ok");
    return 0;
}
