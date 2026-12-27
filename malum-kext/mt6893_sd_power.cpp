/* Clocks, pins and card power of the MT6893 microSD slot, for a kernel started from Linux with kexec.
 *
 * Linux's orderly shutdown (which kexec runs) deselects the card, switches off both of its supplies (MT6360 LDO5
 * and LDO3, on I2C5) and stops the MSDC1 clocks, so none of them can be taken over as they were.
 * Set up here: the MSDC1 clock gates and source, LDO3 and LDO5 over I2C5 (mt6893_i2c.cpp).
 * Relied on from Linux: MAINPLL running, the function, pull and drive strength of the MSDC1 pins, and LDO5's voltage
 * setting. What can be checked is checked and logged.
 */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_sd_power.hpp"
#include "mt6893_sd_power_proto.hpp"

namespace malum::mt6893_sd {
namespace {

constexpr uint32_t kI2cAttempts = 3u;
constexpr uint32_t kSupplyOffMs = 100u; /* the card must fall below 0.5 V to restart */
constexpr uint32_t kSupplyOnMs = 20u;

/* The card's supplies and the USB port's state share I2C5, and with others: see mt6893_i2c.hpp. */
using mt6893_i2c::Bus;
using mt6893_i2c::Session;

MmioRegion g_top, g_infra, g_gpio, g_apmixed;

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

/* Both are safe to repeat: they read, or write one absolute value. */
bool ldo_read(Session &bus, uint8_t reg, uint8_t &value) noexcept {
    for (uint32_t attempt = 0u; attempt < kI2cAttempts; ++attempt) {
        uint8_t reply[kLdoReadBytes] = {};
        if (!bus.read(kLdoI2cAddress, reg, reply, kLdoReadBytes)) continue;
        if (ldo_read_valid(reg, reply)) {
            value = reply[0];
            return true;
        }
        klog("[MT6893-SD] MT6360 LDO register %#x: bad CRC (%#x %#x)\n", reg, reply[0], reply[1]);
    }
    return false;
}

/* `known` selects the bits that must read back as written; control registers also hold status bits. */
bool ldo_write(Session &bus, uint8_t reg, uint8_t value, uint8_t known) noexcept {
    uint8_t frame[kLdoWriteBytes];
    ldo_write_frame(reg, value, frame);
    for (uint32_t attempt = 0u; attempt < kI2cAttempts; ++attempt) {
        uint8_t now = 0u;
        if (bus.write(kLdoI2cAddress, frame, sizeof(frame)) && ldo_read(bus, reg, now) &&
            ((now ^ value) & known) == 0u)
            return true;
    }
    klog("[MT6893-SD] MT6360 LDO register %#x did not take %#x\n", reg, value);
    return false;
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
    Session bus(Bus::I2c5, Session::kForever, quiet);
    return bus.read(kChargerI2cAddress, kChargerControl1, &power.charger_control, 1u) &&
           bus.read(kChargerI2cAddress, kChargerStatus, &power.charger_status, 1u) &&
           bus.read(kPortI2cAddress, kPortPowerStatus, &power.status, 1u) &&
           bus.read(kPortI2cAddress, kPortFaultStatus, &power.fault, 1u);
}

bool power_cycle_card() noexcept {
    Session bus(Bus::I2c5);
    uint8_t io = 0u, io_volts = 0u, card = 0u, card_volts = 0u;
    if (!bus.ready() || !ldo_read(bus, kLdo3Control, io) || !ldo_read(bus, kLdo3Voltage, io_volts) ||
        !ldo_read(bus, kLdo5Control, card) || !ldo_read(bus, kLdo5Voltage, card_volts)) {
        klog("[MT6893-SD] cannot reach the card supplies (MT6360)\n");
        return false;
    }
    klog("[MT6893-SD] supplies found: LDO3 %#x at %#x, LDO5 %#x at %#x\n", io, io_volts, card, card_volts);
    const uint8_t io_off = static_cast<uint8_t>(io & ~(kLdoEnable | kLdoIsOn));
    const uint8_t card_off = static_cast<uint8_t>(card & ~(kLdoEnable | kLdoIsOn));
    if (!ldo_write(bus, kLdo5Control, card_off, kLdoControlBits) ||
        !ldo_write(bus, kLdo3Control, io_off, kLdoControlBits))
        return false;
    kpi_IOSleep(kSupplyOffMs);
    if (!ldo_write(bus, kLdo3Voltage, kLdo3At3v3, 0xFFu) ||
        !ldo_write(bus, kLdo5Control, card_off | kLdoEnable, kLdoControlBits))
        return false;
    kpi_IOSleep(kSupplyOnMs);
    if (!ldo_write(bus, kLdo3Control, io_off | kLdoEnable, kLdoControlBits)) return false;
    kpi_IOSleep(kSupplyOnMs);
    if (!ldo_read(bus, kLdo3Control, io) || !ldo_read(bus, kLdo5Control, card)) return false;
    if ((io & card & kLdoIsOn) == 0u) {
        klog("[MT6893-SD] the card supplies did not come up: LDO3 %#x, LDO5 %#x\n", io, card);
        return false;
    }
    return true;
}

bool signal_1v8() noexcept {
    Session bus(Bus::I2c5);
    return ldo_write(bus, kLdo3Voltage, kLdo3At1v8, 0xFFu);
}

} // namespace malum::mt6893_sd
