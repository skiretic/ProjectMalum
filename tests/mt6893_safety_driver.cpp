// SPDX-License-Identifier: MIT
/* Host test of the MT6893 safety driver. The real mt6893_safety.cpp, mt6893_shutdown.cpp, mt6893_pmic.cpp and mt6893_i2c.cpp
 * run against a model of the clock gates, pins, PWM, both kinds of temperature sensor, the power chip behind its wrapper,
 * and I2C3 and I2C7 with the second charger and the amplifiers. The model is built from the same register facts as the
 * driver, so it checks the driver's logic, order and error handling, not those facts.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/mt6893_safety_proto.hpp, mt6893_i2c.cpp and mt6893_pmic.cpp. */
#include <algorithm>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>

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
    uint64_t rd64(uint32_t off) const { return rd32(off) | static_cast<uint64_t>(rd32(off + 4u)) << 32; }
    void wr64(uint32_t off, uint64_t v) const {
        wr32(off, static_cast<uint32_t>(v));
        wr32(off + 4u, static_cast<uint32_t>(v >> 32));
    }
};
} // namespace malum
#define MALUM_HOST_TEST 1
#define MmioRegion FakeMmio
#define udelay ::kpi_IODelay /* the model's time, not this computer's */
#define cpu_cache_clean_inv(va, len) ((void)(va), (void)(len))
#include "../drivers/experimental/mt6893/mt6893_i2c.cpp"
#include "../drivers/experimental/mt6893/mt6893_pmic.cpp"
#include "../drivers/experimental/mt6893/mt6893_safety.cpp"
#include "../drivers/experimental/mt6893/mt6893_shutdown.cpp"

#include "../drivers/experimental/mt6893/mt6893_audio_hw.cpp"
#include "../drivers/experimental/mt6893/mt6893_audio_test.cpp"
void malum::load_log::print_kept() noexcept {}
static int32_t g_scheduler_mc = 0; /* what the scheduler was told last */
void malum::mt6893_sched_big::heat(int32_t mc) noexcept {
    g_scheduler_mc = mc;
}

using namespace malum;
namespace safety = malum::mt6893_safety;

namespace model {
constexpr uint64_t kInfra = 0x10001000u, kGpio = 0x10005000u, kPwm = 0x11006000u, kWrap = 0x10026000u;
constexpr uint64_t kAfe = 0x11210000u;
constexpr uint64_t kRam = 0x1C0000000ULL;
alignas(16384) uint8_t g_ram[0x40000];
size_t g_ram_used;
std::map<uint64_t, uint32_t> g_regs;
std::map<uint32_t, uint16_t> g_pmic;
mt6893_audio::jack::SimChip g_jack;
std::map<uint32_t, uint8_t> g_chip; /* bus << 16 | address << 8 | register */
uint64_t g_now_us, g_end_us;
std::string g_log, g_args, g_node;
std::function<void()> g_every; /* before each look */
std::function<void()> g_nap;   /* while one thread waits for the other in stop_devices() */
int32_t g_soc_mc, g_board_raw, g_mv;
int16_t g_current;
uint32_t g_peak;                   /* fastest that the fan ran */
uint32_t g_least;                  /* lowest speed that was written, if a test sets it to more first */
std::function<void()> g_gate_read; /* once, before the next read of the PWM's clock gate */
uint32_t duty();
uint32_t g_golden; /* what the sensors were calibrated with */
bool g_lvts_dead, g_lvts_frozen, g_adc_dead, g_pmic_dead, g_no_ack, g_stuck_amplifier;
uint32_t g_noise, g_pmic_writes, g_wait_value, g_i2c_writes;
uint32_t g_halts, g_reboots;
bool g_audio;           /* a test switches the amplifiers on */
std::string g_stopping; /* which devices stop_devices() has asked, in order */
bool g_reboot_hangs, g_idle_storage;
std::jmp_buf g_out;
void (*g_thread)(void *);

/* A start without Linux: controllers that nobody has set up, and what is behind their command register. */
bool g_cold;
bool g_stuck_charger; /* the second one takes no value */
struct Lvts {
    bool dead;      /* does not answer at all */
    uint32_t count; /* of its oscillator, 0: a broken one */
    std::map<uint32_t, uint32_t> odd; /* sensors that count differently */
    uint32_t connect;
    uint32_t stays; /* a register that takes no value, 0: none */
    uint64_t since; /* when it began to measure */
    uint64_t told;  /* when the last command was written */
    std::map<uint32_t, uint32_t> analog;
};
std::map<uint64_t, Lvts> g_lvts;
uint32_t g_heat_resets, g_limit_writes;
bool g_comparing;                  /* the hardware itself reads */
bool g_limit_bends;                /* never quite right, but it can be taken away */
uint64_t g_limit_sticks;           /* this controller takes one limit, not quite right, and never another */
std::map<uint64_t, bool> g_stage3; /* a controller has seen its limit */
int32_t g_cool_sensor; /* its fuse value is another chip's: -1 none */

constexpr uint32_t kCharger2 = 3u << 16 | 0x1Au << 8;

uint32_t &reg(uint64_t pa) {
    return g_regs[pa];
}
uint32_t gain(uint32_t sensor) {
    return 34000u + 100u * sensor;
}
uint32_t clock_of(uint32_t controller) {
    return 2700u + 10u * controller;
}
/* The controller that a register belongs to: its number, or -1; its first sensor. */
int32_t controller(uint64_t pa, uint32_t &first) {
    first = 0u;
    for (uint32_t i = 0u; i < safety::kControllers; first += safety::kLvts[i++].sensors) {
        const uint64_t base =
            (safety::kLvts[i].cpu ? safety::kLvtsCpuPhys : safety::kLvtsSocPhys) + safety::kLvts[i].offset;
        if (pa >= base && pa < base + 0x100u) return static_cast<int32_t>(i);
    }
    return -1;
}
/* The chip's own reset: compares the reading with the limit, from every state that is left between two writes. A sensor that isn't
 * measured reads 0, and that is hotter than any limit. True: too hot. */
bool compare_heat(uint64_t base) {
    const uint32_t choice = reg(base + 0xC0u), limit = reg(base + 0xCCu), sensor = choice >> 18 & 3u;
    if (limit == 0u) return false;
    const bool listens = (reg(0x10007030u) & 1u << 18) && !(reg(0x10007034u) & 1u << 18);
    CHECK(!listens || (choice >> 16 & 3u) == 2u || (choice & 0xFFFFu) >= limit); /* only one chosen sensor */
    g_comparing = true;
    const uint32_t reading = (reg(base) >> sensor & 1u) ? read(base + 0x90u + 4u * sensor) & 0xFFFFu : 0u;
    g_comparing = false;
    if (reading + (choice & 0xFFFFu) >= limit) return false;
    g_stage3[base] = true;
    if (listens) ++g_heat_resets;
    return true;
}
void lvts_write(uint64_t pa, uint32_t v) {
    uint32_t first = 0u;
    const int32_t number = controller(pa, first);
    const uint64_t base = pa & ~0xFFULL;
    const uint32_t off = static_cast<uint32_t>(pa - base);
    const bool own_reset = off == 0x0Cu || off == 0x10u || (off >= 0xC0u && off < 0xD0u);
    /* After Linux nothing but the chip's own reset is ever changed, and that only if it was asked for. */
    CHECK((g_cold || (own_reset && g_args.find("malum_heat_reset=") != std::string::npos)) && number >= 0 &&
          !(reg(0x10001090u) & 1u << 10));
    if (number < 0) return;
    Lvts &l = g_lvts[base];
    CHECK(off == 0xE4u || (reg(base + 0xE4u) & 1u));
    if (off == 0u && (v & 15u)) l.since = g_now_us;
    if (off == 0x10u || (off >= 0xC0u && off < 0xD0u)) ++g_limit_writes;
    if (off == 0x10u) {
        CHECK(v == 1u << 31);
        g_stage3[base] = false;
    } else if (l.stays == 0u || off != l.stays) {
        reg(pa) = v;
    }
    if (g_limit_sticks == base && off == 0xCCu && v != 0u)
        reg(pa) = v - 1u, l.stays = g_limit_bends ? 0u : off;
    (void)compare_heat(base);
    if (off != 0x50u) return;
    CHECK(g_now_us - l.told >= 5u); /* it holds one command */
    l.told = g_now_us;
    CHECK((v & 1u << 24) && !(reg(base) & 15u)); /* never while it measures */
    if (l.dead) return;
    reg(pa) = v & ~(1u << 24);
    if (v == 0x8103FFFFu)
        l.connect = 1u;
    else if (v == 0x8502FC55u && l.connect == 1u)
        reg(base + 0x4Cu) = 0x81u + static_cast<uint32_t>(number);
    else if (v == 0x81020000u)
        reg(base + 0xB0u) =
            l.analog[3u] != 2u ? 0u
                               : (l.odd.count(l.analog[0x0Du]) ? l.odd[l.analog[0x0Du]] : l.count) | 1u << 28;
    else {
        CHECK((v & 0xFFFF0000u) == 0x81030000u && (reg(base + 0x4Cu) & 0x80u));
        l.analog[v >> 8 & 0xFFu] = v & 0xFFu;
    }
}

bool stopped(uint32_t status, uint32_t bits) {
    return (reg(kInfra + status) & bits) != 0u;
}

void i2c_start(uint32_t bus, uint64_t i2c, uint64_t dma) {
    CHECK(!stopped(bus == 7u ? 0xC8u : 0x90u, bus == 7u ? 1u << 22 : 1u << 14) && !stopped(0xD8u, 1u << 31));
    if (bus == 3u) CHECK((reg(0x11CB2E00u) & 1u) == 0u);
    CHECK(reg(i2c + 0x20u) == (g_cold ? 0x13Bu : 0x1234u) && reg(i2c + 0x2Cu) == (g_cold ? 0x7Fu : 0x77u));
    const uint32_t address = reg(i2c + 0x04u) >> 1, tx_len = reg(dma + 0x24u);
    CHECK(address == (bus == 7u ? address & 0x5Au : 0x1Au));
    CHECK(!g_cold || (reg(i2c + 0x28u) == 0x7E01u && reg(i2c + 0x3Cu) == 0x1013u));
    if (g_cold && bus == 3u) CHECK((reg(kGpio + 0x440u) & 0xFFu) == 0x11u && reg(0x11EA00B0u) == 0xAF0Fu);
    const uint8_t *tx = g_ram + (reg(dma + 0x1Cu) - static_cast<uint32_t>(kRam));
    const uint32_t key = bus << 16 | address << 8 | tx[0];
    reg(dma + 0x08u) = reg(i2c + 0x24u) = 0u; /* over at once */
    if (g_no_ack) {
        reg(i2c + 0x0Cu) |= 2u;
        return;
    }
    if (reg(i2c + 0x10u) & 0x10u) {
        const uint32_t rx_len = reg(dma + 0x28u);
        CHECK(tx_len == 1u &&
              (rx_len == 1u || (rx_len == 8u && g_args.find("i2c_speed") != std::string::npos)));
        g_now_us += (reg(i2c + 0x48u) == 0x0404u ? 90u : 18u) * (rx_len + 3u); /* as measured, and as set */
        g_ram[reg(dma + 0x20u) - static_cast<uint32_t>(kRam)] = g_audio && tx[0] == 0u ? 0x76u : g_chip[key];
    } else {
        ++g_i2c_writes;
        if (bus == 3u) { /* the second charger: first the watchdog, then off */
            CHECK(tx_len == 2u && ((tx[0] == 5u && tx[1] == 0x87u) || (tx[0] == 1u && tx[1] == 0x8Bu)));
            CHECK(tx[0] == 5u || (g_chip[bus << 16 | address << 8 | 5u] & 0x30u) == 0u);
            if (!g_stuck_charger) g_chip[key] = tx[1];
        } else {
            CHECK(bus == 7u && tx_len == 2u && ((tx[0] == 1u && tx[1] == 0u) || g_audio));
            if (!(g_stuck_amplifier && address == 0x5Au)) g_chip[key] = tx[1];
        }
    }
    reg(i2c + 0x0Cu) |= 1u;
}

/* What DL1 reads from the ring now, with the word setting that Linux uses; with the other, nothing. */
int32_t playing(uint32_t side) {
    const uint64_t at = uint64_t{reg(kAfe + 0x50u)} << 32 | read(kAfe + 0x5Cu);
    int32_t word = 0;
    if ((reg(kAfe + 0x4Cu) & 0x13u) == 2u && at >= kRam && at + 8u <= kRam + sizeof(g_ram))
        std::memcpy(&word, g_ram + (at - kRam) + 4u * side, sizeof(word));
    return word;
}
/* The left side after the gain field, as the chip's filter draws it between the samples: sin(x) / x over kReach samples to either side,
 * at this very moment. The chip shows it kReach samples late; here it is early, for the driver silences what has been played. */
constexpr int kReach = 33;
bool g_gain_stage_open = false; /* a fault: the field reads as written, and does nothing */
int32_t after_gain() {
    const uint32_t start = reg(kAfe + 0x54u), size = reg(kAfe + 0x64u) + 1u - start,
                   offset = read(kAfe + 0x5Cu) - start;
    const uint64_t ring = uint64_t{reg(kAfe + 0x50u)} << 32 | start;
    if ((reg(kAfe + 0x4Cu) & 0x13u) != 2u || offset >= size || ring < kRam ||
        ring + size > kRam + sizeof(g_ram))
        return 0;
    const double part = static_cast<double>(g_now_us * 48u % 1000u) / 1000.0;
    double sum = 0.0, all = 0.0;
    for (int k = 0; k < 2 * kReach; ++k) {
        const double x = M_PI * (k - (kReach - 1) - part), h = x == 0.0 ? 1.0 : std::sin(x) / x;
        int32_t word = 0;
        std::memcpy(&word, g_ram + (ring - kRam) + (offset + 8u * static_cast<uint32_t>(k)) % size,
                    sizeof(word));
        sum += h * word;
        all += h;
    }
    const uint32_t field = g_gain_stage_open ? 65536u : reg(kAfe + 0x10Cu) >> 16;
    return static_cast<int32_t>(std::lround(sum / all / 256.0 * field / 65536.0));
}

uint32_t read(uint64_t pa) {
    if (g_gate_read && pa == kInfra + FAN_GATE_STATUS) std::exchange(g_gate_read, nullptr)();
    if (pa >= kPwm && pa < kPwm + 0x1000u) CHECK(!stopped(FAN_GATE_STATUS, FAN_GATE_BITS));
    for (const uint64_t base : {safety::kLvtsCpuPhys, safety::kLvtsSocPhys}) {
        if (pa < base || pa >= base + 0x400u) continue;
        CHECK(!stopped(0x90u, 1u << 10));
        const uint32_t off = static_cast<uint32_t>(pa - base) & 0xFFu;
        if (g_cold) CHECK(off == 0xE4u || (reg((pa & ~0xFFULL) + 0xE4u) & 1u)); /* could hang */
        if (off == 0x10u) {
            (void)compare_heat(pa & ~0xFFULL);
            return g_stage3[pa & ~0xFFULL] ? 1u << 31 : 0u;
        }
        if (off < 0x90u || off >= 0xA0u) return reg(pa);
        if (g_lvts_dead) return 0u;
        if (!g_lvts_frozen) ++g_noise;
        /* the reading for this temperature, which is what the hardware would give */
        const int64_t raw =
            static_cast<int64_t>(static_cast<int32_t>(g_golden) * 500 + 252500 - g_soc_mc) * 16384 / 252500;
        if (g_cold) { /* right only if every part of the setup is */
            uint32_t first = 0u;
            const auto n = static_cast<uint32_t>(controller(pa, first));
            const uint64_t at = pa & ~0xFFULL;
            Lvts &l = g_lvts[at];
            const uint32_t i = (off - 0x90u) / 4u, right = clock_of(n) * gain(first + i) >> 14;
            if (!(reg(at) >> i & 1u) || !(reg(at) & 1u << 9) || l.dead) return 0u;
            if (!g_comparing) {                     /* what software reads */
                CHECK(g_now_us - l.since >= 2000u); /* until then it could be a result from before */
                CHECK(l.stays != 0u || (reg(at + 0x40u) == 0x13121110u && reg(at + 0x48u) == 0x300u &&
                                        reg(at + 0x38u) == 0x492u && reg(at + 4u) == 0x10000Cu &&
                                        reg(at + 8u) == 0x10001u && (reg(at + 0x0Cu) & ~(1u << 31)) == 0u));
                CHECK(l.analog[0x0Du] == 0x10u && l.analog[6u] == 0xB8u && l.analog[8u] == 0xF1u &&
                      l.analog[7u] == 0xA6u);
            }
            const bool other = static_cast<int32_t>(first + i) == g_cool_sensor;
            return static_cast<uint32_t>(raw * reg(at + 0x54u + 4u * i) / right * (other ? 110 : 100) / 100 +
                                         g_noise % 3u) |
                   1u << 16;
        }
        return static_cast<uint32_t>(raw + g_noise % 3u) | 1u << 16;
    }
    if (pa == safety::kAuxadcPhys + 0x14u) {
        CHECK(!stopped(0x94u, 1u << 10) && (reg(safety::kAuxadcPhys + 0x94u) & 1u << 14));
        const bool asked = (reg(safety::kAuxadcPhys + 4u) & 1u) != 0u;
        return asked && !g_adc_dead ? static_cast<uint32_t>(g_board_raw) | 1u << 12 : 0u;
    }
    if (pa == kAfe + 0x380u) return reg(kAfe + 0x378u); /* its upper half */
    if (pa == kAfe + 0x384u) {                          /* where VUL12 writes */
        const bool runs = (reg(kAfe + 0x10u) & 0x80000001u) == 0x80000001u && (reg(kAfe) & 0x01000004u) == 0u;
        const uint32_t start = reg(kAfe + 0x37Cu), size = reg(kAfe + 0x38Cu) + 1u - start;
        return runs ? start + static_cast<uint32_t>(g_now_us * 48u / 125u / 64u * 64u % size) : 0u;
    }
    if (pa == 0x10000330u) { /* the link's phases */
        const uint32_t phase = g_pmic[0x23E4u] & 0x7Fu;
        /* The inverted clock moves the edge, so there is something to choose from. */
        const uint32_t edge = (reg(kAfe + 0xE00u) & 1u << 31) != 0u ? 22u : 2u;
        return (reg(0x1000032Cu) & 1u) != 0u ? 0x30000033u + (phase >= edge ? 0x11u : 0u) : 0u;
    }
    if (pa == kAfe + 0x5Cu) { /* where DL1 reads */
        const uint32_t start = reg(kAfe + 0x54u), size = reg(kAfe + 0x64u) + 1u - start;
        const bool runs = (reg(kAfe + 0x10u) & 0x11u) == 0x11u && (reg(kAfe) & 0x06000004u) == 0u;
        return runs ? start + static_cast<uint32_t>(g_now_us * 48u / 1000u * 8u % size) : 0u;
    }
    if (pa == kAfe + 0xBC8u) return static_cast<uint32_t>(playing(0u));
    if (pa == kAfe + 0xBC4u) return static_cast<uint32_t>(playing(1u));
    if (pa == kAfe + 0xC64u) return static_cast<uint32_t>(after_gain()) & 0xFFFFFFFu;
    if (pa == kWrap + 0xCA8u) return 1u << 15 | (g_pmic_dead ? 2u : g_wait_value) << 1;
    return reg(pa);
}

void pmic_command(uint32_t command) {
    const uint32_t r = command & 0xFFFFu;
    if (command & (1u << 29)) {
        ++g_pmic_writes;
        const auto v = static_cast<uint16_t>(reg(kWrap + 0xC84u));
        CHECK((g_audio && r != 0x0D0Au && r != 0x1108u) ||
              (r == 0x0D0Au && ((v ^ g_pmic[r]) & ~0x0009u) == 0u) || (r == 0x1108u && v <= 1u) ||
              (r == 0x1B48u && v == ((g_pmic[r] & ~0x7Fu) | 0x28u)) ||
              (r == 0x1F08u && v == (g_pmic[r] | 1u)) || (r == 0x1BEAu && v == 0x60u) ||
              (r == 0x1F98u && v == ((g_pmic[r] & ~0x0F00u) | 0x0D00u)));
        g_pmic[r] = v;
        if (r == 0x0D0Au) g_pmic[r] = static_cast<uint16_t>((v & 0x7FFFu) | ((v & 1u) << 15));
        if (r == 0x1108u && v == 1u)
            g_pmic[0x1088u] = static_cast<uint16_t>(0x8000u | (g_mv * 32768 / 6300 + 1));
        if (r == 0x1108u && v == 0u) g_pmic[0x1088u] = 0u;
        if (r == 0x1C9Au) g_pmic[0x1C9Eu] = v;
        if (r == 0x00DAu || r == 0x00E0u || r == 0x00E6u) g_pmic[r - 2u] |= v; /* pins: set, clear */
        if (r == 0x00DCu || r == 0x00E2u || r == 0x00E8u) g_pmic[r - 4u] &= static_cast<uint16_t>(~v);
        g_jack.written(static_cast<uint16_t>(r), v);
        return;
    }
    g_pmic[0x0D8Au] = static_cast<uint16_t>(g_current);
    if (r == 0x23C6u)
        g_pmic[r] = static_cast<uint16_t>((playing(0u) >> 19 & 0xFF) | (playing(1u) >> 19 & 0xFF) << 8);
    reg(kWrap + 0xC94u) = g_jack.read(static_cast<uint16_t>(r), g_pmic[r]);
    g_wait_value = 6u;
}

void write(uint64_t pa, uint32_t v) {
    if (pa >= kPwm && pa < kPwm + 0x1000u) CHECK(!stopped(FAN_GATE_STATUS, FAN_GATE_BITS));
    if ((pa >= safety::kLvtsCpuPhys && pa < safety::kLvtsCpuPhys + 0x1000u) ||
        (pa >= safety::kLvtsSocPhys && pa < safety::kLvtsSocPhys + 0x1000u))
        return lvts_write(pa, v); /* after Linux they are only ever read */
    const std::pair<uint32_t, uint32_t> gates[] = {
        {0x84u, 0x90u}, {0x8Cu, 0x94u}, {0xA8u, 0xACu}, {0xC4u, 0xC8u}, {0xD4u, 0xD8u}};
    for (const auto &[run, status] : gates)
        if (pa == kInfra + run) reg(kInfra + status) &= ~v;
    if (pa == 0x11CB2E04u) reg(0x11CB2E00u) &= ~v;
    if (pa == 0x11008E04u) reg(0x11008E00u) &= ~v;
    if (pa == kWrap + 0xCA4u) g_wait_value = 0u;
    if (pa == 0x11CB000Cu || pa == 0x11D0300Cu) {
        reg(pa) &= ~v;
        return;
    }
    if (pa >= 0x0C000180u && pa < 0x0C000200u) { /* interrupt disable registers */
        reg(pa) &= ~v;
        return;
    }
    if (pa == 0x10007030u || pa == 0x10007034u) {
        CHECK(v >> 24 == (pa == 0x10007030u ? 0x33u : 0x44u)); /* its key */
        CHECK(((v ^ reg(pa)) & 0xFBFFFFu) == 0u);
        reg(pa) = v & 0xFFFFFFu;
        for (const safety::LvtsController &c : safety::kLvts)
            (void)compare_heat((c.cpu ? safety::kLvtsCpuPhys : safety::kLvtsSocPhys) + c.offset);
        return;
    }
    reg(pa) = v;
    if ((pa >= kPwm && pa < kPwm + 0x1000u) || pa - kGpio < 0x1000u)
        g_peak = duty() > g_peak ? duty() : g_peak;
    if (pa == kPwm + FAN_PWM_DUTY) g_least = std::min(g_least, (v + 1u) * 255u / FAN_PERIOD_TICKS);
    if (pa == kWrap + 0xC80u) pmic_command(v);
    if (pa == 0x11CB0024u && (v & 1u)) i2c_start(3u, 0x11CB0000u, 0x11000300u);
    if (pa == 0x11D03024u && (v & 1u)) i2c_start(7u, 0x11D03000u, 0x11000600u);
}

uint32_t duty() {
    const bool on = (reg(kPwm) & 2u) && (reg(kGpio + 0x100u) & reg(kGpio) & (1u << 18)) &&
                    ((reg(kGpio + 0x420u) >> 16) & 15u) == 1u && ((reg(kGpio + 0x320u) >> 8) & 15u) == 0u;
    const uint32_t period = reg(kPwm + 0x7Cu) + 1u;
    return on ? ((reg(kPwm + 0x80u) + 1u) * 255u + period - 1u) / period : 0u;
}
uint64_t log64(uint32_t off) {
    return reg(0x2000E0000ULL + off) | static_cast<uint64_t>(reg(0x2000E0004ULL + off)) << 32;
}
void set_log64(uint32_t off, uint64_t v) {
    reg(0x2000E0000ULL + off) = static_cast<uint32_t>(v);
    reg(0x2000E0004ULL + off) = static_cast<uint32_t>(v >> 32);
}

/* The record as loader.c leaves it. */
void hand_over(uint32_t golden, int32_t soc_mc, int32_t board) {
    uint8_t r[safety::kHandoverBytes] = {0x4D, 0x36, 0x54, 0x48, 1, 0, 56, 0, static_cast<uint8_t>(golden),
                                         17};
    const auto put = [&](uint32_t at, int32_t mc) {
        r[at] = static_cast<uint8_t>(mc / 100);
        r[at + 1u] = static_cast<uint8_t>((mc / 100) >> 8);
    };
    put(10u, board);
    for (uint32_t i = 0u; i < 17u; ++i)
        put(12u + 2u * i, soc_mc);
    const uint32_t crc = safety::record_crc(r, 52u);
    std::memcpy(r + 52, &crc, 4u);
    const uint64_t page = safety::kHandoverPhys;
    reg(page) = static_cast<uint32_t>(safety::kHandoverMagic);
    reg(page + 4u) = static_cast<uint32_t>(safety::kHandoverMagic >> 32);
    reg(page + 8u) = safety::kHandoverBytes;
    for (uint32_t i = 0u; i < safety::kHandoverBytes; i += 4u)
        std::memcpy(&reg(page + 16u + i), r + i, 4u);
}

/* The fuse values as loader.c leaves them, of a chip that does not exist. */
void hand_over_fuses(uint32_t golden, const std::function<void(uint8_t *)> &damage = nullptr) {
    uint8_t p[884] = {220u};
    const auto put = [&](uint32_t at, uint32_t v) { p[safety::fuse_byte(at)] = static_cast<uint8_t>(v); };
    for (uint32_t i = 0u; i < safety::kSensors; ++i)
        for (uint32_t b = 0u; b < 3u; ++b)
            put(4u + 4u * i + b, gain(i) >> (8u * b));
    for (uint32_t i = 0u; i < safety::kControllers; ++i)
        for (uint32_t b = 0u; b < 3u; ++b)
            put(safety::kFuseClock[i][b], clock_of(i) >> (8u * b));
    put(3u, golden);
    p[4u * 31u] = 0x10u;                /* the chip's class */
    for (uint32_t i = 0u; i < 14u; ++i) /* for the CPU's voltages */
        p[4u * (51u + i)] = static_cast<uint8_t>(0x21u + i), p[4u * (51u + i) + 3u] = 0x80u;
    if (damage) damage(p);
    const uint64_t at = safety::kHandoverPhys + safety::kFusesAt;
    reg(at) = static_cast<uint32_t>(safety::kFusesMagic);
    reg(at + 4u) = static_cast<uint32_t>(safety::kFusesMagic >> 32);
    reg(at + 8u) = sizeof(p);
    reg(at + 12u) = safety::record_crc(p, sizeof(p));
    for (uint32_t i = 0u; i < sizeof(p); i += 4u)
        std::memcpy(&reg(at + 16u + i), p + i, 4u);
}

/* After Linux's shutdown: fan off and without power, amplifiers left on, sensors measuring. */
void reset(const std::string &args = "") {
    g_regs.clear();
    g_pmic.clear();
    g_chip.clear();
    std::memset(g_ram, 0, sizeof(g_ram));
    g_ram_used = 0u;
    reg(kInfra + 0x90u) = FAN_GATE_BITS | 1u << 14;
    reg(kInfra + 0x94u) = reg(kInfra + 0xC8u) = reg(kInfra + 0xD8u) = ~0u;
    reg(0x11CB2E00u) = 3u;
    reg(kGpio + 0x420u) = 0x11121111u;
    reg(0x11CB0020u) = reg(0x11D03020u) = 0x1234u;
    reg(0x11CB002Cu) = reg(0x11D0302Cu) = 0x77u;
    for (const safety::LvtsController &c : safety::kLvts) {
        const uint64_t base = (c.cpu ? safety::kLvtsCpuPhys : safety::kLvtsSocPhys) + c.offset;
        reg(base + 0xE4u) = 1u;
        reg(base) = 0x200u | ((1u << c.sensors) - 1u);
        for (uint32_t i = 0u; i < c.sensors; ++i)
            reg(base + 0x54u + 4u * i) = 5000u;
    }
    g_chip[7u << 16 | 0x58u << 8 | 1u] = g_chip[7u << 16 | 0x5Au << 8 | 1u] = 7u;
    g_chip[kCharger2 | 1u] = 0x8Bu;
    g_chip[kCharger2 | 5u] = 0x87u;
    g_stuck_charger = false;
    g_now_us = 5000000u;
    set_log64(RL_HZ, 1000000u);
    set_log64(RL_WDT_PA, 0x10007000u);
    set_log64(RL_LAST, g_now_us + 86400ULL * 1000000u);
    g_soc_mc = 45000;
    g_board_raw = 1610; /* 41 C */
    g_mv = 3900;
    g_current = -800;
    g_golden = 40u;
    g_peak = 0u;
    g_lvts_dead = g_lvts_frozen = g_adc_dead = g_pmic_dead = g_no_ack = g_stuck_amplifier = false;
    g_noise = g_pmic_writes = g_wait_value = g_i2c_writes = g_halts = g_reboots = 0u;
    g_reboot_hangs = g_audio = false;
    g_idle_storage = true;
    g_stopping.clear();
    mt6893_i2c::g_forbidden = mt6893_i2c::g_tuned = false;
    g_every = g_nap = nullptr;
    g_thread = nullptr;
    g_node = "/arm-io/mt6893-safety";
    g_args = args;
    g_log.clear();
    g_cold = false;
    g_cool_sensor = -1;
    g_heat_resets = g_limit_writes = 0u;
    g_limit_sticks = 0u;
    g_limit_bends = false;
    g_stage3.clear();
    g_lvts.clear();
    safety::g = {};
    mt6893_i2c::g_state = {};
    mt6893_pmic::g_wrap = mt6893_pmic::g_infra = {};
    mt6893_pmic::g_taken = 0u;
    mt6893_shutdown::g_deadline_us = 0u;
    mt6893_shutdown::g_asked = mt6893_shutdown::g_stopping = mt6893_shutdown::g_stopped = false;
    mt6893_shutdown::g_step_us = 0u;
    mt6893_shutdown::g_cut = false;
}

/* After the first bootloader: nobody has touched the sensors or I2C3 and I2C7. */
void reset_cold(const std::string &args = "") {
    reset(args);
    g_cold = true;
    reg(kInfra + 0x90u) |= 1u << 10;
    for (uint32_t i = 0u; i < safety::kControllers; ++i) {
        const uint64_t base =
            (safety::kLvts[i].cpu ? safety::kLvtsCpuPhys : safety::kLvtsSocPhys) + safety::kLvts[i].offset;
        for (uint32_t off = 0u; off < 0x100u; off += 4u)
            reg(base + off) = 0u;
        g_lvts[base] = {false, clock_of(i), {}, 0u, 0u, 0u, 0u, {}};
    }
    reg(0x11008E00u) = 0x1Fu;
    reg(kGpio + 0x490u) = 0x33000022u;
    reg(0x11F20060u) = 0x00018002u;
    reg(0x11F200D0u) = 0xAF00u;
    for (const uint64_t i2c : {0x11CB0000u, 0x11D03000u, 0x11015000u})
        reg(i2c + 0x20u) = 0x1303u, reg(i2c + 0x2Cu) = 0u;
    reg(kGpio + 0x440u) = 0x11000000u;
    reg(0x11EA00B0u) = 0xAF00u;
    reg(0x11EA0050u) = 0x01800001u;
}

/* Start the driver and let its thread run for so long. True: it ended by cutting the power. */
bool run(uint32_t seconds) {
    if (!g_thread) safety::start();
    if (!g_thread) return false;
    g_end_us = g_now_us + seconds * 1000000ULL;
    const int why = setjmp(g_out);
    if (why == 0) safety::watch(nullptr);
    return why == 2;
}
bool logged(const char *text) {
    const bool found = g_log.find(text) != std::string::npos;
    if (!found) std::fprintf(stderr, "not logged: %s\n%s", text, g_log.c_str());
    return found;
}
} // namespace model

const std::string *g_tuning_property; /* speaker-tuning of the device tree */

/* The amplifiers are off before anything else is waited for. */
static void asked(const char *device) {
    if (model::g_stopping.empty() && safety::g.real && !model::g_no_ack && !model::g_stuck_amplifier)
        CHECK(mt6893_i2c::amplifiers_forbidden() && model::g_chip[7u << 16 | 0x58u << 8 | 1u] == 0u &&
              model::g_chip[7u << 16 | 0x5Au << 8 | 1u] == 0u);
    model::g_stopping += device;
}

namespace malum::mt6893_audio {
#ifndef MT6893_WITH_AUDIO /* mt6893_audio_driver_test.cpp has the real one */
bool quiesce(uint32_t wait_ms) noexcept {
    CHECK(wait_ms < 8000u);
    asked("audio ");
    return hw::quiesce(wait_ms);
}
#endif
} // namespace malum::mt6893_audio
namespace malum::mt6893_msdc {
bool quiesce(uint32_t) noexcept {
    asked("card ");
    return model::g_idle_storage;
}
} // namespace malum::mt6893_msdc
namespace malum::mt6893_gpu {
bool quiesce(uint32_t) noexcept {
    return !model::g_reboot_hangs; // both answers are seen
}
} // namespace malum::mt6893_gpu
namespace malum::mt6893_ufs {
bool quiesce(uint32_t) noexcept {
    asked("ufs ");
    return model::g_idle_storage;
}
} // namespace malum::mt6893_ufs
namespace malum::mt6893_usb {
bool quiesce() noexcept {
    return true;
}
} // namespace malum::mt6893_usb
namespace malum::mt6893_port_power {
uint32_t g_quiet_stops, g_looks; /* mt6893_port_power_test.cpp runs the real one */
bool quiesce(uint32_t, bool quiet) noexcept {
    g_quiet_stops += quiet;
    return true;
}
void check_alive(uint32_t) noexcept {
    ++g_looks;
}
} // namespace malum::mt6893_port_power
namespace malum::mt6893_charge {
bool quiesce(uint32_t) noexcept {
    return true;
}
} // namespace malum::mt6893_charge
namespace malum::mt6893_pd { /* mt6893_pd_test.cpp runs the real one */
bool quiesce(uint32_t) noexcept {
    return true;
}
void back_to_five(uint32_t) noexcept {}
} // namespace malum::mt6893_pd
namespace malum::mt6893_touch {
bool quiesce(uint32_t) noexcept {
    return true;
}
} // namespace malum::mt6893_touch

extern "C" {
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
    if (ms == 10u && model::g_nap) model::g_nap();
    if (ms != 100u && ms != 250u && ms != 1000u) return;
    if (model::g_every) model::g_every();
    if (model::g_now_us >= model::g_end_us) std::longjmp(model::g_out, 1);
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = ++model::g_now_us;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
}
void *kpi_IOCreateThread(IOThreadFunc fn, void *arg) {
    if (!model::g_thread) {
        model::g_thread = fn;
        return &model::g_thread;
    }
    if (!model::g_reboot_hangs || fn == mt6893_shutdown::last_words) fn(arg);
    return &model::g_thread;
}
int kpi_reboot_kernel(int howto, const char *) {
    CHECK(howto == 8);
    ++model::g_reboots;
    kpi_halt_all_cpus(0);
    return 0;
}
void kpi_halt_all_cpus(int reboot) {
    malum_halt_hook(static_cast<uint32_t>(reboot));
    ++model::g_halts;
    std::longjmp(model::g_out, 2);
}
int kpi_PE_parse_boot_argn(const char *name, void *out, int size) {
    CHECK(size == 4);
    std::istringstream words(model::g_args);
    int found = 0;
    for (std::string word; words >> word;) {
        const size_t equals = word.find('=');
        if (word.substr(0, equals) != name) continue;
        const int number = std::atoi(word.c_str() + equals + 1u);
        std::memcpy(out, &number, 4u);
        found = 1;
    }
    return found;
}
uintptr_t kpi_ml_io_map(uint64_t pa, uint64_t) {
    return reinterpret_cast<uintptr_t>(model::g_ram + (pa - model::kRam));
}
IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(IOOptionBits, size_t n, size_t) {
    if (model::g_ram_used + n > sizeof(model::g_ram)) return nullptr;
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
    *n = sizeof(model::g_ram);
    return model::kRam + static_cast<uint64_t>(reinterpret_cast<uint8_t *>(m) - model::g_ram);
}
void kpi_OSObject_release(const OSObject *) {}
const IORegistryPlane *kpi_IORegistryEntry_getPlane(const char *) {
    return reinterpret_cast<const IORegistryPlane *>(model::g_ram);
}
IORegistryEntry *kpi_IORegistryEntry_fromPath(const char *path, const IORegistryPlane *, char *, int *,
                                              IORegistryEntry *) {
    const bool audio = g_tuning_property && std::string(path) == "/arm-io/mt6893-audio";
    return audio || model::g_node == path ? reinterpret_cast<IORegistryEntry *>(model::g_ram) : nullptr;
}
OSObject *kpi_IORegistryEntry_copyProperty(const void *, const char *name) {
    CHECK(std::string(name) == "speaker-tuning");
    return reinterpret_cast<OSObject *>(const_cast<std::string *>(g_tuning_property));
}
unsigned int kpi_OSData_getLength(const OSObject *) {
    return static_cast<unsigned int>(g_tuning_property->size());
}
const void *kpi_OSData_getBytesNoCopy(const OSObject *) {
    return g_tuning_property->data();
}
}

using model::g_node;
using model::logged;

static void healthy() {
    model::reset();
    model::hand_over(40u, 47000, 42000);
    CHECK(!model::run(1u));
    CHECK(model::duty() == 255u && logged("calibration from Linux: ok") &&
          logged("fan starts at 255/255: ok"));
    CHECK(model::g_chip[7u << 16 | 0x58u << 8 | 1u] == 0u && model::g_chip[7u << 16 | 0x5Au << 8 | 1u] == 0u);
    CHECK(logged("amplifier 0x58 was on (0x7), now off") && logged("second charger: off"));
    CHECK(model::reg(safety::kHandoverPhys) == 0u &&
          model::reg(safety::kHandoverPhys + 24u) == 0u); /* taken */
    model::reset();
    model::hand_over(40u, 47000, 42000);
    CHECK(!model::run(3600u));
    CHECK(model::duty() == 77u && model::g_halts == 0u && !safety::g.suspect && safety::g.fan_repairs == 0u);
    const safety::Reading r = safety::last_reading();
    CHECK(r.protects && !r.stopping && r.soc_ok && r.board_ok && r.exact && r.duty == 77u &&
          r.now_ms - r.at_ms < 1100u);
    CHECK(g_scheduler_mc == r.soc_mc);
    CHECK(r.soc_mc > 44000 && r.soc_mc < 46000 && r.cpu_mc[7] > 44000 && r.cpu_mc[7] <= r.soc_mc);
    /* The watchdog may go on for a minute, not until the end of the run. */
    CHECK(model::log64(RL_LAST) > model::g_now_us + 55000000u &&
          model::log64(RL_LAST) < model::g_now_us + 61000000u);
    CHECK(model::g_i2c_writes == 2u); /* the two amplifiers */
    CHECK((model::g_pmic[0x0D0Au] & 0x8009u) == 0u && model::g_pmic[0x1108u] == 0u);
    /* The other pins and channels are as they were. */
    CHECK(model::reg(model::kGpio + 0x420u) == 0x11111111u);
    /* Somebody stops the fan: it comes back. */
    model::reg(model::kPwm) = 0u;
    model::reg(model::kInfra + 0x90u) |= FAN_GATE_BITS;
    model::run(2u);
    CHECK(model::duty() == 255u && logged("fan set up again: ok"));
}

/* The fan starts quiet if Linux's record says that all is cool, and nothing speeds it up while it is. */
static void quiet_start() {
    model::reset();
    model::hand_over(40u, 47000, 41000);
    CHECK(!model::run(3600u));
    CHECK(model::g_peak == 77u && model::duty() == 77u && logged("fan starts at 77/255: ok"));
    model::g_soc_mc = 86000;
    model::run(3u);
    CHECK(model::duty() == 255u);
    /* Linux's record does not excuse sensors that say nothing. */
    for (const bool adc : {false, true}) {
        model::reset();
        model::hand_over(40u, 47000, 41000);
        (adc ? model::g_adc_dead : model::g_lvts_dead) = true;
        CHECK(!model::run(3u) && model::duty() == 255u);
    }
    /* malum_fan_max, for tests: no failure at all makes it louder. */
    for (const int what : {0, 1, 2, 3, 4}) {
        model::reset("malum_fan_max=40 malum_safety=2");
        if (what != 0) model::hand_over(40u, what == 1 ? 80000 : 47000, 41000);
        if (what == 2) model::g_lvts_dead = model::g_adc_dead = model::g_pmic_dead = true;
        if (what == 3) model::g_soc_mc = 112000;
        CHECK(!model::run(400u) && logged("TEST ONLY"));
        CHECK(model::g_peak == (what == 4 ? 77u : 102u) && model::g_halts == 0u);
    }
}

static void calibration() {
    /* Asked before the start: Linux was there, and its record still counts. */
    model::reset();
    model::hand_over(40u, 45000, 41000);
    CHECK(!safety::without_linux() && !safety::from_bootloader());
    CHECK(!model::run(600u) && model::duty() < 255u && logged("calibration from Linux: ok"));
    model::reset("malum_no_linux=1");
    model::hand_over(40u, 45000, 41000);
    CHECK(safety::without_linux() && !safety::from_bootloader());
    /* None, and one that does not fit: never cooler than it is, and the fan stays at full speed. */
    for (const int what : {0, 1, 2}) {
        model::reset();
        model::g_soc_mc = 50000;
        if (what == 1) model::hand_over(1u, 50000, 41000);  /* reads 30.5 C: cooler than the board, almost */
        if (what == 2) model::hand_over(40u, 80000, 41000); /* Linux had 80 C a moment ago */
        CHECK(!model::run(600u));
        CHECK(model::duty() == 255u && model::g_halts == 0u);
        if (what != 0) CHECK(safety::g.compared);
        if (what == 0) CHECK(logged("none, Linux passed none") && logged("at most 60"));
        if (what == 2) CHECK(safety::g.suspect && logged("fell by more than 20 C") && logged("at most 60"));
        if (what == 1) CHECK(!safety::g.suspect || logged("cooler than the board"));
        /* and the limit then comes 10.5 C early, never late */
        model::g_soc_mc = 95000;
        if (what != 1) CHECK(model::run(5u) && logged("the chip is too hot"));
    }
}

static void without_linux() {
    const uint64_t page = safety::kHandoverPhys + safety::kFusesAt;
    model::reset_cold();
    model::hand_over_fuses(40u);
    /* The USB driver asks before this one starts, and has to get the same answer then. */
    CHECK(safety::without_linux() && safety::from_bootloader());
    CHECK(!model::run(2u) && model::duty() == 255u);
    CHECK(model::g_log.find("fuse values") == model::g_log.rfind("fuse values"));
    CHECK(logged("fuse values from the bootloader: ok") &&
          logged("sensors set up: 7 of 7 controllers, 0 sensors") && logged("I2C3 set up for 100 kHz: ok") &&
          logged("second charger: off"));
    CHECK(logged("I2C5 set up for 400 kHz: ok") && model::reg(0x11F00020u) == 0x1Bu &&
          model::reg(0x11F00028u) == 0x1201u && model::reg(0x11F0002Cu) == 0x23u &&
          model::reg(0x11F0003Cu) == 0x100Au && logged("I2C7 set up for 100 kHz: ok"));
    for (const uint64_t i2c : {0x11CB0000u, 0x11F00000u, 0x11D03000u, 0x11015000u})
        CHECK(model::reg(i2c + 0x48u) == 0u); /* the divider, only with malum_i2c_slow */
    CHECK(model::g_log.find("speed") == std::string::npos && model::g_log.find("TEST") == std::string::npos);
    CHECK(logged("I2C0 set up for 100 kHz: ok") && model::reg(0x11015020u) == 0x13Bu &&
          model::reg(0x11015028u) == 0x7E01u && model::reg(0x1101502Cu) == 0x7Fu &&
          model::reg(0x1101503Cu) == 0x1013u && model::reg(0x11008E00u) == 0x1Eu &&
          !(model::reg(model::kInfra + 0x90u) & 1u << 11));
    CHECK(model::reg(model::kGpio + 0x490u) == 0x33110022u && model::reg(0x11F20060u) == 2u &&
          model::reg(0x11F20080u) == 3u << 15 && model::reg(0x11F20020u) == 0x3Fu &&
          model::reg(0x11F200D0u) == 0xAF0Fu);
    /* Issue 211: one bus after the other divides its clock, and the time for each byte shows it. */
    constexpr uint64_t kI2c[] = {0x11CB0000u, 0x11F00000u, 0x11D03000u, 0x11015000u};
    for (uint32_t bus = 0u; bus < 4u; ++bus) {
        model::reset_cold("malum_i2c_speed=1 malum_i2c_slow=" + std::to_string(1u << bus));
        model::hand_over_fuses(40u);
        CHECK(!model::run(2u) && logged("speaker amplifiers: off") && logged("second charger: off"));
        for (uint32_t i = 0u; i < 4u; ++i)
            CHECK(model::reg(kI2c[i] + 0x48u) == (i == bus ? 0x0404u : 0u));
        const auto khz = [](const std::string &name) {
            const size_t at = model::g_log.find(name + " speed: ");
            return at == std::string::npos
                       ? 0
                       : std::atoi(model::g_log.c_str() + model::g_log.find("so ", at) + 3);
        };
        CHECK(khz("I2C3") == (bus == 0u ? 100 : 500) && khz("I2C7") == (bus == 2u ? 100 : 500));
        CHECK(logged("I2C5 speed: not measured, bus lost")); /* nobody answers there in this model */
    }
    model::reset_cold();
    model::hand_over_fuses(40u);
    CHECK(safety::from_bootloader() && !model::run(2u));
    for (uint32_t i = 0u; i < 0x400u; i += 4u) /* taken */
        CHECK(model::reg(page + i) == 0u);
    CHECK(model::reg(model::kGpio + 0x440u) == 0x11000011u && model::reg(0x11EA0050u) == 1u &&
          model::reg(0x11EA0070u) == 0x01800000u && model::reg(0x11EA0020u) == 0x3Fu);
    CHECK(!model::run(120u) && model::duty() == 77u && !safety::g.suspect &&
          safety::g.sensors_on == 0x1FFFFu);
    CHECK(safety::from_bootloader() && safety::chip_class() == 0x10u);
    uint32_t words[safety::kCpuFuses];
    CHECK(safety::take_cpu_fuses(words));
    for (uint32_t i = 0u; i < 14u; ++i)
        CHECK(words[i] == (0x80000021u + i));
    CHECK(safety::take_cpu_fuses(words));
    for (const uint32_t w : words) /* only once */
        CHECK(w == 0u);
    CHECK(model::reg(safety::kLvtsCpuPhys + 0x54u) == model::clock_of(0u) * model::gain(0u) >> 14);
    /* The limit is where it should be. */
    model::g_soc_mc = 104000;
    CHECK(!model::run(10u) && model::duty() == 255u);
    model::g_soc_mc = 106000;
    CHECK(model::run(5u) && logged("the chip is too hot"));

    /* The second charger, as somebody left it. */
    model::reset_cold();
    model::hand_over_fuses(40u);
    model::g_chip[model::kCharger2 | 1u] = 0x9Bu;
    model::g_chip[model::kCharger2 | 8u] = 0x14u;
    CHECK(!model::run(60u) && logged("second charger was on (0x9b, chip 0), now off") &&
          logged("second charger: off (0x8b 0)"));
    CHECK(model::g_chip[model::kCharger2 | 1u] == 0x8Bu && model::g_i2c_writes == 3u);
    CHECK(safety::second_charger_off() && safety::from_bootloader() &&
          malum::mt6893_port_power::g_looks >= 50u);
    model::g_chip[model::kCharger2 | 1u] = 0x9Bu; /* it comes back with its start values */
    model::g_chip[model::kCharger2 | 5u] = 0x9Fu & 0xB7u;
    CHECK(!model::run(20u) && model::g_chip[model::kCharger2 | 1u] == 0x8Bu &&
          model::g_chip[model::kCharger2 | 5u] == 0x87u && model::g_i2c_writes == 5u);

    /* One that cannot be switched off, is another chip, or gives 5 V: a few tries, then only the voltage protects. */
    for (const uint32_t what : {0u, 1u, 2u, 3u}) {
        model::reset_cold();
        model::hand_over_fuses(40u);
        model::g_stuck_charger = what == 0u;
        model::g_chip[model::kCharger2 | 0x0Bu] = what == 1u ? 0x10u : 0x08u;
        model::g_chip[model::kCharger2 | 1u] = what == 2u ? 0xBBu : what == 3u ? 0x95u : 0x9Bu;
        model::g_chip[model::kCharger2 | 8u] = 0x14u;
        CHECK(!model::run(120u) && logged("ON, WITHOUT CONTROL, CHARGING") && !safety::second_charger_off());
        CHECK(logged(what == 0u   ? "it stays on"
                     : what == 1u ? "another chip"
                     : what == 2u ? "it gives 5 V"
                                  : "unknown settings"));
        CHECK(model::g_i2c_writes == (what == 0u ? 7u : 2u)); /* two for the amplifiers */
        model::g_mv = 4380;
        CHECK(model::run(30u) && logged("charged too far"));
    }

    /* An oscillator that counts wrong: the factory's count. */
    model::reset_cold();
    model::hand_over_fuses(40u);
    model::g_lvts[safety::kLvtsCpuPhys].odd[1u] = 0u;
    model::g_lvts[safety::kLvtsSocPhys + 0x300u].odd = {{0u, 3500u}, {2u, 3500u}};
    CHECK(!model::run(120u) && model::duty() == 77u && logged("7 of 7 controllers, 3 sensors"));
    CHECK(model::reg(0x11278058u) == model::clock_of(0u) * model::gain(1u) >> 14 &&
          model::reg(0x1100B354u) == model::clock_of(6u) * model::gain(14u) >> 14);

    /* If that is so for all sensors of a controller, perhaps nothing answered: they count as missing. */
    for (const bool cpu : {false, true}) {
        model::reset_cold();
        model::hand_over_fuses(40u);
        const uint64_t base = cpu ? safety::kLvtsCpuPhys : safety::kLvtsSocPhys + 0x300u;
        model::g_lvts[base].count = cpu ? 0u : 3500u;
        CHECK(!model::run(120u) && model::duty() == (cpu ? 255u : 77u) && logged("6 of 7 controllers") &&
              logged(cpu ? "controller 0 NOT USED" : "controller 6 NOT USED") && !(model::reg(base) & 15u));
    }

    /* What is found is logged before anything is written. The clock of the first two runs already. */
    CHECK(logged("as found: reset unit") && logged("as found: sensor controller 2 has no clock"));
    model::reset_cold();
    model::hand_over_fuses(40u);
    model::reg(0x10007030u) = 0x40001u;
    model::reg(0x10007034u) = 0x40000u;
    for (const uint32_t offset : {0u, 0x100u})
        model::reg(safety::kLvtsCpuPhys + offset + 0xE4u) = 1u;
    CHECK(!model::run(120u) && model::duty() == 77u && logged("as found: reset unit 0x40001 0x40000") &&
          !logged("sensor controller 1 has no clock") && logged("sensor controller 2 has no clock"));
    CHECK(logged(
        "as found: sensor controller 6: measures 0, interrupts 0, protection 0, limits 0 0 0 (0: none)\n"));
    CHECK(!logged("NOT USED") && !logged(", not 0x"));

    /* Nothing was set: none of the registers of the chip's own reset is written. */
    CHECK(model::g_limit_writes == 0u);

    /* The chip's own reset, armed by whoever ran before: off only while the sensors are set up, then as it was. The number itself is
     * this chip's secret. */
    const uint64_t armed = safety::kLvtsCpuPhys + 0x100u;
    const auto arm_before = [&](uint32_t choice) {
        model::reset_cold();
        model::hand_over_fuses(40u);
        model::reg(armed + 0xE4u) = 1u;
        model::reg(armed) = 0x203u;
        model::reg(armed + 0x40u) = 0x13121110u;
        for (uint32_t n = 0u; n < 2u; ++n)
            model::reg(armed + 0x54u + 4u * n) = (model::clock_of(1u) * model::gain(2u + n) >> 14) + 8u;
        model::reg(armed + 0x0Cu) = 1u << 31 | 0x10u;
        model::reg(armed + 0xC0u) = choice;
        model::reg(armed + 0xC4u) = 9000u;
        model::reg(armed + 0xCCu) = 10089u;
        model::reg(0x10007030u) = 0x40001u;
    };
    const auto is_back = [&](uint32_t choice) {
        return model::reg(armed + 0xC0u) == choice && model::reg(armed + 0xC4u) == 9000u &&
               model::reg(armed + 0xC8u) == 0u && model::reg(armed + 0xCCu) == 10089u &&
               model::reg(armed + 0x0Cu) == 1u << 31 && model::reg(0x10007030u) == 0x40001u;
    };
    for (const uint32_t choice : {0x20000u, 0x60000u}) {
        arm_before(choice);
        CHECK(!model::run(120u) && model::duty() == 77u && logged("7 of 7 controllers") &&
              model::g_heat_resets == 0u);
        CHECK(logged("controller 1 was armed at 117 C before: put back as found") && is_back(choice) &&
              model::g_log.find("10089") == std::string::npos && safety::g.armed == 0u);
        CHECK(model::g_log.find("as found: sensor controller 1") < model::g_log.find("was armed at"));
        /* and it works */
        model::g_soc_mc = 116000;
        CHECK(!model::compare_heat(armed));
        model::g_soc_mc = 118000;
        CHECK(model::compare_heat(armed) && model::g_heat_resets == 1u);
    }
    /* It would mean something else now, or could go off at once: not put back, and the log says so. */
    const std::pair<const char *, std::function<void()>> other[] = {
        {"another temperature", [&] { model::reg(armed + 0x54u) = 5000u; }},
        {"another temperature", [&] { model::reg(armed + 0x54u) = 0u; }},
        {"other sensors are measured now", [&] { model::reg(armed) = 0x202u; }},
        {"other sensors are measured now", [&] { model::reg(armed + 0x40u) = 0x13121011u; }},
        {"nobody knows what it compares",
         [&] { model::reg(0x10007030u) = 1u, model::reg(armed + 0xC0u) = 0x30000u; }},
        {"less than 10 degrees away",
         [&] { model::reg(armed + 0xCCu) = 14300u, model::reg(0x10007030u) = 1u; }},
    };
    for (const auto &[why, change] : other) {
        arm_before(0x20000u);
        change();
        CHECK(!model::run(120u) && model::duty() == 77u && logged("7 of 7 controllers") &&
              model::g_heat_resets == 0u);
        CHECK(logged("NOT PUT BACK, the chip protects itself less now: ") && logged(why));
        for (const uint32_t offset : {0xC0u, 0xC4u, 0xC8u, 0xCCu})
            CHECK(model::reg(armed + offset) == 0u);
    }
    /* The limit does not go back in. */
    arm_before(0x20000u);
    model::g_limit_sticks = armed;
    CHECK(!model::run(120u) && model::g_heat_resets == 0u && logged("NOT PUT BACK") &&
          logged("it does not stay"));
    arm_before(0x20000u);
    model::g_limit_sticks = armed;
    model::g_limit_bends = true;
    CHECK(!model::run(120u) && model::duty() == 77u && model::g_heat_resets == 0u &&
          logged("it does not stay") && model::reg(armed + 0xC0u) == 0u && model::reg(armed + 0xCCu) == 0u);
    /* Its sensors can't be set up. */
    arm_before(0x20000u);
    model::g_lvts[armed].dead = true;
    CHECK(!model::run(120u) && model::duty() == 255u && model::g_heat_resets == 0u &&
          logged("was armed before and can't be now"));

    /* One that stays armed: it goes on measuring, since stopping it could set it off, and nobody believes it. */
    arm_before(0x20000u);
    model::g_lvts[armed].stays = 0xCCu;
    CHECK(!model::run(120u) && model::duty() == 255u && logged("controller 1 CAN'T BE DISARMED") &&
          logged("controller 1 NOT USED: it could not be disarmed") && logged("6 of 7 controllers"));
    CHECK(model::reg(armed) == 0x203u && model::g_heat_resets == 0u && !(safety::g.sensors_on & 0xCu) &&
          model::reg(0x10007030u) == 1u);

    /* A setting that does not read back is only logged, a clock that stays off is the end of it. */
    model::reset_cold();
    model::hand_over_fuses(40u);
    model::g_lvts[safety::kLvtsSocPhys + 0x200u].stays = 0x38u;
    model::g_lvts[safety::kLvtsSocPhys + 0x300u].stays = 0xE4u;
    CHECK(!model::run(120u) && model::duty() == 77u &&
          logged("controller 6 NOT USED: its clock does not run"));
    CHECK(logged("sensor controller 5: 0x38 reads 0, not 0x492") && logged("6 of 7 controllers"));

    /* A controller of the CPU that is dead: full speed. One of the modem: no matter. */
    for (const bool cpu : {false, true}) {
        model::reset_cold();
        model::hand_over_fuses(40u);
        model::g_lvts[cpu ? safety::kLvtsCpuPhys + 0x100u : safety::kLvtsSocPhys + 0x300u].dead = true;
        CHECK(!model::run(600u) && model::duty() == (cpu ? 255u : 77u) && logged("6 of 7 controllers"));
    }

    /* A sensor whose values are another one's reads far too cool. */
    model::reset_cold();
    model::hand_over_fuses(40u);
    model::g_cool_sensor = 5;
    CHECK(!model::run(120u) && model::duty() == 255u && logged("a sensor seems cooler than the board"));

    /* Values that are not what they should be: the sensors stay off, the fan at full speed, and the board's sensor watches. */
    const std::pair<const char *, std::function<void(uint8_t *)>> bad[] = {
        {"wrong count", [](uint8_t *p) { p[0] = 100u; }},
        {"the temperature is out of range", [](uint8_t *p) { p[safety::fuse_byte(3u)] = 0u; }},
        {"the temperature is out of range", [](uint8_t *p) { p[safety::fuse_byte(3u)] = 62u; }},
        {"a sensor's value is out of range", [](uint8_t *p) { p[safety::fuse_byte(0x45u)] = 0u; }},
        {"a controller's value is out of range", [](uint8_t *p) { p[safety::fuse_byte(0x47u)] = 0xFFu; }},
    };
    for (const auto &[why, damage] : bad) {
        model::reset_cold();
        model::hand_over_fuses(40u, damage);
        CHECK(!model::run(60u) && model::duty() == 255u && logged(why) && !safety::g.cold);
        CHECK(safety::from_bootloader() && safety::chip_class() == 0u);
        uint32_t words[safety::kCpuFuses];
        CHECK(!safety::take_cpu_fuses(words) && words[1] == 0u);
        CHECK(safety::g.amplifiers_done && logged("second charger: off")); /* their buses work all the same */
    }
    model::reset_cold();
    model::hand_over_fuses(40u);
    model::reg(page + 100u) ^= 1u;
    CHECK(!model::run(60u) && model::duty() == 255u && logged("wrong checksum"));
    model::g_board_raw = 700; /* over 60 C */
    CHECK(model::run(10u) && logged("the board is too hot"));
    /* A length that does not fit the page. */
    model::reset_cold();
    model::hand_over_fuses(40u);
    model::reg(page + 8u) = 0xFFFFFFFFu;
    CHECK(!model::run(60u) && logged("wrong length"));

    /* Both records: Linux has set the sensors up, and they are left alone (lvts_write() checks). */
    model::reset();
    model::hand_over_fuses(50u);
    model::hand_over(40u, 47000, 42000);
    CHECK(!model::run(120u) && model::duty() == 77u && logged("Linux's record is there") &&
          model::reg(page + 16u) == 0u);
    CHECK(!safety::from_bootloader() && safety::chip_class() == 0u);
    CHECK(!logged("I2C3 set up")); /* the buses, too */
}

/* malum_heat_reset: the chip's own reset, last net below the limits here. */
static void own_reset() {
    const auto has = [](const char *text) { return model::g_log.find(text) != std::string::npos; };
    constexpr uint64_t kUnit = 0x10007030u, kOther = 0x10007034u;
    const auto base = [](uint32_t i) {
        return (safety::kLvts[i].cpu ? safety::kLvtsCpuPhys : safety::kLvtsSocPhys) + safety::kLvts[i].offset;
    };
    const auto prepare = [&](bool cold, const char *args) {
        if (cold) {
            model::reset_cold(args);
            model::hand_over_fuses(40u);
        } else {
            model::reset(args);
            model::hand_over(40u, 47000, 42000);
            for (uint32_t i = 0u; i < safety::kControllers; ++i)
                model::reg(base(i) + 0x0Cu) = 0x1234u; /* Linux's own */
        }
        model::reg(kUnit) = 0x40001u;
        model::reg(kOther) = 0x2u;
    };
    const auto all_off = [&] {
        for (uint32_t i = 0u; i < safety::kControllers; ++i)
            for (const uint32_t offset : {0xC0u, 0xC4u, 0xC8u, 0xCCu})
                if (model::reg(base(i) + offset) != 0u) return false;
        return true;
    };
    for (const bool cold : {false, true}) {
        /* Not asked for, or a number that means nothing. */
        for (const char *args : {"", "malum_heat_reset=0", "malum_heat_reset=4"}) {
            prepare(cold, args);
            CHECK(!model::run(120u) && model::duty() == 77u && all_off() && safety::g.armed == 0u &&
                  model::g_log.find("heat reset:") == std::string::npos && model::reg(kUnit) == 0x40001u);
        }
        /* Armed, also if the unit did not listen before. The software's own limits come first. */
        for (const uint32_t unit : {0x40001u, 1u}) {
            prepare(cold, "malum_heat_reset=1");
            model::reg(kUnit) = unit;
            model::reg(kOther) = unit == 1u ? 0x40002u : 2u;
            CHECK(!model::run(200u) && model::duty() == 77u && logged("heat reset: armed controllers 0x17") &&
                  safety::g.armed == 0x17u && !has("IS NOT ARMED"));
            for (uint32_t i = 0u; i < safety::kControllers; ++i) {
                const bool is = (0x17u >> i & 1u) != 0u;
                CHECK(model::reg(base(i) + 0xC0u) == (is ? 0x20000u : 0u) &&
                      model::reg(base(i) + 0xCCu) == (is ? 10089u : 0u) &&
                      model::reg(base(i) + 0x0Cu) == (cold ? 0u : 0x1234u));
            }
            CHECK(model::reg(kUnit) == 0x40001u && model::reg(kOther) == 2u && !has("10089"));
            model::g_soc_mc = 111000;
            CHECK(model::run(5u) && logged("the chip is too hot") && model::g_heat_resets == 0u);
        }
        /* One loses its limit later. */
        prepare(cold, "malum_heat_reset=1");
        CHECK(!model::run(30u) && safety::g.armed == 0x17u);
        model::g_every = [&] {
            if (model::g_now_us > 65000000u) model::reg(base(2u) + 0xCCu) = 0u;
        };
        CHECK(!model::run(200u) && logged("controller 2 IS NOT ARMED ANY MORE") && safety::g.armed == 0x13u &&
              model::reg(base(2u) + 0xC0u) == 0u && model::duty() == 77u);
        /* The sensors don't agree with the board's. */
        prepare(cold, "malum_heat_reset=1");
        model::g_soc_mc = 25000;
        CHECK(!model::run(60u) && logged("calibration not used") && all_off() && safety::g.armed == 0u);
        /* One controller can't be disarmed: none is armed, and its sensors don't count. */
        prepare(cold, "malum_heat_reset=1");
        model::reg(base(6u) + 0xE4u) = 1u;
        model::reg(base(6u)) = 0x207u;
        model::reg(base(6u) + 0xC4u) = 5u;
        model::g_lvts[base(6u)].stays = 0xC4u;
        CHECK(!model::run(60u) && logged("controller 6 CAN'T BE DISARMED") &&
              logged("NOT ARMED, not every controller") && safety::g.armed == 0u && model::reg(kUnit) == 1u &&
              (safety::g.sensors_on >> 14) == 0u);
        /* Rehearsals change nothing that lasts. */
        for (const char *args : {"malum_heat_reset=2", "malum_heat_reset=3"}) {
            prepare(cold, args);
            const bool every = args[17] == '3';
            CHECK(!model::run(120u) && model::duty() == 77u && all_off() && safety::g.armed == 0u &&
                  logged("controller 0 rehearsed: good") && model::g_heat_resets == 0u);
            CHECK(has("controller 6 rehearsed: good") == every && !has("FAILED") &&
                  model::reg(kUnit) == 0x40001u && model::reg(kOther) == 2u);
            /* With the firmware's interrupt on, not at all. */
            prepare(cold, args);
            model::reg(kOther) = 0x40002u;
            CHECK(!model::run(60u) && logged("NOT REHEARSED") && !has("rehearsed:") && all_off() &&
                  model::reg(kUnit) == 0x40001u && model::reg(kOther) == 0x40002u);
        }
    }
    /* A limit that doesn't stay, and then can't be put back: the end of it, and its sensors don't count. */
    prepare(false, "malum_heat_reset=1");
    model::g_limit_sticks = base(1u);
    CHECK(!model::run(60u) && logged("controller 1 armed at 117 C: FAILED") &&
          logged("controller 1 could not be put back") &&
          logged("controller 0 IS NOT ARMED ANY MORE") && /* the unit is deaf now */
          safety::g.armed == 0u && safety::g.left_alone == 2u && model::duty() == 255u &&
          model::g_heat_resets == 0u);
}

static void faults() {
    using Fault = std::function<void()>;
    struct Case {
        const char *log;
        uint32_t within_s;
        Fault fault;
    };
    const Case cases[] = {
        {"the chip is too hot", 3u, [] { model::g_soc_mc = 106000; }},
        {"no temperature sensor works", 125u, [] { model::g_lvts_dead = model::g_adc_dead = true; }},
        {"no temperature sensor works", 145u, [] { model::g_lvts_frozen = model::g_adc_dead = true; }},
        {"the board is too hot", 5u, [] { model::g_board_raw = 540; }},
        {"the battery is low", 15u, [] { model::g_mv = 3400; }},
        {"the battery is nearly flat", 5u, [] { model::g_mv = 3200; }},
        {"the battery voltage cannot be read", 340u, [] { model::g_pmic_dead = true; }},
        {"the battery is charged too far", 25u,
         [] {
             model::g_mv = 4380;
             model::g_current = 200;
             model::g_chip[model::kCharger2 | 1u] = 0x9Bu;
             model::g_stuck_charger = true;
         }},
    };
    for (const Case &c : cases)
        for (const bool hangs : {false, true}) {
            model::reset();
            model::hand_over(40u, 47000, 42000);
            CHECK(!model::run(60u));
            CHECK(model::duty() < 255u);
            c.fault();
            model::g_reboot_hangs = hangs;
            const uint64_t start = model::g_now_us;
            CHECK(model::run(c.within_s + (hangs ? 62u : 0u)));
            CHECK(logged(c.log) && logged("microSD idle, UFS idle, USB stopped"));
            CHECK(logged(hangs ? "USB stopped, GPU NOT STOPPED, amplifiers off"
                               : "USB stopped, GPU stopped, amplifiers off"));
            CHECK(model::g_stopping == "card ufs audio ");
            CHECK(model::duty() == 255u && model::g_halts == 1u && model::g_reboots == (hangs ? 0u : 1u));
            if (hangs) CHECK(logged("cutting the power") && model::g_now_us - start > 14000000u);
        }
    /* One kind of sensor alone does not stop anything, but the fan is at full speed. */
    for (const int which : {0, 1, 2}) {
        model::reset();
        model::hand_over(40u, 47000, 42000);
        model::run(60u);
        (which == 0 ? model::g_lvts_dead : which == 1 ? model::g_adc_dead : model::g_lvts_frozen) = true;
        CHECK(!model::run(1800u) && model::duty() == 255u);
    }
    /* A single dead sensor of the CPU counts, one of the camera does not. */
    model::reset();
    model::hand_over(40u, 47000, 42000);
    model::reg(safety::kLvtsSocPhys + 0x200u) = 0x201u;
    CHECK(!model::run(120u) && model::duty() == 77u);
    model::reg(safety::kLvtsCpuPhys + 0x200u) = 0x207u;
    CHECK(!model::run(20u) && model::duty() == 255u);
    /* What cannot be stopped is said, and does not keep the power on. */
    model::reset();
    model::g_idle_storage = false;
    model::g_mv = 3200;
    CHECK(model::run(20u) && logged("microSD NOT IDLE, UFS NOT IDLE"));
}

/* The deadline passes while the orderly stop is still stopping the devices. */
/* A driver that has raised the clocks. */
static uint32_t g_taken_back, g_checks;
static bool g_clocks_good, g_fast_rows, g_given_up;
static constexpr safety::ClockDriver kClocks = {[](uint64_t) noexcept {
                                                    ++g_checks;
                                                    return g_clocks_good;
                                                },
                                                []() noexcept {
                                                    CHECK(model::g_halts == 0u);
                                                    ++g_taken_back;
                                                },
                                                []() noexcept { return g_fast_rows; },
                                                []() noexcept { return g_given_up; }};
static void clocks() {
    const auto begin = [](const char *args = "") {
        model::reset(args);
        model::hand_over(40u, 47000, 41000);
        g_taken_back = g_checks = 0u;
        g_clocks_good = true;
        safety::set_clock_driver(&kClocks);
        CHECK(!model::run(15u) && model::duty() == 77u && !safety::last_reading().fast && g_taken_back == 0u);
    };
    uint32_t oldest = 0u;
    const auto watch_age = [&oldest] {
        const safety::Reading r = safety::last_reading();
        if (r.fast && r.now_ms - r.at_ms > oldest) oldest = r.now_ms - r.at_ms;
    };
    begin("malum_fan_busy=100");
    safety::clocks_up(true);
    CHECK(!model::run(1u) && safety::last_reading().fast && safety::last_reading().duty == 255u &&
          model::duty() == 255u);
    model::g_every = watch_age;
    const uint32_t checks = g_checks, writes = model::g_pmic_writes;
    CHECK(!model::run(20u));
    CHECK(g_checks - checks > 170u && g_checks - checks < 205u);
    CHECK(model::g_pmic_writes - writes <= 24u * 8u); /* the battery once a second */
    CHECK(oldest > 90u && oldest < 150u);
    safety::Reading r = safety::last_reading();
    CHECK(r.protects && r.soc_ok && r.board_ok && r.battery_ok && r.exact && r.mv > 3800 && r.ma < 0 &&
          r.board_mc > 38000);
    CHECK(r.min_mc > 44000 && r.min_mc <= r.soc_mc);
    /* Somebody else holds the power chip: the readings do not get old. */
    oldest = 0u;
    mt6893_pmic::g_taken = 1u;
    CHECK(!model::run(20u) && oldest < 300u && safety::last_reading().soc_ok &&
          !safety::last_reading().battery_ok);
    mt6893_pmic::g_taken = 0u;
    /* Sensors that always say the same are not believed for long. */
    begin("malum_fan_busy=100");
    safety::clocks_up(true);
    static uint64_t from, lost;
    from = lost = 0u;
    model::g_every = [] {
        if (from == 0u) from = model::g_now_us + 3000000u;
        if (model::g_now_us < from) return;
        model::g_lvts_frozen = true;
        if (lost == 0u && !safety::last_reading().soc_ok) lost = model::g_now_us - from;
    };
    CHECK(!model::run(10u) && lost > 1500000u && lost < 2500000u);
    model::g_lvts_frozen = false;
    model::g_every = nullptr;
    /* The driver takes the clocks back: slow again, and the fan comes down slowly. */
    CHECK(!model::run(5u) && safety::last_reading().fast);
    g_clocks_good = false;
    CHECK(!model::run(3u) && !safety::last_reading().fast && model::duty() > 200u);
    CHECK(!model::run(60u) && model::duty() == 77u && g_taken_back == 0u);

    /* Without the boot-arg: the measured speed at 50 C, the whole fan from 53 C. */
    begin();
    CHECK(logged("178/255 at full load"));
    model::g_board_raw = 1225;
    safety::clocks_up(true);
    CHECK(!model::run(90u) && model::duty() == 178u);
    model::g_board_raw = 1090;
    CHECK(!model::run(2u) && safety::last_reading().board_mc > 53000 && model::duty() == 255u);

    /* The quieter fan, and a program that sets it. */
    begin("malum_fan_busy=50");
    model::g_board_raw = 1700; /* below 40 C */
    CHECK(logged("127/255 at full load"));
    safety::clocks_up(true);
    CHECK(!model::run(60u) && safety::last_reading().fast && model::duty() == 77u);
    CHECK(!safety::test_fan(29u) && !safety::test_fan(101u) && !model::run(1u) && model::duty() == 77u);
    CHECK(safety::test_fan(65u) && !model::run(1u) && model::duty() == 165u &&
          safety::last_reading().duty == 165u && safety::last_reading().fast);
    CHECK(!model::run(8u) && model::duty() == 165u && safety::test_fan(65u) && !model::run(8u) &&
          model::duty() == 165u);
    CHECK(!model::run(3u) && model::duty() == 255u &&
          logged("fan test: no answer any more")); /* it has died */
    CHECK(!model::run(60u) && model::duty() == 255u);
    CHECK(safety::test_fan(0u) && !model::run(90u) && model::duty() == 77u);
    /* A panic: the whole fan at once, and the watching thread, on a core that still runs, does not slow it down. */
    safety::panicked();
    CHECK(model::duty() == 255u);
    CHECK(!model::run(60u) && model::duty() == 255u);
    /* It comes between that thread's look and its write. */
    begin("malum_fan_busy=50");
    model::g_board_raw = 1700;
    __atomic_store_n(&safety::g.panicking, 1u, __ATOMIC_RELEASE);
    safety::after_panic(1u);
    CHECK(model::duty() == 255u);
    /* The same with the driver's own write, in each of its two ways. The thread then goes on with its low speed. */
    for (const bool stopped : {false, true}) {
        begin("malum_fan_busy=50");
        if (stopped) model::reg(model::kInfra + 0x90u) |= FAN_GATE_BITS;
        model::g_gate_read = [] { safety::panicked(); }; /* right after its look at the mark */
        safety::set_fan(100u);
        CHECK(!model::g_gate_read && model::duty() == 255u);
        /* And once the mark is there, no lower speed is written at all, not even for a moment. */
        model::g_least = 255u;
        safety::set_fan(100u);
        model::reg(model::kInfra + 0x90u) |= FAN_GATE_BITS;
        safety::set_fan(100u);
        CHECK(model::duty() == 255u && model::g_least == 255u);
    }
    /* With the PWM's clock stopped its registers are not touched: the model checks that. */
    begin("malum_fan_busy=50");
    model::reg(model::kInfra + 0x90u) |= FAN_GATE_BITS;
    safety::panicked();
    /* The clocks' driver has given up, and the cores are still fast. */
    begin("malum_fan_busy=50");
    model::g_board_raw = 1700; /* below 40 C */
    safety::clocks_up(true);
    CHECK(!model::run(60u) && model::duty() == 77u);
    g_fast_rows = true;
    CHECK(!model::run(5u) && model::duty() == 77u);
    g_given_up = true;
    CHECK(!model::run(1u) && model::duty() == 255u);
    g_fast_rows = g_given_up = false;
    for (const char *args : {"malum_fan_busy=50 malum_fan_max=40", "malum_fan_max=40"}) {
        begin(args); /* its own limit, as before */
        safety::clocks_up(true);
        CHECK(!model::run(1u) && model::duty() == 102u);
        for (const int32_t raw : {1700, 1225, 1090}) { /* below 40 C, 50 C, above 53 C */
            model::g_board_raw = raw;
            CHECK(!model::run(60u) && model::duty() == 102u);
        }
        safety::panicked();
        CHECK(model::duty() == 102u && model::g_peak == 102u);
    }
    begin("malum_fan_busy=50");
    model::g_board_raw = 1700; /* below 40 C */
    safety::clocks_up(true);
    CHECK(safety::test_fan(65u) && !model::run(300u) &&
          model::duty() == 255u); /* dead for good: not for ever */
    CHECK(!model::run(420u) && logged("back to the rules"));
    begin("malum_fan_busy=3");
    CHECK(logged("77/255 at full load"));

    /* The limit: off within half a second, and the clocks are down before the stop begins. */
    begin();
    safety::clocks_up(true);
    CHECK(!model::run(2u));
    model::g_soc_mc = 106000;
    const uint64_t hot = model::g_now_us;
    CHECK(model::run(5u) && logged("the chip is too hot") && model::g_now_us - hot < 1200000u &&
          g_taken_back >= 2u);
    /* The board and the battery count each reading once. */
    begin();
    safety::clocks_up(true);
    CHECK(!model::run(2u));
    model::g_board_raw = 540;
    CHECK(!model::run(1u) && model::run(4u) && logged("the board is too hot"));
    begin();
    safety::clocks_up(true);
    model::g_mv = 3400;
    CHECK(!model::run(4u) && model::run(12u) && logged("the battery is low"));
    /* Somebody cuts the fan's power again and again: it is repaired each time. */
    begin();
    safety::clocks_up(true);
    model::g_every = [] { model::reg(model::kGpio + 0x100u) &= ~(1u << 18); };
    model::run(2u);
    CHECK(safety::last_reading().fast);

    /* The simulated chips, 20 s after the start. */
    begin("malum_safety_sim=7");
    static int32_t top, end;
    top = end = 0;
    from = model::g_now_us;
    model::g_every = [] {
        const uint64_t t = (model::g_now_us - from) / 1000u;
        safety::clocks_up(t > 25000u && t < 28000u);
        const int32_t mc = safety::last_reading().soc_mc;
        if (t < 25000u) CHECK(mc < 45500);
        top = mc > top ? mc : top;
        end = mc;
    };
    CHECK(!model::run(40u) && top == 100000 && end == 45000 && model::g_halts == 0u);
    begin("malum_safety_sim=8");
    CHECK(!model::run(19u) && safety::last_reading().soc_ok);
    CHECK(!model::run(23u) && !safety::last_reading().soc_ok);
}

/* No orderly stop: the devices are not even asked. */
static bool was_cut(const char *why) {
    return logged(why) && model::g_halts == 1u && model::g_log.find("microSD") == std::string::npos &&
           g_taken_back >= 1u;
}
static void cuts() {
    static uint64_t from;
    static uint32_t looks;
    const auto begin = [](const char *args = "", bool fast_rows = false, bool hangs = true) {
        model::reset(args);
        model::hand_over(40u, 47000, 41000);
        model::g_reboot_hangs = hangs; /* the orderly stop gets nowhere: what follows is the cut's */
        g_taken_back = g_checks = looks = 0u;
        g_clocks_good = true;
        g_fast_rows = fast_rows;
        safety::set_clock_driver(&kClocks);
        safety::clocks_up(fast_rows);
        from = model::g_now_us;
    };
    const auto since = [] { return (model::g_now_us - from) / 1000u; };
    /* The firmware does not obey: 45 C and 50 C more each second. 112 C is there after 1.34 s. */
    begin("", true);
    model::g_every = [] {
        const uint64_t t = (model::g_now_us - from) / 1000u;
        model::g_soc_mc = t < 5000u ? 45000 : 45000 + static_cast<int32_t>(t - 5000u) * 50;
        if (model::g_soc_mc > 140000) model::g_soc_mc = 140000;
    };
    malum::mt6893_port_power::g_quiet_stops = 0u;
    CHECK(model::run(20u) && was_cut("CUTTING THE POWER NOW: the chip is too hot"));
    CHECK(malum::mt6893_port_power::g_quiet_stops == 1u); /* the port's 5 V */
    CHECK(since() > 6340u && since() < 6700u);
    /* The same, unseen by any driver of the clocks. */
    begin();
    model::g_every = [] {
        const uint64_t t = (model::g_now_us - from) / 1000u;
        model::g_soc_mc = t < 5000u ? 45000 : 45000 + static_cast<int32_t>(t - 5000u) * 50;
        if (model::g_soc_mc > 140000) model::g_soc_mc = 140000;
    };
    CHECK(model::run(20u) && was_cut("CUTTING THE POWER NOW") && since() < 7700u);
    /* It jumps and stays there. */
    begin();
    CHECK(!model::run(5u));
    model::g_soc_mc = 125000;
    from = model::g_now_us;
    CHECK(model::run(5u) && was_cut("CUTTING THE POWER NOW") && since() < 1500u);
    /* The second look comes soon even if somebody else holds the power chip. */
    begin();
    CHECK(!model::run(5u));
    model::g_soc_mc = 125000;
    mt6893_pmic::g_taken = 1u;
    static uint64_t first;
    first = 0u;
    model::g_every = [] {
        if (first == 0u && safety::g.last.soc_mc > 120000) first = model::g_now_us;
    };
    CHECK(model::run(5u) && was_cut("CUTTING THE POWER NOW") && first != 0u &&
          model::g_now_us - first < 300000u);
    /* One wrong reading now and then, also with the clocks up: nothing happens. */
    for (const bool fast : {false, true}) {
        begin("", false, false);
        safety::clocks_up(fast);
        model::g_every = [] { model::g_soc_mc = ++looks % 3u == 0u ? 140000 : 45000; };
        CHECK(!model::run(120u) && looks > 100u && model::g_halts == 0u);
    }
    /* Two at the limit and less than 112 C: an orderly stop, and the power stays on for its 15 s. */
    begin();
    CHECK(!model::run(5u));
    model::g_soc_mc = 110000;
    from = model::g_now_us;
    CHECK(model::run(30u) && since() > 14900u && logged("microSD") &&
          model::g_log.find("CUTTING THE POWER NOW") == std::string::npos);
    /* 106 C, then silence. */
    begin();
    CHECK(!model::run(5u));
    model::g_soc_mc = 106000;
    from = model::g_now_us;
    model::g_every = [] { model::g_lvts_dead = model::g_now_us - from > 1500000u; };
    CHECK(model::run(30u) && was_cut("CUTTING THE POWER NOW: the chip is too hot") && since() > 2400u &&
          since() < 3500u);
    /* Silence while nothing slows the cores down; the same with the cores at the start rows is no reason for a stop. */
    for (const bool fast_rows : {true, false}) {
        begin("", fast_rows);
        from = model::g_now_us + 5000000u;
        model::g_every = [] { model::g_lvts_dead = model::g_now_us > from; };
        CHECK(model::run(30u) == fast_rows);
        if (fast_rows) CHECK(was_cut("CUTTING THE POWER NOW") && since() > 900u && since() < 2500u);
        if (!fast_rows) CHECK(model::g_halts == 0u);
    }
    /* A test image that never powers off does not do it here either. */
    begin("malum_safety=2");
    model::g_soc_mc = 125000;
    CHECK(!model::run(60u) && logged("WOULD POWER OFF") && model::g_halts == 0u);
    /* The simulations. */
    begin("malum_safety_sim=9");
    CHECK(model::run(60u) && was_cut("CUTTING THE POWER NOW") && since() > 20000u && since() < 22700u);
    begin("malum_safety_sim=12"); /* the same, and nothing but the cut can end it that soon */
    CHECK(model::run(60u) && was_cut("CUTTING THE POWER NOW") && since() > 20000u && since() < 22700u);
    begin("malum_safety_sim=12 malum_safety_sim_s=150", false,
          false); /* the orderly stop is not even tried */
    CHECK(model::run(200u) && was_cut("CUTTING THE POWER NOW") && since() > 150000u && since() < 152700u);
    begin("malum_safety_sim=9 malum_safety_sim_s=5000");
    CHECK(model::run(950u) && since() > 900000u && since() < 902700u); /* not later than that */
    begin("malum_safety_sim=10");
    CHECK(!model::run(60u) && model::g_halts == 0u);
    begin("malum_safety_sim=11");
    CHECK(model::run(60u) && was_cut("CUTTING THE POWER NOW") && since() > 22000u && since() < 24000u);
    begin("malum_safety_sim=1", false, false);
    CHECK(model::run(80u) && logged("microSD idle") &&
          model::g_log.find("CUTTING THE POWER NOW") == std::string::npos);
}

/* A line with the temperatures every 10 s for a test, and with the GPU's, also when only those sensors are lost. */
static void log_lines() {
    const auto count = [] {
        uint32_t n = 0u;
        for (size_t at = 0; (at = model::g_log.find(" s: chip ", at)) != std::string::npos; ++at)
            ++n;
        return n;
    };
    for (const bool often : {false, true}) {
        model::reset(often ? "malum_safety_log=10" : "");
        model::hand_over(40u, 47000, 41000);
        CHECK(!model::run(300u));
        CHECK(often ? count() >= 28u && count() <= 33u : count() >= 9u && count() <= 14u);
        CHECK(logged("(sensors 0x1ffff), GPU 4"));
    }
    model::reset();
    model::hand_over(40u, 47000, 41000);
    model::reg(safety::kLvtsSocPhys + 0x100u) = 0u;
    CHECK(!model::run(5u) && logged("(sensors 0x1f3ff), GPU -1 -1,"));
}

static void two_stops() {
    const auto wait_s =
        [](uint32_t step_s,
           uint32_t steps) { /* steps of so long, then done; no more steps: hangs */
                             model::reset();
                             const uint64_t start = model::g_now_us;
                             mt6893_shutdown::g_stopping = true;
                             mt6893_shutdown::g_step_us =
                                 start - 3000000u; /* the first one has been running for a while */
                             model::g_nap = [=] {
                                 const uint64_t n = (model::g_now_us - start) / 1000000u / step_s;
                                 if (n > steps)
                                     mt6893_shutdown::g_stopped = true;
                                 else if (n != 0u && model::g_now_us - start < (n * step_s + 1u) * 1000000u)
                                     mt6893_shutdown::g_step_us = start + n * step_s * 1000000u;
                             };
                             mt6893_shutdown::stop_devices();
                             return static_cast<uint32_t>((model::g_now_us - start) / 1000000u);
        };
    CHECK(wait_s(4u, 2u) == 12u && mt6893_shutdown::g_stopped); /* longer than any single step may take */
    CHECK(wait_s(1u, 3u) == 4u && mt6893_shutdown::g_stopped);
    CHECK(wait_s(60u, 1u) == 8u && !mt6893_shutdown::g_stopped && logged("stopping the devices hangs"));
    CHECK(wait_s(4u, 100u) == 20u && !mt6893_shutdown::g_stopped);
}

/* Only an orderly end with idle storage says so in the log's page. */
static void good_end() {
    const auto marked = [](bool idle, bool emergency, uint64_t magic) {
        model::reset();
        model::set_log64(RL_MAGIC, magic);
        model::set_log64(RL_END, 0u);
        model::g_idle_storage = idle;
        mt6893_shutdown::g_asked = emergency;
        mt6893_shutdown::stop_devices();
        return model::log64(RL_END);
    };
    constexpr uint64_t magic = 0x474F4C3339383654ULL;
    CHECK(marked(true, false, magic) == RL_END_GOOD);
    CHECK(marked(false, false, magic) == 0u);
    CHECK(marked(true, true, magic) == 0u);
    CHECK(marked(true, false, 0u) == 0u);
}

static void amplifiers() {
    model::reset();
    model::g_stuck_amplifier = true;
    model::run(1u);
    CHECK(logged("AMPLIFIER 0x5a NOT CONFIRMED OFF (0x7)") && logged("trying again later"));
    model::g_stuck_amplifier = false;
    model::run(60u);
    CHECK(model::g_chip[7u << 16 | 0x5Au << 8 | 1u] == 0u && safety::g.amplifiers_done);
    model::reset();
    model::g_no_ack = true;
    CHECK(!model::run(60u) && !safety::g.amplifiers_done && logged("second charger: no answer"));
    /* A bus that Linux never set up is left alone. */
    model::reset();
    model::reg(0x11D03020u) = 0u;
    CHECK(!model::run(30u) && logged("I2C7 is not usable") && model::g_i2c_writes == 0u);
    /* And one that somebody else keeps: no waiting for ever. */
    model::reset();
    mt6893_i2c::g_state.bus[2].taken = 1u;
    CHECK(!model::run(30u) && logged("I2C7 stayed busy"));
}

namespace malum::mt6893_guide {
void banner(const char *) noexcept {}
} // namespace malum::mt6893_guide
#include "mt6893_safety_audio.hpp"

static void arguments() {
    model::reset("malum_safety=0");
    CHECK(!model::run(10u) && model::g_thread == nullptr && model::duty() == 255u);
    CHECK(model::g_chip[7u << 16 | 0x58u << 8 | 1u] == 0u && logged("NO PROTECTION"));
    model::reset("malum_safety=2");
    model::g_soc_mc = 120000;
    CHECK(!model::run(300u) && model::g_halts == 0u && logged("WOULD POWER OFF: the chip is too hot"));
    CHECK(model::duty() == 255u);
    model::reset("malum_safety_c=80 malum_safety_mv=3600");
    model::hand_over(40u, 47000, 42000);
    model::run(30u);
    model::g_soc_mc = 81000;
    CHECK(model::run(5u));
    /* The faults that can be tried on the device. */
    const char *const said[] = {"the chip is too hot", "the battery is low", "no temperature sensor works",
                                "the battery voltage cannot be read", "cutting the power"};
    for (uint32_t sim = 1u; sim <= 5u; ++sim)
        for (const char *node : {"/arm-io/mt6893-safety", "/arm-io/mt6893-safety-sim"}) {
            model::reset("malum_safety_sim=" + std::to_string(sim));
            model::hand_over(40u, 47000, 42000);
            g_node = node;
            CHECK(model::run(400u) && logged(said[sim - 1u]));
        }
    model::reset("malum_safety_sim=6");
    model::run(100u);
    CHECK(logged("the thread stops") && model::log64(RL_LAST) <= model::g_now_us + 61000000u);
    /* A machine without the node: not one register is touched. */
    model::reset();
    model::g_regs.clear();
    g_node = "";
    CHECK(!model::run(10u) && model::g_regs.empty() && model::g_log.empty() &&
          safety::amplifiers_off(1u, false));
    /* The run limit still counts, and a run without watchdog restarts gets none. */
    model::reset();
    model::set_log64(RL_LAST, model::g_now_us + 10000000u);
    const uint64_t limit = model::log64(RL_LAST);
    model::run(30u);
    CHECK(model::log64(RL_LAST) == limit);
    model::reset();
    model::set_log64(RL_WDT_PA, 0u);
    model::set_log64(RL_LAST, 0u);
    model::run(30u);
    CHECK(model::log64(RL_LAST) == 0u);
}

/* The supply of the GPU's memories (mt6893_gpu_power.hpp): only on top of the value that the driver checked. */
void gpu_supply() {
    model::reset();
    model::g_pmic[0x1B48u] = 0x0A18u;
    model::g_pmic[0x1F08u] = 0x0A00u;
    const uint32_t before = model::g_pmic_writes;
    {
        malum::mt6893_pmic::Session pmic;
        CHECK(!pmic.update_from(0x0A28u, 0x1B48u, 0x7Fu, 0x28u)); /* reads as something else */
        CHECK(!pmic.update_from(0x0A18u, 0x1B48u, 0x7Fu, 0x30u) && !pmic.update(0x1B48u, 0x7Fu, 0u));
        CHECK(!pmic.update_from(0x0A00u, 0x1F08u, 1u, 0u) && !pmic.update_from(0x0A00u, 0x1F08u, 3u, 1u));
        CHECK(model::g_pmic_writes == before);
        CHECK(malum::mt6893_pmic::Session(3u).ready() == false); /* one at a time */
        CHECK(pmic.update_from(0x0A18u, 0x1B48u, 0x7Fu, 0x28u) && pmic.update_from(0x0A00u, 0x1F08u, 1u, 1u));
    }
    CHECK(model::g_pmic[0x1B48u] == 0x0A28u && model::g_pmic[0x1F08u] == 0x0A01u);
}

/* The radios' supplies (mt6893_radio_power.hpp): whole words only to the registers that set and clear bits. */
void radio_supplies() {
    model::reset();
    model::g_pmic[0x1BEAu] = 0x8000u;
    model::g_pmic[0x1F98u] = 0x0F05u;
    const uint32_t before = model::g_pmic_writes;
    malum::mt6893_pmic::Session pmic;
    CHECK(!pmic.update(0x1BEAu, 0x60u, 0x60u) && !pmic.update(0x1BECu, 0x00FFu, 0x60u) &&
          !pmic.update(0x18B4u, 0x7Fu, 0x35u));
    CHECK(!pmic.update_from(0x0D05u, 0x1F98u, 0x0F00u, 0x0D00u) && model::g_pmic_writes == before);
    CHECK(pmic.update(0x1BEAu, 0xFFFFu, 0x60u) &&
          model::g_pmic[0x1BEAu] == 0x60u); /* the word that was sent */
    CHECK(pmic.update_from(0x0F05u, 0x1F98u, 0x0F00u, 0x0D00u) && model::g_pmic[0x1F98u] == 0x0D05u);
}

int main() {
    healthy();
    quiet_start();
    calibration();
    without_linux();
    own_reset();
    faults();
    clocks();
    cuts();
    log_lines();
    two_stops();
    good_end();
    amplifiers();
    audio_lock();
    audio_driver();
    audio_test();
    arguments();
    gpu_supply();
    radio_supplies();
    if (g_failures == 0) std::puts("mt6893 safety driver: ok");
    return g_failures != 0;
}
