/* Host test of the MT6893 safety driver. The real mt6893_safety.cpp, mt6893_shutdown.cpp, mt6893_pmic.cpp and mt6893_i2c.cpp
 * run against a model of the clock gates, pins, PWM, both kinds of temperature sensor, the power chip behind its wrapper,
 * and I2C3 and I2C7 with the second charger and the amplifiers. The model is built from the same register facts as the
 * driver, so it checks the driver's logic, order and error handling, not those facts. */
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <string>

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
#define cpu_cache_clean_inv(va, len) ((void)(va), (void)(len))
#include "../malum-kext/mt6893_i2c.cpp"
#include "../malum-kext/mt6893_pmic.cpp"
#include "../malum-kext/mt6893_safety.cpp"
#include "../malum-kext/mt6893_shutdown.cpp"

#include "../malum-kext/mt6893_audio_hw.cpp"

using namespace malum;
namespace safety = malum::mt6893_safety;

namespace model {
constexpr uint64_t kInfra = 0x10001000u, kGpio = 0x10005000u, kPwm = 0x11006000u, kWrap = 0x10026000u;
constexpr uint64_t kAfe = 0x11210000u;
constexpr uint64_t kRam = 0x1C0000000ULL;
alignas(16384) uint8_t g_ram[0x10000];
size_t g_ram_used;
std::map<uint64_t, uint32_t> g_regs;
std::map<uint32_t, uint16_t> g_pmic;
std::map<uint32_t, uint8_t> g_chip; /* bus << 16 | address << 8 | register */
uint64_t g_now_us, g_end_us;
std::string g_log, g_args, g_node;
std::function<void()> g_every; /* before each look */
std::function<void()> g_nap;   /* while one thread waits for the other in stop_devices() */
int32_t g_soc_mc, g_board_raw, g_mv;
int16_t g_current;
uint32_t g_peak; /* fastest that the fan ran */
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

uint32_t &reg(uint64_t pa) {
    return g_regs[pa];
}
bool stopped(uint32_t status, uint32_t bits) {
    return (reg(kInfra + status) & bits) != 0u;
}

void i2c_start(uint32_t bus, uint64_t i2c, uint64_t dma) {
    CHECK(!stopped(bus == 7u ? 0xC8u : 0x90u, bus == 7u ? 1u << 22 : 1u << 14) && !stopped(0xD8u, 1u << 31));
    if (bus == 3u) CHECK((reg(0x11CB2E00u) & 1u) == 0u);
    CHECK(reg(i2c + 0x20u) == 0x1234u && reg(i2c + 0x2Cu) == 0x77u);
    const uint32_t address = reg(i2c + 0x04u) >> 1, tx_len = reg(dma + 0x24u);
    CHECK(address == (bus == 7u ? address & 0x5Au : 0x1Au));
    const uint8_t *tx = g_ram + (reg(dma + 0x1Cu) - static_cast<uint32_t>(kRam));
    const uint32_t key = bus << 16 | address << 8 | tx[0];
    reg(dma + 0x08u) = 0u;
    if (g_no_ack) {
        reg(i2c + 0x0Cu) |= 2u;
        return;
    }
    if (reg(i2c + 0x10u) & 0x10u) {
        CHECK(tx_len == 1u && reg(dma + 0x28u) == 1u);
        g_ram[reg(dma + 0x20u) - static_cast<uint32_t>(kRam)] = g_audio && tx[0] == 0u ? 0x76u : g_chip[key];
    } else {
        ++g_i2c_writes;
        CHECK(bus == 7u && tx_len == 2u && ((tx[0] == 1u && tx[1] == 0u) || g_audio));
        if (!(g_stuck_amplifier && address == 0x5Au)) g_chip[key] = tx[1];
    }
    reg(i2c + 0x0Cu) |= 1u;
}

uint32_t read(uint64_t pa) {
    if (pa >= kPwm && pa < kPwm + 0x1000u) CHECK(!stopped(FAN_GATE_STATUS, FAN_GATE_BITS));
    for (const uint64_t base : {safety::kLvtsCpuPhys, safety::kLvtsSocPhys}) {
        if (pa < base || pa >= base + 0x400u) continue;
        CHECK(!stopped(0x90u, 1u << 10));
        const uint32_t off = static_cast<uint32_t>(pa - base) & 0xFFu;
        if (off < 0x90u || off >= 0xA0u) return reg(pa);
        if (g_lvts_dead) return 0u;
        if (!g_lvts_frozen) ++g_noise;
        /* the reading for this temperature, which is what the hardware would give */
        const int64_t raw =
            static_cast<int64_t>(static_cast<int32_t>(g_golden) * 500 + 252500 - g_soc_mc) * 16384 / 252500;
        return static_cast<uint32_t>(raw + g_noise % 3u) | 1u << 16;
    }
    if (pa == safety::kAuxadcPhys + 0x14u) {
        CHECK(!stopped(0x94u, 1u << 10) && (reg(safety::kAuxadcPhys + 0x94u) & 1u << 14));
        const bool asked = (reg(safety::kAuxadcPhys + 4u) & 1u) != 0u;
        return asked && !g_adc_dead ? static_cast<uint32_t>(g_board_raw) | 1u << 12 : 0u;
    }
    if (pa == kAfe + 0x384u) { /* where VUL12 writes */
        const bool runs = (reg(kAfe + 0x10u) & 0x80000001u) == 0x80000001u && (reg(kAfe) & 0x01000004u) == 0u;
        const uint32_t start = reg(kAfe + 0x37Cu), size = reg(kAfe + 0x38Cu) + 1u - start;
        return runs ? start + static_cast<uint32_t>(g_now_us * 48u / 125u / 64u * 64u % size) : 0u;
    }
    if (pa == 0x10000330u) { /* the link's phases */
        const uint32_t phase = g_pmic[0x23E4u] & 0x7Fu;
        return (reg(0x1000032Cu) & 1u) != 0u ? 0x30000033u + (phase >= 2u ? 0x11u : 0u) : 0u;
    }
    if (pa == kAfe + 0x5Cu) { /* where DL1 reads */
        const uint32_t start = reg(kAfe + 0x54u), size = reg(kAfe + 0x64u) + 1u - start;
        const bool runs = (reg(kAfe + 0x10u) & 0x11u) == 0x11u && (reg(kAfe) & 0x06000004u) == 0u;
        return runs ? start + static_cast<uint32_t>(g_now_us * 48u / 1000u * 8u % size) : 0u;
    }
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
        return;
    }
    g_pmic[0x0D8Au] = static_cast<uint16_t>(g_current);
    reg(kWrap + 0xC94u) = g_pmic[r];
    g_wait_value = 6u;
}

void write(uint64_t pa, uint32_t v) {
    if (pa >= kPwm && pa < kPwm + 0x1000u) CHECK(!stopped(FAN_GATE_STATUS, FAN_GATE_BITS));
    CHECK(!(pa >= safety::kLvtsCpuPhys && pa < safety::kLvtsCpuPhys + 0x1000u)); /* only ever read */
    CHECK(!(pa >= safety::kLvtsSocPhys && pa < safety::kLvtsSocPhys + 0x1000u));
    const std::pair<uint32_t, uint32_t> gates[] = {
        {0x84u, 0x90u}, {0x8Cu, 0x94u}, {0xA8u, 0xACu}, {0xC4u, 0xC8u}, {0xD4u, 0xD8u}};
    for (const auto &[run, status] : gates)
        if (pa == kInfra + run) reg(kInfra + status) &= ~v;
    if (pa == 0x11CB2E04u) reg(0x11CB2E00u) &= ~v;
    if (pa == kWrap + 0xCA4u) g_wait_value = 0u;
    if (pa == 0x11CB000Cu || pa == 0x11D0300Cu) {
        reg(pa) &= ~v;
        return;
    }
    if (pa >= 0x0C000180u && pa < 0x0C000200u) { /* interrupt disable registers */
        reg(pa) &= ~v;
        return;
    }
    reg(pa) = v;
    if ((pa >= kPwm && pa < kPwm + 0x1000u) || pa - kGpio < 0x1000u)
        g_peak = duty() > g_peak ? duty() : g_peak;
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
    g_chip[3u << 16 | 0x1Au << 8 | 1u] = 0x8Bu;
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
    safety::g = {};
    mt6893_i2c::g_state = {};
    mt6893_pmic::g_wrap = mt6893_pmic::g_infra = {};
    mt6893_pmic::g_taken = 0u;
    mt6893_shutdown::g_deadline_us = 0u;
    mt6893_shutdown::g_asked = mt6893_shutdown::g_stopping = mt6893_shutdown::g_stopped = false;
    mt6893_shutdown::g_step_us = 0u;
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
bool quiesce(uint32_t wait_ms) noexcept {
    CHECK(wait_ms < 8000u);
    asked("audio ");
    return hw::quiesce(wait_ms);
}
} // namespace malum::mt6893_audio
namespace malum::mt6893_msdc {
bool quiesce(uint32_t) noexcept {
    asked("card ");
    return model::g_idle_storage;
}
} // namespace malum::mt6893_msdc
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
namespace malum::mt6893_touch {
bool quiesce(uint32_t) noexcept {
    return true;
}
} // namespace malum::mt6893_touch

extern "C" {
void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *a, size_t n) {
    uint64_t v[8] = {};
    for (size_t i = 0; i < n && i < 8u; ++i)
        v[i] = a[i];
    char line[512];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
    std::snprintf(line, sizeof(line), fmt, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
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
    if (ms != 250u && ms != 1000u) return;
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
    if (!model::g_reboot_hangs) fn(arg);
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
    /* malum_fan_max, for tests at night: no failure at all makes it louder. */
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
             model::g_chip[3u << 16 | 0x1Au << 8 | 1u] = 0x9Bu;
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
            CHECK(logged(c.log) && logged("microSD idle, UFS idle, USB stopped, amplifiers off"));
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

/* Made-up settings of the amplifiers, which count as the known ones from then on. */
static void make_up(uint8_t (&settings)[mt6893_i2c::kTuningBytes]) {
    for (uint32_t i = 0u; i < sizeof(settings); ++i)
        settings[i] = static_cast<uint8_t>(i % 2u == 0u ? 0x60u + i / 4u : i);
    settings[mt6893_i2c::kTuningBytes - 4u] = 1u;
    settings[mt6893_i2c::kTuningBytes - 3u] = mt6893_i2c::kAmplifierOn;
    mt6893_i2c::kTuningHash = mt6893_i2c::tuning_hash(settings);
}

/* mt6893_audio_hw.cpp on the real drivers of both buses. mt6893_audio_path_test.cpp has the rest. */
static void audio_driver() {
    namespace hw = mt6893_audio::hw;
    uint8_t settings[mt6893_i2c::kTuningBytes];
    make_up(settings);
    const std::string property(reinterpret_cast<const char *>(settings), sizeof(settings));
    const uint32_t left = 7u << 16 | 0x58u << 8 | 1u, right = 7u << 16 | 0x5Au << 8 | 1u;
    const auto fresh = [&](const char *args = "") {
        model::reset(args);
        model::g_audio = true;
        model::reg(0x10006000u + 0x16Cu) = model::reg(0x10006000u + 0x170u) = 1u << 21;
        hw::g_kernel.have_tuning = hw::g_kernel.muted = false;
        hw::g_kernel.word = mt6893_audio::kDl1WordTop;
        std::construct_at(&hw::g_front, hw::g_kernel);
        std::construct_at(&hw::g_path, hw::g_kernel, hw::g_front);
        std::construct_at(&hw::g_capture, hw::g_kernel, hw::g_front);
        hw::g_kernel.jack = mt6893_audio::jack::Mode::Follow;
        model::g_pmic[0x26BCu] = 0x00C0u; /* the jack is empty */
        hw::g_taken = 0u;
        hw::g_open = hw::g_microphone = hw::g_ended = false;
        hw::g_rings[0] = hw::g_rings[1] = {};
        g_tuning_property = &property;
        CHECK(!model::run(1u));
    };
    const auto off = [&] { return model::g_chip[left] == 0u && model::g_chip[right] == 0u; };
    constexpr uint32_t kRing = 98304u;
    constexpr uint64_t kPhys = 0x150000000ull, kPhysIn = 0x150100000ull;
    constexpr auto kOut = hw::Stream::Speakers, kIn = hw::Stream::Microphone;
    uint32_t at = 0u;

    fresh();
    model::g_pmic[0x2588u] = 0x3AFFu;
    CHECK(hw::open() && !hw::position(kOut, at) && off());
    CHECK(logged("found: 2588=3aff 260c=0 ") && logged("26bc=c0") &&
          logged("found: domain 200000 200000 0,"));
    CHECK(hw::start(kOut, kPhys, kRing) && hw::position(kOut, at) && at < kRing);
    CHECK(model::g_chip[left] == 7u && model::g_chip[right] == 7u);
    for (int i = 0; i < 20; ++i) {
        kpi_IOSleep(10u);
        CHECK(hw::tick(kOut));
    }
    CHECK(model::reg(model::kAfe + 0x10Cu) == 8000u << 16 && (model::g_pmic[0x260Cu] & 31u) == 18u);
    hw::stop(kOut);
    CHECK(off() && !hw::position(kOut, at) && model::reg(model::kAfe + 0x10Cu) == 0u);
    hw::rest();
    CHECK(model::g_pmic[0x2588u] == 0x3000u);
    /* The microphone, alone and beside the speakers. */
    CHECK(hw::has_microphone() && logged("phases 1 and 1, counts 3 and 3"));
    CHECK(hw::start(kIn, kPhysIn, kRing) && hw::position(kIn, at) && !hw::position(kOut, at) && off());
    CHECK((model::g_pmic[0x2508u] & 0x77C7u) == 0x5443u);
    CHECK(hw::start(kOut, kPhys, kRing) && hw::position(kOut, at) && !off());
    for (int i = 0; i < 10; ++i) {
        kpi_IOSleep(10u);
        CHECK(hw::tick(kOut) && hw::tick(kIn));
    }
    hw::stop(kIn);
    CHECK(!hw::position(kIn, at) && (model::g_pmic[0x2508u] & 0x1007u) == 0u && model::g_pmic[0x2526u] == 0u);
    kpi_IOSleep(10u);
    CHECK(hw::tick(kOut) && !hw::headphones() && !off());
    /* Headphones: the speakers are off with the next tick. */
    model::g_pmic[0x26BCu] = 0u;
    kpi_IOSleep(10u);
    CHECK(hw::tick(kOut) && hw::headphones() && off() && logged("headphones: the speakers are off"));
    hw::stop(kOut);
    CHECK(!logged("the jack: register"));
    fresh(
        "malum_audio_jack=2"); /* a test of the detection: the amplifiers stay off with an empty jack, too */
    CHECK(hw::open() && hw::start(kOut, kPhys, kRing) && off() &&
          logged("the jack: register 0x26bc reads 0xc0"));
    for (int i = 0; i < 100; ++i) {
        kpi_IOSleep(10u);
        CHECK(hw::tick(kOut) && off());
    }
    hw::stop(kOut);
    fresh();
    CHECK(hw::open());
    /* A halt while it plays and records: off for good, and no DMA. */
    model::g_pmic[0x26BCu] = 0x00C0u;
    CHECK(hw::start(kOut, kPhys, kRing) && hw::start(kIn, kPhysIn, kRing) && !off());
    mt6893_shutdown::stop_devices();
    CHECK(off() && !hw::position(kOut, at) && !hw::position(kIn, at) &&
          (model::reg(model::kAfe + 0x10u) & 0x80000010u) == 0u);
    CHECK(!hw::start(kOut, kPhys, kRing) && !hw::start(kIn, kPhysIn, kRing) && off());
    /* A panic: no thread runs any more, only this. Also in the middle of a tick on another core. */
    fresh();
    malum_mt6893_halt_restart(7u);
    CHECK(model::reg(model::kAfe + 0x10Cu) == 0u && hw::g_kernel.muted);
    fresh();
    CHECK(hw::open() && hw::start(kOut, kPhys, kRing) && hw::tick(kOut) && hw::tick(kOut));
    malum_mt6893_halt_restart(6u);
    CHECK(model::reg(model::kAfe + 0x10Cu) != 0u);
    malum_mt6893_halt_restart(7u);
    CHECK(model::reg(model::kAfe + 0x10Cu) == 0u);
    CHECK(!hw::tick(kOut) && model::reg(model::kAfe + 0x10Cu) == 0u && off());
    CHECK(!hw::start(kOut, kPhys, kRing) || (hw::tick(kOut), model::reg(model::kAfe + 0x10Cu) == 0u));
    /* An emergency, long before the halt: the next start fails. */
    fresh("malum_audio_word=2");
    CHECK(hw::open() && hw::start(kOut, kPhys, kRing) && (model::reg(model::kAfe + 0x4Cu) & 0x13u) == 2u);
    CHECK(safety::amplifiers_off(200u, true) && off());
    hw::stop(kOut);
    CHECK(!hw::start(kOut, kPhys, kRing) && off() && logged("an amplifier did not take its settings"));
    /* The bus is held by somebody for good: no waiting for ever, no sound. */
    fresh();
    CHECK(hw::open());
    mt6893_i2c::g_state.bus[2].taken = 1u;
    CHECK(!hw::start(kOut, kPhys, kRing) && off());
    /* The driver hangs in the middle: a halt does not. */
    fresh();
    CHECK(hw::open());
    hw::g_taken = 1u;
    const uint64_t start = model::g_now_us;
    CHECK(!hw::quiesce(1000u) && model::g_now_us - start < 1100000u);
    /* Other settings, none, another machine, no safety layer. */
    const std::string wrong(sizeof(settings), '\1'), little = "\1\7";
    for (const std::string *given : {&wrong, &little, static_cast<const std::string *>(nullptr)}) {
        fresh();
        g_tuning_property = given;
        CHECK(!hw::open() && !hw::start(kOut, kPhys, kRing) && off() && model::reg(model::kAfe) == 0u);
    }
    fresh();
    safety::g = {};
    CHECK(!hw::open() && logged("malum_safety= is needed") && model::reg(model::kAfe) == 0u);
    g_tuning_property = nullptr;
    mt6893_i2c::kTuningHash = 0u;
}

/* Audio switches them on, and the safety layer has the last word. */
static void audio_lock() {
    uint8_t settings[mt6893_i2c::kTuningBytes];
    make_up(settings);
    const uint8_t on[2] = {1u, mt6893_i2c::kAmplifierOn}, off[2] = {1u, 0u},
                  setting[2] = {settings[0], settings[1]};
    const uint32_t left = 7u << 16 | 0x58u << 8 | 1u, right = 7u << 16 | 0x5Au << 8 | 1u;
    const auto write = [](const uint8_t *data) {
        mt6893_i2c::Session bus(mt6893_i2c::Bus::I2c7, 10u);
        return bus.write(0x58u, data, 2u);
    };
    const auto load = [&] {
        bool good = true;
        for (uint32_t i = 0u; i + 2u < mt6893_i2c::kTuningPairs; ++i)
            good = write(settings + 2u * i) && good;
        return good;
    };
    const auto ready = [&] {
        model::reset();
        model::g_audio = true;
        CHECK(!safety::amplifiers_confirmed());
        CHECK(!model::run(1u) && safety::amplifiers_confirmed() && !mt6893_i2c::amplifiers_forbidden());
        CHECK(!write(on) && !write(setting)); /* no settings yet */
        CHECK(!mt6893_i2c::set_amplifier_tuning(settings, sizeof(settings) - 2u));
        settings[7] ^= 1u;
        CHECK(!mt6893_i2c::set_amplifier_tuning(settings, sizeof(settings)));
        settings[7] ^= 1u;
        CHECK(mt6893_i2c::set_amplifier_tuning(settings, sizeof(settings)));
        CHECK(!mt6893_i2c::set_amplifier_tuning(settings, sizeof(settings))); /* once */
        CHECK(write(setting) && !write(on));                                  /* not with a part of them */
        CHECK(load() && write(on) && model::g_chip[left] == mt6893_i2c::kAmplifierOn);
    };
    const auto locked = [&] {
        CHECK(mt6893_i2c::amplifiers_forbidden() && !write(on) && !write(setting) && write(off));
        CHECK(logged("stay off until the next boot") && model::g_chip[left] == 0u);
    };
    ready(); /* the watching thread leaves them alone */
    CHECK(!model::run(600u) && model::g_chip[left] == mt6893_i2c::kAmplifierOn);
    /* An error of the audio driver: off, and allowed again. */
    CHECK(safety::amplifiers_off(200u, false) && model::g_chip[left] == 0u);
    CHECK(safety::amplifiers_confirmed() && !write(on) && load() &&
          write(on)); /* the settings went with it */
    /* It does not go off: nobody may switch it on, and the watching thread tries until it does. */
    model::g_no_ack = true;
    CHECK(!safety::amplifiers_off(200u, false) && !safety::amplifiers_confirmed());
    model::g_no_ack = false;
    CHECK(model::g_chip[left] == mt6893_i2c::kAmplifierOn && !model::run(60u));
    CHECK(model::g_chip[left] == 0u && safety::amplifiers_confirmed());
    CHECK(safety::amplifiers_off(200u, true));
    locked();
    /* The lock counts even if the bus is held just then. */
    ready();
    {
        mt6893_i2c::Session bus(mt6893_i2c::Bus::I2c7, 10u);
        CHECK(!safety::amplifiers_off(5u, true) && !bus.write(0x5Au, on, 2u) && bus.write(0x5Au, off, 2u));
    }
    locked();
    /* An emergency: at once, not when the orderly stop gets there. */
    ready();
    model::g_reboot_hangs = true;
    mt6893_shutdown::power_off("test", 60000u, true);
    CHECK(model::g_chip[left] == 0u && model::g_chip[right] == 0u && model::g_halts == 0u);
    locked();
    /* A normal halt. */
    ready();
    mt6893_shutdown::stop_devices();
    locked();
    /* malum_safety=2 only says what it would do. */
    model::reset("malum_safety=2");
    model::g_soc_mc = 120000;
    CHECK(!model::run(100u) && !mt6893_i2c::amplifiers_forbidden());
    /* Without the safety layer nothing is ever confirmed. */
    model::reset();
    g_node = "";
    CHECK(!model::run(10u) && safety::amplifiers_off(1u, false) && !safety::amplifiers_confirmed());
    mt6893_i2c::kTuningHash = 0u;
}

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

/* The radios' supplies (mt6893_connsys_power.hpp): whole words only to the registers that set and clear bits. */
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
    faults();
    two_stops();
    amplifiers();
    audio_lock();
    audio_driver();
    arguments();
    gpu_supply();
    radio_supplies();
    if (g_failures == 0) std::puts("mt6893 safety driver: ok");
    return g_failures != 0;
}
