// SPDX-License-Identifier: MIT
/* I2C controllers of the MT6893 (mt6893_i2c.hpp), polled, with their AP DMA channels.
 *
 * Set up here: the clock gates. The interrupt of the bus is turned off in the GIC.
 * After a start without Linux, set_up_buses() also sets the timing, and the function and pulls of the pins of I2C0 and I2C3.
 * Relied on from Linux otherwise: MAINPLL, the I2C clock source, the bus timing, and the function and pulls of the pins. A bus that
 * Linux never used has no timing and is refused.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/i2c/busses/i2c-mt65xx.c (MT8192 layout),
 * drivers/clk/mediatek/clk-mt6893-infra_ao.c, clk-mt6893-imp_iic_wrap.c and the MT6893 device tree. reset() and
 * transfer() follow i2c-mt65xx.c step by step. To be rewritten from the facts alone. */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_sd_power_proto.hpp"

namespace malum::mt6893_i2c {
namespace {

using namespace mt6893_sd; /* clock gate, multiplexer and GIC helpers */

/* I2C controller, 16-bit registers */
constexpr uint32_t kI2cSlave = 0x04u;
constexpr uint32_t kI2cIntMask = 0x08u;
constexpr uint32_t kI2cIntStatus = 0x0Cu;
constexpr uint32_t kI2cControl = 0x10u;
constexpr uint32_t kI2cLength = 0x14u;
constexpr uint32_t kI2cCount = 0x18u;
constexpr uint32_t kI2cDelay = 0x1Cu;
constexpr uint32_t kI2cTiming = 0x20u;
constexpr uint32_t kI2cStart = 0x24u;
constexpr uint32_t kI2cLowTiming = 0x2Cu;
constexpr uint32_t kI2cIoConfig = 0x34u;
constexpr uint32_t kI2cFifoClear = 0x38u;
constexpr uint32_t kI2cReadLength = 0x44u;
constexpr uint32_t kI2cReset = 0x50u;
/* TIMING, EXT_CONF, LTIMING, HS, SDA_TIMING, CLOCK_DIV, SCL_MIS_COMP_POINT: Linux's values, kept over a reset */
constexpr uint32_t kI2cTimingRegs[] = {kI2cTiming, 0x28u, kI2cLowTiming, 0x30u, 0x3Cu, 0x48u, 0x90u};

constexpr uint16_t kI2cDone = 1u << 0;
constexpr uint16_t kI2cErrors = (1u << 1) | (1u << 2) | (1u << 3); /* no ACK, no high-speed ACK, lost bus */
constexpr uint16_t kI2cRestartSeen = 1u << 4;
constexpr uint16_t kI2cAllEvents = kI2cDone | kI2cErrors | kI2cRestartSeen;
/* DMA on, clock stretching, stop on a missing ACK, DMA acknowledge, asynchronous DMA */
constexpr uint16_t kI2cControlBase = (1u << 2) | (1u << 3) | (1u << 5) | (1u << 8) | (1u << 9);
constexpr uint16_t kI2cRepeatedStart = 1u << 1;
constexpr uint16_t kI2cDirectionChange = 1u << 4;
constexpr uint16_t kI2cStartWrite = (1u << 0) | (1u << 14);
constexpr uint16_t kI2cStartWriteRead = 1u << 0;

/* Its AP DMA channel, 32-bit registers */
constexpr uint32_t kDmaIntFlag = 0x00u;
constexpr uint32_t kDmaEnable = 0x08u;
constexpr uint32_t kDmaReset = 0x0Cu;
constexpr uint32_t kDmaControl = 0x18u;
constexpr uint32_t kDmaTxAddress = 0x1Cu;
constexpr uint32_t kDmaRxAddress = 0x20u;
constexpr uint32_t kDmaTxLength = 0x24u;
constexpr uint32_t kDmaRxLength = 0x28u;
constexpr uint32_t kDmaTxHigh = 0x54u;
constexpr uint32_t kDmaRxHigh = 0x58u;
constexpr uint32_t kDmaAsyncSkip = 0x14u;
constexpr uint32_t kDmaDirectionChange = 0x200u;

constexpr uint32_t kI2cTimeoutUs = 20000u;
constexpr size_t kRxOffset = 64u; /* its own cache line */
constexpr uint32_t kMaxBytes = 16u;

/* The second gate block of some buses, 1 = stopped. Linux opens it for I2C3, as well as the one in infracfg_ao. For I2C0 Linux
 * leaves it as the bootloader did, which is not known to be open. */
constexpr uint32_t kWrapRun = 0xE04u;
constexpr uint32_t kWrapStatus = 0xE00u;

struct Info {
    const char *name;
    uint64_t phys, dma_phys;
    Gate gate;
    uint32_t interrupt;
    uint64_t wrap_phys; /* 0: none */
    uint32_t wrap_bit;
    uint32_t khz; /* as in Linux's device tree */
};
constexpr Info kInfo[kBuses] = {
    {"I2C3",
     0x11CB0000ULL,
     0x11000300ULL,
     {0x80u, 0x84u, 0x90u, 1u << 14},
     32u + 115u,
     0x11CB2000ULL,
     1u << 0,
     100u},
    {"I2C5", kI2c5Phys, kI2c5DmaPhys, kGateI2c5, kI2c5Interrupt, 0u, 0u, 400u},
    {"I2C7", 0x11D03000ULL, 0x11000600ULL, {0xC0u, 0xC4u, 0xC8u, 1u << 22}, 32u + 119u, 0u, 0u, 100u},
    /* At 400 kHz the touchscreen does not answer reliably. */
    {"I2C0",
     0x11015000ULL,
     0x11000080ULL,
     {0x80u, 0x84u, 0x90u, 1u << 11},
     32u + 112u,
     0x11008000ULL,
     1u << 0,
     100u},
};

struct State {
    MmioRegion top, infra, gicd;
    struct Channel {
        uint32_t taken;
        bool quiet; /* belongs to the session */
        MmioRegion regs, dma, wrap;
        platform::UncachedDmaRegion buffer;
    } bus[kBuses];
    uint32_t mapping;
} constinit g_state{}; /* nothing in the kernel runs constructors */
uint8_t g_tuning[kTuningBytes];
bool g_tuned, g_forbidden, g_held; /* atomic */
uint64_t g_loaded[2]; /* which pairs each amplifier has taken since its last "off", under the bus's lock */
constexpr uint64_t kAllLoaded = (1ull << (kTuningPairs - 2u)) - 1u;

bool take(uint32_t &flag, uint32_t wait_ms) noexcept {
    for (uint32_t waited = 0u; __atomic_exchange_n(&flag, 1u, __ATOMIC_ACQUIRE) != 0u; ++waited) {
        if (wait_ms != Session::kForever && waited >= wait_ms) return false;
        kpi_IOSleep(1u);
    }
    return true;
}
void give(uint32_t &flag) noexcept {
    __atomic_store_n(&flag, 0u, __ATOMIC_RELEASE);
}

bool gate_running(const Gate &gate) noexcept {
    return (g_state.infra.rd32(gate.status) & gate.bit) == 0u;
}

/* Transfers unmask the controller's interrupt to poll its events, and nobody handles it. loader.c
 * has disabled all that Linux left on. Make sure: AppleARMGICv3 does not clear what it finds enabled. */
bool disable_interrupt(const Info &info) noexcept {
    MmioRegion &gicd = g_state.gicd;
    const uint32_t reg = gicd_disable_reg(info.interrupt), bit = gicd_bit(info.interrupt);
    const bool was_on = (gicd.rd32(reg) & bit) != 0u;
    gicd.wr32(reg, bit);
    platform::dsb_sy();
    const bool settled = platform::wait_us_until(
        1000u, 1u, [] { return (g_state.gicd.rd32(kGicdControl) & kGicdWritePending) == 0u; });
    const bool off = settled && (gicd.rd32(reg) & bit) == 0u;
    if (was_on || !off)
        klog("[MT6893-I2C] the interrupt of %s was %s, now %s\n", info.name, was_on ? "on" : "off",
             off ? "off" : "STILL ON");
    return off;
}

void reset(State::Channel &c) noexcept {
    uint16_t timing[sizeof(kI2cTimingRegs) / sizeof(kI2cTimingRegs[0])];
    size_t n = 0u;
    for (const uint32_t reg : kI2cTimingRegs)
        timing[n++] = c.regs.rd16(reg);

    c.regs.wr16(kI2cStart, 0u);
    c.regs.wr16(kI2cIntStatus, c.regs.rd16(kI2cIntStatus));
    c.dma.wr32(kDmaReset, 1u); /* warm */
    udelay(10u);
    c.dma.wr32(kDmaReset, 0u);
    udelay(10u);
    c.dma.wr32(kDmaReset, 6u); /* hard + handshake, with the controller's own */
    c.regs.wr16(kI2cReset, 0x21u);
    udelay(10u);
    c.dma.wr32(kDmaReset, 0u);
    c.regs.wr16(kI2cReset, 0u);

    n = 0u;
    for (const uint32_t reg : kI2cTimingRegs)
        c.regs.wr16(reg, timing[n++]);
    c.regs.wr16(kI2cIoConfig, 3u); /* open drain */
    c.regs.wr16(kI2cControl, kI2cControlBase);
    c.regs.wr16(kI2cDelay, 2u);
}

/* One write of tx_len bytes, followed by a read of rx_len bytes in the same transaction if rx_len is not 0. */
bool transfer(uint32_t bus, uint8_t address, uint32_t tx_len, uint32_t rx_len) noexcept {
    State::Channel &c = g_state.bus[bus];
    MmioRegion &i2c = c.regs, &dma = c.dma;
    const bool read = rx_len != 0u;
    const uint64_t tx_pa = c.buffer.phys;
    const uint64_t rx_pa = c.buffer.phys + kRxOffset;

    i2c.wr16(kI2cControl, kI2cControlBase | (read ? kI2cRepeatedStart | kI2cDirectionChange : 0u));
    i2c.wr16(kI2cSlave, static_cast<uint16_t>(address << 1));
    i2c.wr16(kI2cIntStatus, kI2cAllEvents);
    i2c.wr16(kI2cFifoClear, 1u);
    i2c.wr16(kI2cIntMask, kI2cAllEvents); /* polled: start() has disabled it in the GIC */
    i2c.wr16(kI2cLength, static_cast<uint16_t>(tx_len));
    if (read) i2c.wr16(kI2cReadLength, static_cast<uint16_t>(rx_len));
    i2c.wr16(kI2cCount, read ? 2u : 1u);

    dma.wr32(kDmaIntFlag, 0u);
    dma.wr32(kDmaControl, kDmaAsyncSkip | (read ? kDmaDirectionChange : 0u));
    dma.wr32(kDmaTxHigh, static_cast<uint32_t>(tx_pa >> 32));
    dma.wr32(kDmaTxAddress, static_cast<uint32_t>(tx_pa));
    dma.wr32(kDmaTxLength, tx_len);
    if (read) {
        dma.wr32(kDmaRxHigh, static_cast<uint32_t>(rx_pa >> 32));
        dma.wr32(kDmaRxAddress, static_cast<uint32_t>(rx_pa));
        dma.wr32(kDmaRxLength, rx_len);
    }
    platform::dsb_sy();
    dma.wr32(kDmaEnable, 1u);
    i2c.wr16(kI2cStart, read ? kI2cStartWriteRead : kI2cStartWrite);

    uint16_t events = 0u;
    const auto over = [&] {
        events = i2c.rd16(kI2cIntStatus);
        return (events & (kI2cDone | kI2cErrors)) != 0u;
    };
    /* Once more: the thread may have been away for all of the time. */
    const bool ended = platform::wait_us_until(kI2cTimeoutUs, 10u, over) || over();
    i2c.wr16(kI2cIntMask, 0u);
    i2c.wr16(kI2cIntStatus, events);
    if (ended && (events & kI2cErrors) == 0u) {
        /* The controller is done once the last byte is on the bus; give the DMA time to store it. Not an error if the
         * enable bit stays set: a checksum, or reading back what was written, decides. */
        (void)platform::wait_us_until(1000u, 1u, [&] { return (dma.rd32(kDmaEnable) & 1u) == 0u; });
        platform::dsb_sy();
        return true;
    }
    if (!c.quiet)
        klog("[MT6893-I2C] %s transfer to %#x failed: events %#x, DMA %#x\n", kInfo[bus].name, address,
             events, dma.rd32(kDmaEnable));
    reset(c);
    return false;
}

bool map(State::Channel &c, const Info &info) noexcept {
    if (!take(g_state.mapping, 1000u)) return false;
    const bool ok = (g_state.top.valid() || g_state.top.map(kTopckgenPhys, kBlockBytes)) &&
                    (g_state.infra.valid() || g_state.infra.map(kInfraAoPhys, kBlockBytes)) &&
                    (g_state.gicd.valid() || g_state.gicd.map(kGicdPhys, kBlockBytes)) &&
                    (c.regs.valid() || c.regs.map(info.phys, kBlockBytes)) &&
                    (c.dma.valid() || c.dma.map(info.dma_phys, kI2cDmaBytes)) &&
                    (info.wrap_phys == 0u || c.wrap.valid() || c.wrap.map(info.wrap_phys, kBlockBytes)) &&
                    (c.buffer.valid() || c.buffer.alloc(kHostPageSize, kHostPageSize)) &&
                    c.buffer.phys + c.buffer.size_bytes <= (1ULL << 36);
    give(g_state.mapping);
    return ok;
}

/* The strobe must follow the gate, or an input selected while it was closed is not used. */
void open_clocks(State::Channel &c, const Info &info) noexcept {
    g_state.top.wr32(kMuxI2c.clear, kMuxI2c.gate);
    g_state.top.wr32(kMuxI2c.update, kMuxI2c.update_bit);
    const Gate gates[] = {kGateApDmaBus, kGateApDma, info.gate};
    for (const Gate &gate : gates)
        g_state.infra.wr32(gate.run, gate.bit);
    if (info.wrap_phys != 0u) c.wrap.wr32(kWrapRun, info.wrap_bit);
    udelay(10u);
}

/* Not a register of the controller before its clock runs. */
bool clocks_run(const State::Channel &c, const Info &info) noexcept {
    return gate_running(info.gate) && gate_running(kGateApDma) &&
           (info.wrap_phys == 0u || (c.wrap.rd32(kWrapStatus) & info.wrap_bit) == 0u);
}

bool start(uint32_t bus) noexcept {
    const Info &info = kInfo[bus];
    State::Channel &c = g_state.bus[bus];
    if (!map(c, info) || !disable_interrupt(info)) return false;
    open_clocks(c, info);
    const bool runs = clocks_run(c, info);
    const uint16_t high = runs ? c.regs.rd16(kI2cTiming) : 0u;
    const uint16_t low = runs ? c.regs.rd16(kI2cLowTiming) : 0u;
    if (high == 0u || low == 0u) {
        if (!c.quiet)
            klog("[MT6893-I2C] %s is not usable: timing %#x/%#x, gates %#x %#x\n", info.name, high, low,
                 g_state.infra.rd32(info.gate.status), g_state.infra.rd32(kGateApDma.status));
        return false;
    }
    reset(c);
    return true;
}

/* What Linux's search gives for 100 and 400 kHz from 124.8 MHz / 5. If the bootloader left the source at the 26 MHz crystal, the
 * bus is only slower. In the order of kI2cTimingRegs. */
constexpr uint16_t kI2cStandard[] = {0x013Bu, 0x7E01u, 0x007Fu, 0u, 0x1013u, 0u, 0u};
constexpr uint16_t kI2cFast[] = {0x001Bu, 0x1201u, 0x0023u, 0u, 0x100Au, 0u, 0u};
static_assert(sizeof(kI2cStandard) / sizeof(uint16_t) == sizeof(kI2cTimingRegs) / sizeof(uint32_t));
static_assert(sizeof(kI2cFast) == sizeof(kI2cStandard));

/* Clock and data: function 1, pull-up of the third strength, 1 mA, as in Linux's device tree. */
struct Field {
    uint32_t reg, mask, value;
};
struct Pads {
    Bus bus;
    uint64_t phys;
    Field pads[4]; /* strength, no pull-down, pull-up, its strength */
    Field pins;
};
constexpr Pads kPads[] = {
    {Bus::I2c3, /* GPIO160, 161 */
     0x11EA0000ULL,
     {{0x20u, 0x3Fu, 0x3Fu}, {0x50u, 3u << 23, 0u}, {0x70u, 3u << 23, 3u << 23}, {0xB0u, 0xFu, 0xFu}},
     {pin_mode_reg(160u), 0xFFu, 0x11u}},
    {Bus::I2c0, /* GPIO204, 205 */
     0x11F20000ULL,
     {{0x20u, 0x3Fu, 0x3Fu}, {0x60u, 3u << 15, 0u}, {0x80u, 3u << 15, 3u << 15}, {0xD0u, 0xFu, 0xFu}},
     {pin_mode_reg(204u), 0xFFu << 16, 0x11u << 16}},
};

void set_field(const MmioRegion &r, const Field &f) noexcept {
    r.wr32(f.reg, (r.rd32(f.reg) & ~f.mask) | f.value);
}

void set_up_pins(Bus bus) noexcept {
    for (const Pads &p : kPads) {
        MmioRegion pads, pins;
        if (p.bus != bus || !pads.map(p.phys, kBlockBytes) || !pins.map(kGpioPhys, kBlockBytes)) continue;
        for (const Field &f : p.pads)
            set_field(pads, f);
        set_field(pins, p.pins);
    }
}

} // namespace

bool set_up_bus(Bus which) noexcept {
    const uint32_t bus = static_cast<uint32_t>(which);
    const Info &info = kInfo[bus];
    State::Channel &c = g_state.bus[bus];
    if (!take(c.taken, 1000u)) return false;
    set_up_pins(which);
    bool ok = map(c, info);
    if (ok) open_clocks(c, info);
    ok = ok && clocks_run(c, info);
    const uint16_t *value = info.khz == 400u ? kI2cFast : kI2cStandard;
    if (ok)
        for (const uint32_t reg : kI2cTimingRegs)
            c.regs.wr16(reg, *value++);
    klog("[MT6893-I2C] %s set up for %u kHz: %s\n", info.name, info.khz,
         ok ? "ok" : "ITS CLOCK DOES NOT RUN");
    give(c.taken);
    return ok;
}

void set_up_buses() noexcept {
    for (uint32_t bus = 0u; bus < kBuses; ++bus)
        (void)set_up_bus(static_cast<Bus>(bus));
}

bool set_amplifier_tuning(const uint8_t *pairs, uint32_t bytes) noexcept {
    if (__atomic_load_n(&g_tuned, __ATOMIC_ACQUIRE)) return false; /* once */
    if (!pairs || bytes != kTuningBytes || tuning_hash(pairs) != kTuningHash) return false;
    mem_copy(g_tuning, pairs, kTuningBytes);
    __atomic_store_n(&g_tuned, true, __ATOMIC_RELEASE);
    return true;
}

void forbid_amplifiers() noexcept {
    __atomic_store_n(&g_forbidden, true, __ATOMIC_SEQ_CST);
}
void hold_amplifiers(bool held) noexcept {
    __atomic_store_n(&g_held, held, __ATOMIC_SEQ_CST);
}
bool amplifiers_forbidden() noexcept {
    return __atomic_load_n(&g_forbidden, __ATOMIC_SEQ_CST) || __atomic_load_n(&g_held, __ATOMIC_SEQ_CST);
}

/* After a write to an amplifier that arrived. */
void Session::note_amplifier(uint8_t address, const uint8_t *data) noexcept {
    uint64_t &loaded = g_loaded[address == kAmplifiers[0] ? 0u : 1u];
    if (data[0] == kAmplifierControl && data[1] == 0u) loaded = 0u;
    for (uint32_t i = 0u; i < kTuningPairs - 2u; ++i)
        if (g_tuning[2u * i] == data[0] && g_tuning[2u * i + 1u] == data[1]) loaded |= 1ull << i;
}

Session::Session(Bus bus, uint32_t wait_ms, bool quiet) noexcept : bus_(static_cast<uint32_t>(bus)) {
    held_ = take(g_state.bus[bus_].taken, wait_ms);
    if (held_) g_state.bus[bus_].quiet = quiet;
    if (!held_ && !quiet) klog("[MT6893-I2C] %s stayed busy for %u ms\n", kInfo[bus_].name, wait_ms);
    ready_ = held_ && start(bus_);
}

Session::~Session() noexcept {
    if (held_) give(g_state.bus[bus_].taken);
}

bool Session::write(uint8_t address, const uint8_t *data, uint32_t length) noexcept {
    if (!ready_ || length == 0u || length > kMaxBytes) return false;
    const Bus bus = static_cast<Bus>(bus_);
    const uint8_t *tuning = __atomic_load_n(&g_tuned, __ATOMIC_ACQUIRE) ? g_tuning : nullptr;
    if (!write_allowed(bus, address, data, length) && bus == Bus::I2c7 && amplifiers_forbidden()) {
        klog("[MT6893-I2C] the amplifiers are locked off\n");
        return false;
    }
    const bool five_volts = bus == Bus::I2c5 && address == mt6893_charge::kCharger && length == 2u &&
                            empty_.take(data[0], data[1]);
    if (!write_allowed(bus, address, data, length) && !five_volts &&
        !(bus == Bus::I2c7 && amplifier_write(tuning, address, data, length))) {
        klog("[MT6893-I2C] BUG: write of register %#x to %#x on %s not sent\n", data[0], address,
             kInfo[bus_].name);
        return false;
    }
    if (bus == Bus::I2c7 && data[0] == kAmplifierControl && data[1] != 0u &&
        g_loaded[address == kAmplifiers[0] ? 0u : 1u] != kAllLoaded) {
        klog("[MT6893-I2C] BUG: amplifier %#x is to go on without its settings\n", address);
        return false;
    }
    volatile uint8_t *buffer = g_state.bus[bus_].buffer.as<volatile uint8_t>();
    for (uint32_t i = 0u; i < length; ++i)
        buffer[i] = data[i];
    if (!transfer(bus_, address, length, 0u)) return false;
    if (bus == Bus::I2c7) note_amplifier(address, data);
    return true;
}

bool Session::read(uint8_t address, uint8_t reg, uint8_t *data, uint32_t length) noexcept {
    if (!ready_ || length == 0u || length > kMaxBytes) return false;
    volatile uint8_t *buffer = g_state.bus[bus_].buffer.as<volatile uint8_t>();
    buffer[0] = reg;
    if (!transfer(bus_, address, 1u, length)) return false;
    for (uint32_t i = 0u; i < length; ++i)
        data[i] = buffer[kRxOffset + i];
    if (static_cast<Bus>(bus_) == Bus::I2c5 && length == 1u) empty_.read(address, reg, data[0]);
    return true;
}

} // namespace malum::mt6893_i2c
