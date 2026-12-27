/* Clocks, pins and card power of the MT6893 microSD slot, for a kernel started from Linux with kexec.
 *
 * Linux's orderly shutdown (which kexec runs) deselects the card, switches off both of its supplies (MT6360 LDO5
 * and LDO3, on I2C5) and stops the MSDC1 clocks, so none of them can be taken over as they were.
 * Set up here: the MSDC1, I2C5 and AP DMA clock gates, the MSDC1 clock source, LDO3 and LDO5. The I2C5 interrupt
 * is turned off in the GIC.
 * Relied on from Linux: MAINPLL running, the I2C5 clock source and bus timing, the function, pull and drive
 * strength of the I2C5 and MSDC1 pins, and LDO5's voltage setting. What can be checked is checked and logged.
 */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_sd_power.hpp"
#include "mt6893_sd_power_proto.hpp"

namespace malum::mt6893_sd {
namespace {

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
constexpr uint32_t kI2cAttempts = 3u;
constexpr uint32_t kSupplyOffMs = 100u; /* the card must fall below 0.5 V to restart */
constexpr uint32_t kSupplyOnMs = 20u;
constexpr size_t kRxOffset = 64u; /* its own cache line */

/* The card's supplies and the USB port's state share the bus. */
struct BusOwner {
    static inline uint32_t s_taken = 0u;
    BusOwner() noexcept {
        while (__atomic_exchange_n(&s_taken, 1u, __ATOMIC_ACQUIRE) != 0u)
            kpi_IOSleep(1u);
    }
    ~BusOwner() noexcept { __atomic_store_n(&s_taken, 0u, __ATOMIC_RELEASE); }
};

MmioRegion g_top, g_infra, g_gpio, g_apmixed, g_gicd, g_i2c, g_i2c_dma;
bool g_quiet; /* under BusOwner */
platform::UncachedDmaRegion g_i2c_buffer;

void run_gate(const Gate &gate) noexcept {
    g_infra.wr32(gate.run, gate.bit);
}

bool gate_running(const Gate &gate) noexcept {
    return (g_infra.rd32(gate.status) & gate.bit) == 0u;
}

void select_mux(const Mux &mux, uint32_t input) noexcept {
    g_top.wr32(mux.clear, mux.mask << mux.shift);
    g_top.wr32(mux.set, (input & mux.mask) << mux.shift);
}

/* The strobe must follow the gate, or an input selected while it was closed is not used. */
void open_mux(const Mux &mux) noexcept {
    g_top.wr32(mux.clear, mux.gate);
    g_top.wr32(mux.update, mux.update_bit);
}

/* Transfers unmask the controller's interrupt to poll its events, and nobody handles it. loader.c
 * has disabled all that Linux left on. Make sure: AppleARMGICv3 does not clear what it finds enabled. */
bool disable_i2c_interrupt() noexcept {
    const uint32_t reg = gicd_disable_reg(kI2c5Interrupt), bit = gicd_bit(kI2c5Interrupt);
    if (!g_gicd.valid() && !g_gicd.map(kGicdPhys, kBlockBytes)) return false;
    const bool was_on = (g_gicd.rd32(reg) & bit) != 0u;
    g_gicd.wr32(reg, bit);
    platform::dsb_sy();
    const bool settled = platform::wait_us_until(
        1000u, 1u, [] { return (g_gicd.rd32(kGicdControl) & kGicdWritePending) == 0u; });
    const bool off = settled && (g_gicd.rd32(reg) & bit) == 0u;
    if (was_on || !off)
        klog("[MT6893-SD] the I2C5 interrupt was %s, now %s\n", was_on ? "on" : "off",
             off ? "off" : "STILL ON");
    return off;
}

void i2c_reset() noexcept {
    uint16_t timing[sizeof(kI2cTimingRegs) / sizeof(kI2cTimingRegs[0])];
    size_t n = 0u;
    for (const uint32_t reg : kI2cTimingRegs)
        timing[n++] = g_i2c.rd16(reg);

    g_i2c.wr16(kI2cStart, 0u);
    g_i2c.wr16(kI2cIntStatus, g_i2c.rd16(kI2cIntStatus));
    g_i2c_dma.wr32(kDmaReset, 1u); /* warm */
    udelay(10u);
    g_i2c_dma.wr32(kDmaReset, 0u);
    udelay(10u);
    g_i2c_dma.wr32(kDmaReset, 6u); /* hard + handshake, with the controller's own */
    g_i2c.wr16(kI2cReset, 0x21u);
    udelay(10u);
    g_i2c_dma.wr32(kDmaReset, 0u);
    g_i2c.wr16(kI2cReset, 0u);

    n = 0u;
    for (const uint32_t reg : kI2cTimingRegs)
        g_i2c.wr16(reg, timing[n++]);
    g_i2c.wr16(kI2cIoConfig, 3u); /* open drain */
    g_i2c.wr16(kI2cControl, kI2cControlBase);
    g_i2c.wr16(kI2cDelay, 2u);
}

/* One write of tx_len bytes, followed by a read of rx_len bytes in the same transaction if rx_len is not 0. */
bool i2c_transfer(uint8_t address, uint32_t tx_len, uint32_t rx_len) noexcept {
    const bool read = rx_len != 0u;
    const uint64_t tx_pa = g_i2c_buffer.phys;
    const uint64_t rx_pa = g_i2c_buffer.phys + kRxOffset;

    g_i2c.wr16(kI2cControl, kI2cControlBase | (read ? kI2cRepeatedStart | kI2cDirectionChange : 0u));
    g_i2c.wr16(kI2cSlave, static_cast<uint16_t>(address << 1));
    g_i2c.wr16(kI2cIntStatus, kI2cAllEvents);
    g_i2c.wr16(kI2cFifoClear, 1u);
    g_i2c.wr16(kI2cIntMask, kI2cAllEvents); /* polled: start_i2c() has disabled it in the GIC */
    g_i2c.wr16(kI2cLength, static_cast<uint16_t>(tx_len));
    if (read) g_i2c.wr16(kI2cReadLength, static_cast<uint16_t>(rx_len));
    g_i2c.wr16(kI2cCount, read ? 2u : 1u);

    g_i2c_dma.wr32(kDmaIntFlag, 0u);
    g_i2c_dma.wr32(kDmaControl, kDmaAsyncSkip | (read ? kDmaDirectionChange : 0u));
    g_i2c_dma.wr32(kDmaTxHigh, static_cast<uint32_t>(tx_pa >> 32));
    g_i2c_dma.wr32(kDmaTxAddress, static_cast<uint32_t>(tx_pa));
    g_i2c_dma.wr32(kDmaTxLength, tx_len);
    if (read) {
        g_i2c_dma.wr32(kDmaRxHigh, static_cast<uint32_t>(rx_pa >> 32));
        g_i2c_dma.wr32(kDmaRxAddress, static_cast<uint32_t>(rx_pa));
        g_i2c_dma.wr32(kDmaRxLength, rx_len);
    }
    platform::dsb_sy();
    g_i2c_dma.wr32(kDmaEnable, 1u);
    g_i2c.wr16(kI2cStart, read ? kI2cStartWriteRead : kI2cStartWrite);

    uint16_t events = 0u;
    const bool ended = platform::wait_us_until(kI2cTimeoutUs, 10u, [&] {
        events = g_i2c.rd16(kI2cIntStatus);
        return (events & (kI2cDone | kI2cErrors)) != 0u;
    });
    g_i2c.wr16(kI2cIntMask, 0u);
    g_i2c.wr16(kI2cIntStatus, events);
    if (ended && (events & kI2cErrors) == 0u) {
        /* The controller is done once the last byte is on the bus; give the DMA time to store it. Not an error
         * if the enable bit stays set: the CRC of a read and the read-back of a write decide. */
        (void)platform::wait_us_until(1000u, 1u, [] { return (g_i2c_dma.rd32(kDmaEnable) & 1u) == 0u; });
        return true;
    }
    if (!g_quiet)
        klog("[MT6893-SD] I2C5 transfer to %#x failed: events %#x, DMA %#x\n", address, events,
             g_i2c_dma.rd32(kDmaEnable));
    i2c_reset();
    return false;
}

/* Both are safe to repeat: they read, or write one absolute value. */
bool ldo_read(uint8_t reg, uint8_t &value) noexcept {
    for (uint32_t attempt = 0u; attempt < kI2cAttempts; ++attempt) {
        volatile uint8_t *buffer = g_i2c_buffer.as<volatile uint8_t>();
        buffer[0] = reg;
        if (!i2c_transfer(kLdoI2cAddress, 1u, kLdoReadBytes)) continue;
        platform::dsb_sy();
        const uint8_t reply[kLdoReadBytes] = {buffer[kRxOffset], buffer[kRxOffset + 1u]};
        if (ldo_read_valid(reg, reply)) {
            value = reply[0];
            return true;
        }
        klog("[MT6893-SD] MT6360 LDO register %#x: bad CRC (%#x %#x)\n", reg, reply[0], reply[1]);
    }
    return false;
}

/* `known` selects the bits that must read back as written; control registers also hold status bits. */
bool ldo_write(uint8_t reg, uint8_t value, uint8_t known) noexcept {
    uint8_t frame[kLdoWriteBytes];
    ldo_write_frame(reg, value, frame);
    for (uint32_t attempt = 0u; attempt < kI2cAttempts; ++attempt) {
        volatile uint8_t *buffer = g_i2c_buffer.as<volatile uint8_t>();
        for (size_t i = 0u; i < sizeof(frame); ++i)
            buffer[i] = frame[i];
        uint8_t now = 0u;
        if (i2c_transfer(kLdoI2cAddress, sizeof(frame), 0u) && ldo_read(reg, now) &&
            ((now ^ value) & known) == 0u)
            return true;
    }
    klog("[MT6893-SD] MT6360 LDO register %#x did not take %#x\n", reg, value);
    return false;
}

bool read_register(uint8_t address, uint8_t reg, uint8_t &value) noexcept {
    volatile uint8_t *buffer = g_i2c_buffer.as<volatile uint8_t>();
    buffer[0] = reg;
    if (!i2c_transfer(address, 1u, 1u)) return false;
    platform::dsb_sy();
    value = buffer[kRxOffset];
    return true;
}

bool start_i2c() noexcept {
    if ((!g_top.valid() && !g_top.map(kTopckgenPhys, kBlockBytes)) ||
        (!g_infra.valid() && !g_infra.map(kInfraAoPhys, kBlockBytes)))
        return false;
    if (!g_i2c.valid() && !g_i2c.map(kI2c5Phys, kBlockBytes)) return false;
    if (!g_i2c_dma.valid() && !g_i2c_dma.map(kI2c5DmaPhys, kI2cDmaBytes)) return false;
    if (!g_i2c_buffer.valid() && !g_i2c_buffer.alloc(kHostPageSize, kHostPageSize)) return false;
    if (g_i2c_buffer.phys + g_i2c_buffer.size_bytes > (1ULL << 36)) return false;
    if (!disable_i2c_interrupt()) return false;
    open_mux(kMuxI2c);
    run_gate(kGateApDmaBus);
    run_gate(kGateApDma);
    run_gate(kGateI2c5);
    udelay(10u);
    const uint16_t high = g_i2c.rd16(kI2cTiming);
    const uint16_t low = g_i2c.rd16(kI2cLowTiming);
    if (!gate_running(kGateI2c5) || !gate_running(kGateApDma) || high == 0u || low == 0u) {
        if (!g_quiet)
            klog("[MT6893-SD] I2C5 is not usable: timing %#x/%#x, gates %#x %#x\n", high, low,
                 g_infra.rd32(kGateI2c5.status), g_infra.rd32(kGateApDma.status));
        return false;
    }
    i2c_reset();
    return true;
}

} // namespace

uint32_t start_clocks() noexcept {
    if ((!g_top.valid() && !g_top.map(kTopckgenPhys, kBlockBytes)) ||
        (!g_infra.valid() && !g_infra.map(kInfraAoPhys, kBlockBytes)) ||
        (!g_gpio.valid() && !g_gpio.map(kGpioPhys, kBlockBytes)) ||
        (!g_apmixed.valid() && !g_apmixed.map(kApmixedPhys, kBlockBytes))) {
        klog("[MT6893-SD] could not map the clock and GPIO registers\n");
        return 0u;
    }
    const uint32_t con0 = g_apmixed.rd32(kMainPllCon0);
    const uint32_t con1 = g_apmixed.rd32(kMainPllCon1);
    klog("[MT6893-SD] from Linux: gates %#x, msdc mux %#x, mainpll %#x %#x\n",
         g_infra.rd32(kGateMsdc1Bus.status), g_top.rd32(kMuxMsdc1.value), con0, con1);
    const uint64_t source_hz = pll_hz(con1) / kMainPllToMsdc1;
    if ((con0 & kPllEnable) == 0u || source_hz < kSourceMinHz || source_hz > kSourceMaxHz) {
        klog("[MT6893-SD] MAINPLL is not usable as the card clock source (%llu Hz)\n", source_hz);
        return 0u;
    }
    gate_source(false);
    select_mux(kMuxMsdc1, kMsdc1FromMainPll);
    open_mux(kMuxMsdc1);
    udelay(10u);
    run_gate(kGateMsdc1Bus);
    gate_source(true);
    udelay(10u);
    if (!gate_running(kGateMsdc1Bus) || !gate_running(kGateMsdc1Source)) {
        klog("[MT6893-SD] the MSDC1 clocks did not start (gates %#x)\n", g_infra.rd32(kGateMsdc1Bus.status));
        return 0u;
    }
    return static_cast<uint32_t>(source_hz);
}

void gate_source(bool running) noexcept {
    g_infra.wr32(running ? kGateMsdc1Source.run : kGateMsdc1Source.stop, kGateMsdc1Source.bit);
}

bool pins_ready() noexcept {
    for (uint32_t pin = kFirstSdPin; pin <= kLastSdPin; ++pin) {
        const uint32_t mode = pin_mode(g_gpio.rd32(pin_mode_reg(pin)), pin);
        if (mode != kSdPinFunction) {
            klog("[MT6893-SD] GPIO%u has function %u, not MSDC1: start macOS from a Linux that uses the "
                 "card\n",
                 pin, mode);
            return false;
        }
    }
    return true;
}

bool card_present() noexcept {
    return (g_gpio.rd32(pin_input_reg(kCardDetectPin)) & (1u << (kCardDetectPin % 32u))) == 0u;
}

bool read_port_power(PortPower &power, bool quiet) noexcept {
    const BusOwner owner;
    g_quiet = quiet;
    const bool ok = start_i2c() &&
                    read_register(kChargerI2cAddress, kChargerControl1, power.charger_control) &&
                    read_register(kChargerI2cAddress, kChargerStatus, power.charger_status) &&
                    read_register(kPortI2cAddress, kPortPowerStatus, power.status) &&
                    read_register(kPortI2cAddress, kPortFaultStatus, power.fault);
    g_quiet = false;
    return ok;
}

bool power_cycle_card() noexcept {
    const BusOwner owner;
    uint8_t io = 0u, io_volts = 0u, card = 0u, card_volts = 0u;
    if (!start_i2c() || !ldo_read(kLdo3Control, io) || !ldo_read(kLdo3Voltage, io_volts) ||
        !ldo_read(kLdo5Control, card) || !ldo_read(kLdo5Voltage, card_volts)) {
        klog("[MT6893-SD] cannot reach the card supplies (MT6360)\n");
        return false;
    }
    klog("[MT6893-SD] supplies found: LDO3 %#x at %#x, LDO5 %#x at %#x\n", io, io_volts, card, card_volts);
    const uint8_t io_off = static_cast<uint8_t>(io & ~(kLdoEnable | kLdoIsOn));
    const uint8_t card_off = static_cast<uint8_t>(card & ~(kLdoEnable | kLdoIsOn));
    if (!ldo_write(kLdo5Control, card_off, kLdoControlBits) ||
        !ldo_write(kLdo3Control, io_off, kLdoControlBits))
        return false;
    kpi_IOSleep(kSupplyOffMs);
    if (!ldo_write(kLdo3Voltage, kLdo3At3v3, 0xFFu) ||
        !ldo_write(kLdo5Control, card_off | kLdoEnable, kLdoControlBits))
        return false;
    kpi_IOSleep(kSupplyOnMs);
    if (!ldo_write(kLdo3Control, io_off | kLdoEnable, kLdoControlBits)) return false;
    kpi_IOSleep(kSupplyOnMs);
    if (!ldo_read(kLdo3Control, io) || !ldo_read(kLdo5Control, card)) return false;
    if ((io & card & kLdoIsOn) == 0u) {
        klog("[MT6893-SD] the card supplies did not come up: LDO3 %#x, LDO5 %#x\n", io, card);
        return false;
    }
    return true;
}

bool signal_1v8() noexcept {
    const BusOwner owner;
    return ldo_write(kLdo3Voltage, kLdo3At1v8, 0xFFu);
}

} // namespace malum::mt6893_sd
