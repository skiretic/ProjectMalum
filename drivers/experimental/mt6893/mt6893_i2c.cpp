// SPDX-License-Identifier: MIT
/* The I2C buses of the MT6893 (mt6893_i2c.hpp): their clocks, pins and timing, who may use them and what may be written.
 * mt6893_twowire.hpp has the transactions, polled, with the AP DMA channel of each bus.
 *
 * Set up here: the clock gates. The interrupt of the bus is turned off in the GIC.
 * After a start without Linux, set_up_buses() also sets the timing, and the function and pulls of the pins of I2C0 and I2C3.
 * Relied on from Linux otherwise: MAINPLL, the I2C clock source, the bus timing, and the function and pulls of the pins. A bus that
 * Linux never used has no timing and is refused.
 *
 * Boot-args, for the first runs of mt6893_twowire.hpp on the device: malum_i2c_strict=1 makes a read fail if its DMA channel stays
 * busy. Without it the bytes are taken as they lie in memory, and only counted. malum_i2c_log=1 prints the counts.
 * Two more for issue 211, the buses that run about five times faster than they are set: malum_i2c_speed=1 measures at the start how long
 * one more byte takes on each bus, with reads only. malum_i2c_slow, a sum of 1 for I2C3, 2 for I2C5, 4 for I2C7 and 8 for I2C0, has those buses
 * divide their clock by 5 in the controller, after a start without Linux.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/i2c/busses/i2c-mt65xx.c (the timing for 100 and 400 kHz),
 * drivers/clk/mediatek/clk-mt6893-infra_ao.c, clk-mt6893-imp_iic_wrap.c and the MT6893 device tree. No code taken. */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_sd_power_proto.hpp"
#include "mt6893_twowire.hpp"

namespace malum::mt6893_i2c {
struct Room {
    void *at;
};
} // namespace malum::mt6893_i2c
/* Like the one in <new>, which only the host tests have, but with a type of its own. */
inline void *operator new(size_t, malum::mt6893_i2c::Room room) noexcept {
    return room.at;
}

namespace malum::mt6893_i2c {
namespace {

using namespace mt6893_sd; /* clock gate, multiplexer and GIC helpers */

using mt6893_twowire::Errand;
using mt6893_twowire::Verdict;

/* set_up_bus() writes them; otherwise they are only read, to see whether anybody has set the bus up. */
constexpr uint32_t kHighTime = 0x20u, kLowTime = 0x2Cu;
constexpr uint32_t kTimingRegs[] = {kHighTime, 0x28u, kLowTime, 0x30u, 0x3Cu, 0x48u, 0x90u};

constexpr uint32_t kLongest = 16u; /* a write, or a read behind a register number */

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
    bool sleeps;  /* its only user may give the processor away during a transaction */
};
constexpr Info kInfo[kBuses] = {
    {"I2C3",
     0x11CB0000ULL,
     0x11000300ULL,
     {0x80u, 0x84u, 0x90u, 1u << 14},
     32u + 115u,
     0x11CB2000ULL,
     1u << 0,
     100u,
     false},
    {"I2C5", kI2c5Phys, kI2c5DmaPhys, kGateI2c5, kI2c5Interrupt, 0u, 0u, 400u, false},
    {"I2C7", 0x11D03000ULL, 0x11000600ULL, {0xC0u, 0xC4u, 0xC8u, 1u << 22}, 32u + 119u, 0u, 0u, 100u, false},
    /* At 400 kHz the touchscreen does not answer reliably. */
    {"I2C0",
     0x11015000ULL,
     0x11000080ULL,
     {0x80u, 0x84u, 0x90u, 1u << 11},
     32u + 112u,
     0x11008000ULL,
     1u << 0,
     100u,
     true},
};

struct Time {
    static uint64_t now_us() noexcept { return now_usec(); }
    static void spin_us(uint32_t us) noexcept { udelay(us); }
    static void sleep_ms(uint32_t ms) noexcept { kpi_IOSleep(ms); }
    static void barrier() noexcept { platform::dsb_sy(); }
} g_time;
using Wire = mt6893_twowire::Bus<MmioRegion, MmioRegion, Time>;

/* What no log of the old driver tells, since the start of the system. */
struct Counts {
    uint32_t errands, failed;
    uint32_t not_stored;  /* reads behind a register number whose channel stayed busy */
    uint32_t still_going; /* good errands after which the controller's start bit was still set */
    uint32_t in_reset;    /* good errands after which the channel's reset register was not 0 */
    uint32_t slowest_us;
    uint64_t total_us;
    uint16_t events; /* all that good errands have ended with */
};

struct State {
    MmioRegion top, infra, gicd;
    struct Channel {
        uint32_t taken;
        bool quiet; /* belongs to the session */
        MmioRegion regs, dma, wrap;
        platform::UncachedDmaRegion buffer;
        Wire *wire; /* lives in `room` from the first session on */
        alignas(Wire) uint8_t room[sizeof(Wire)];
        bool strict, log;
        Counts counts;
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

const char *name_of(Verdict verdict) noexcept {
    switch (verdict) {
    case Verdict::Done:
        return "done";
    case Verdict::Malformed:
        return "malformed";
    case Verdict::NoReply:
        return "no reply";
    case Verdict::LostBus:
        return "bus lost";
    case Verdict::TimedOut:
        return "timed out";
    case Verdict::NotStored:
        return "not stored";
    }
    return "?";
}

bool power_of_ten(uint32_t n) noexcept {
    while (n >= 10u && n % 10u == 0u)
        n /= 10u;
    return n == 1u;
}

void count(uint32_t bus, const Errand &errand, Verdict verdict, uint64_t took_us) noexcept {
    State::Channel &c = g_state.bus[bus];
    Counts &n = c.counts;
    ++n.errands;
    n.total_us += took_us;
    if (took_us > n.slowest_us) n.slowest_us = static_cast<uint32_t>(took_us);
    if (verdict == Verdict::Done) {
        n.events |= c.wire->last_events();
    } else if (verdict == Verdict::NotStored && errand.out_count != 0u) {
        if (power_of_ten(++n.not_stored))
            klog("[MT6893-I2C] %s: the DMA channel stayed busy after a read from %#x, %u so far\n",
                 kInfo[bus].name, errand.chip, n.not_stored);
    } else {
        ++n.failed;
    }
    if (!c.log) return;
    if (verdict == Verdict::Done) {
        n.still_going += c.regs.rd16(0x24u) & 1u;
        n.in_reset += c.dma.rd32(0x0Cu) != 0u;
    }
    if (n.errands >= 10u && power_of_ten(n.errands)) {
        klog("[MT6893-I2C] %s: %u errands, %u failed, %u not stored, %u us each, slowest %u\n",
             kInfo[bus].name, n.errands, n.failed, n.not_stored,
             static_cast<uint32_t>(n.total_us / n.errands), n.slowest_us);
        klog("[MT6893-I2C] %s, good ones: events %#x, start bit left %u, channel in reset %u\n",
             kInfo[bus].name, n.events, n.still_going, n.in_reset);
    }
}

/* With the bus held and ready. */
bool carry(uint32_t bus, Errand errand) noexcept {
    State::Channel &c = g_state.bus[bus];
    errand.may_sleep = kInfo[bus].sleeps;
    const uint64_t begin = now_usec();
    const Verdict verdict = c.wire->carry_out(errand);
    count(bus, errand, verdict, now_usec() - begin);
    if (verdict == Verdict::Done) return true;
    if (verdict == Verdict::NotStored && errand.out_count != 0u && !c.strict) {
        /* The bus was fine, and nobody has looked yet whether the channel always ends: a checksum, or reading back what
         * was written, decides. This goes once the counts have shown that it does. */
        const volatile uint8_t *stored =
            c.buffer.as<const volatile uint8_t>() + mt6893_twowire::kCacheLine; /* where the class has them */
        for (size_t i = 0u; i < errand.in_count; ++i)
            errand.in[i] = stored[i];
        return true;
    }
    if (!c.quiet)
        klog("[MT6893-I2C] %s transfer to %#x failed: %s, events %#x\n", kInfo[bus].name, errand.chip,
             name_of(verdict), c.wire->last_events());
    return false;
}

bool asked_for(const char *name) noexcept {
    int value = 0;
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) != 0 && value == 1;
}

/* With its clocks running. */
bool wake(State::Channel &c) noexcept {
    if (c.wire) return true;
    Wire *wire = new (Room{c.room})
        Wire(c.regs, c.dma, g_time, {c.buffer.as<volatile uint8_t>(), c.buffer.phys, c.buffer.size_bytes});
    if (!wire->make_idle()) return false;
    c.strict = asked_for("malum_i2c_strict");
    c.log = asked_for("malum_i2c_log");
    c.wire = wire;
    return true;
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
    /* Nobody stops them again. So the multiplexer that all buses share is left alone from the second session on: another bus
     * may be in a transaction. */
    if (!c.wire || !clocks_run(c, info)) open_clocks(c, info);
    const bool runs = clocks_run(c, info);
    const uint16_t high = runs ? c.regs.rd16(kHighTime) : 0u;
    const uint16_t low = runs ? c.regs.rd16(kLowTime) : 0u;
    if (high == 0u || low == 0u) {
        if (!c.quiet)
            klog("[MT6893-I2C] %s is not usable: timing %#x/%#x, gates %#x %#x\n", info.name, high, low,
                 g_state.infra.rd32(info.gate.status), g_state.infra.rd32(kGateApDma.status));
        return false;
    }
    if (wake(c)) return true;
    if (!c.quiet) klog("[MT6893-I2C] %s is not usable: its DMA channel does not stop\n", info.name);
    return false;
}

/* What Linux's search gives for 100 and 400 kHz from 124.8 MHz / 5. If the bootloader left the source at the 26 MHz crystal, the
 * bus is only slower. In the order of kTimingRegs. */
constexpr uint16_t kI2cStandard[] = {0x013Bu, 0x7E01u, 0x007Fu, 0u, 0x1013u, 0u, 0u};
constexpr uint16_t kI2cFast[] = {0x001Bu, 0x1201u, 0x0023u, 0u, 0x100Au, 0u, 0u};
static_assert(sizeof(kI2cStandard) / sizeof(uint16_t) == sizeof(kTimingRegs) / sizeof(uint32_t));
static_assert(sizeof(kI2cFast) == sizeof(kI2cStandard));
/* For malum_i2c_slow. Both tables count on a clock of 124.8 MHz / 5, and the times on the wires say that nobody divides it: 124 + 128
 * steps of 124.8 MHz are 495 kHz, not 100. This is the controller's own divider, one less than what it divides by, for both speeds. */
constexpr uint32_t kDivider = 0x48u;
constexpr uint16_t kDivideBy5 = 0x0404u;

uint32_t number(const char *name) noexcept {
    int value = 0;
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) != 0 ? static_cast<uint32_t>(value) : 0u;
}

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
        for (const uint32_t reg : kTimingRegs)
            c.regs.wr16(reg, *value++);
    const bool slow = (number("malum_i2c_slow") >> bus & 1u) != 0u;
    if (ok && slow) c.regs.wr16(kDivider, kDivideBy5);
    klog("[MT6893-I2C] %s set up for %u kHz: %s%s\n", info.name, info.khz,
         ok ? "ok" : "ITS CLOCK DOES NOT RUN", slow ? ", TEST: its clock divided by 5" : "");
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
    if (!ready_ || length == 0u || length > kLongest) return false;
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
    if (!carry(bus_, {.chip = address, .out = data, .out_count = length})) return false;
    if (bus == Bus::I2c7) note_amplifier(address, data);
    return true;
}

bool Session::read(uint8_t address, uint8_t reg, uint8_t *data, uint32_t length) noexcept {
    if (!ready_ || length == 0u || length > kLongest) return false;
    if (!carry(bus_, {.chip = address, .out = &reg, .out_count = 1u, .in = data, .in_count = length}))
        return false;
    if (static_cast<Bus>(bus_) == Bus::I2c5 && length == 1u) empty_.read(address, reg, data[0]);
    return true;
}

bool Session::receive(uint8_t address, uint8_t *data, uint32_t length) noexcept {
    return ready_ && carry(bus_, {.chip = address, .in = data, .in_count = length});
}

void Session::show_speed(uint8_t address, const uint8_t *reg, uint32_t reg_bytes) noexcept {
    if (!ready_ || !asked_for("malum_i2c_speed")) return;
    constexpr uint32_t kRounds = 50u, kLess = 1u, kMore = 8u;
    State::Channel &c = g_state.bus[bus_];
    const bool joined = reg_bytes == 1u;
    uint8_t data[kMore];
    uint64_t us[2] = {};
    for (uint32_t i = 0u; i < 2u * kRounds; ++i) {
        const Errand tell = {.chip = address, .out = reg, .out_count = reg_bytes};
        Errand read = {.chip = address, .in = data, .in_count = (i & 1u) != 0u ? kMore : kLess};
        if (joined) {
            read.out = reg;
            read.out_count = reg_bytes;
        }
        Verdict verdict = joined ? Verdict::Done : c.wire->carry_out(tell);
        const uint64_t begin = now_usec();
        if (verdict == Verdict::Done) verdict = c.wire->carry_out(read);
        us[i & 1u] += now_usec() - begin;
        if (verdict == Verdict::Done) continue;
        klog("[MT6893-I2C] %s speed: not measured, %s\n", kInfo[bus_].name, name_of(verdict));
        return;
    }
    const uint64_t more = us[1] > us[0] ? us[1] - us[0] : 0u;
    const auto ns = static_cast<uint32_t>(more * 1000u / (kRounds * (kMore - kLess)));
    klog(
        "[MT6893-I2C] %s speed: %u ns for each more byte, so %u kHz, set to %u; one byte %u us, eight %u us; "
        "divider %#x\n",
        kInfo[bus_].name, ns, ns != 0u ? 9000000u / ns : 0u, kInfo[bus_].khz,
        static_cast<uint32_t>(us[0] / kRounds), static_cast<uint32_t>(us[1] / kRounds),
        c.regs.rd16(kDivider));
}

void show_speeds() noexcept {
    if (!asked_for("malum_i2c_speed")) return;
    struct Chip {
        Bus bus;
        uint8_t address, reg; /* settings, which nothing changes by reading */
    };
    constexpr Chip kChips[] = {{Bus::I2c3, kSecondCharger, 0u},
                               {Bus::I2c7, kAmplifiers[0], 0u},
                               {Bus::I2c5, mt6893_charge::kCharger, mt6893_charge::kSelectReg}};
    for (const Chip &chip : kChips) {
        Session session(chip.bus, 500u);
        session.show_speed(chip.address, &chip.reg, 1u);
    }
}

uint32_t Session::last_events() const noexcept {
    return ready_ ? g_state.bus[bus_].wire->last_events() : 0u;
}

} // namespace malum::mt6893_i2c
