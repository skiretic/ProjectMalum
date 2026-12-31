// SPDX-License-Identifier: MIT
#pragma once
/* Pure, host-testable MT6893 clock, pin and card power helpers for the microSD slot (mt6893_sd_power.cpp).
 *
 * Hardware facts from Linux (GPL-2.0): drivers/clk/mediatek/clk-mt6893-{infra_ao,topckgen,apmixedsys}.c,
 * drivers/pinctrl/mediatek/pinctrl-mt6893.c, drivers/i2c/busses/i2c-mt65xx.c (MT8192 register layout),
 * drivers/mfd/mt6360-core.c, drivers/regulator/mt6360-regulator.c and the MT6893 device tree. No code taken.
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_sd {

inline constexpr uint64_t kTopckgenPhys = 0x10000000ULL;
inline constexpr uint64_t kInfraAoPhys = 0x10001000ULL;
inline constexpr uint64_t kGpioPhys = 0x10005000ULL;
inline constexpr uint64_t kApmixedPhys = 0x1000C000ULL;
inline constexpr uint64_t kI2c5DmaPhys = 0x11000500ULL;
inline constexpr uint64_t kI2c5Phys = 0x11F00000ULL;
inline constexpr size_t kBlockBytes = 0x1000u;
inline constexpr size_t kI2cDmaBytes = 0x80u;

/* infracfg_ao clock gates: a 1 in the status register means stopped. */
struct Gate {
    uint32_t stop, run, status, bit;
};
inline constexpr Gate kGateMsdc1Bus = {0x88u, 0x8Cu, 0x94u, 1u << 4};
inline constexpr Gate kGateMsdc1Source = {0x88u, 0x8Cu, 0x94u, 1u << 16};
inline constexpr Gate kGateApDmaBus = {0x88u, 0x8Cu, 0x94u, 1u << 18};
inline constexpr Gate kGateApDma = {0xD0u, 0xD4u, 0xD8u, 1u << 31};
inline constexpr Gate kGateI2c5 = {0xA4u, 0xA8u, 0xACu, 1u << 18};

/* topckgen multiplexers: set/clear registers, then an update strobe. The gate bit stops the clock when set.
 * A strobe has no effect while the gate is closed, so a new input needs one after the gate has opened. */
struct Mux {
    uint32_t value, set, clear, shift, mask, gate, update, update_bit;
};
inline constexpr Mux kMuxMsdc1 = {0x080u, 0x084u, 0x088u, 16u, 7u, 1u << 23, 0x004u, 1u << 30};
inline constexpr Mux kMuxI2c = {0x0B0u, 0x0B4u, 0x0B8u, 8u, 3u, 1u << 15, 0x008u, 1u << 10};

/* msdc30_1_sel stays on Linux's input 4, MSDCPLL / 2 = 192 MHz. Linux stops this PLL with its last user, so it may be off
 * here. Then the multiplexer cannot be moved to a running clock either: once, with everything closed, it was set to
 * input 2 (MAINPLL / 12), and the controller still had no clock. */
inline constexpr uint32_t kMsdc1FromMsdcPll = 4u;
inline constexpr uint32_t kMsdcPllToMsdc1 = 2u;
inline constexpr uint32_t kMsdcPllCon0 = 0x350u;
inline constexpr uint32_t kMsdcPllCon1 = 0x354u;
inline constexpr uint32_t kMsdcPllPower = 0x35Cu;
inline constexpr uint32_t kPllEnable = 1u << 0; /* CON0 */
inline constexpr uint32_t kPllPowerOn = 1u << 0;
inline constexpr uint32_t kPllIsolated = 1u << 1;
inline constexpr uint32_t kCrystalHz = 26000000u;
inline constexpr uint32_t kSourceMinHz = 100000000u;
inline constexpr uint32_t kSourceMaxHz = 200000000u;

/* CON1: bits 21:0 = multiplier with 14 fraction bits, bits 26:24 = output divider as a power of two. */
inline constexpr uint64_t pll_hz(uint32_t con1) noexcept {
    return ((static_cast<uint64_t>(kCrystalHz) * (con1 & 0x3FFFFFu)) >> 14) >> ((con1 >> 24) & 7u);
}

/* GICv3 distributor. I2C5 is SPI 117. */
inline constexpr uint64_t kGicdPhys = 0x0C000000ULL;
inline constexpr uint32_t kGicdControl = 0x000u;
inline constexpr uint32_t kGicdWritePending = 1u << 31;
inline constexpr uint32_t kI2c5Interrupt = 32u + 117u;
inline constexpr uint32_t gicd_disable_reg(uint32_t interrupt) noexcept {
    return 0x180u + (interrupt / 32u) * 4u; /* reads 1 while enabled; writing 1 disables */
}
inline constexpr uint32_t gicd_bit(uint32_t interrupt) noexcept {
    return 1u << (interrupt % 32u);
}

/* GPIO51 clock, GPIO52 command, GPIO53..56 data: function 1. Card detect is GPIO23, low with a card in. */
inline constexpr uint32_t kFirstSdPin = 51u;
inline constexpr uint32_t kLastSdPin = 56u;
inline constexpr uint32_t kSdPinFunction = 1u;
/* Their drive strength, 3 bits each for clock, command and all data lines: 1 = 4 mA (Linux), 3 = 8 mA. */
inline constexpr uint64_t kSdPadPhys = 0x11E20000ULL;
inline constexpr uint32_t drive_bits(uint32_t raw) noexcept {
    return (raw << 18) | (raw << 21) | (raw << 24);
}
inline constexpr uint32_t kDriveMask = drive_bits(7u);
inline constexpr uint32_t kDrive8mA = drive_bits(3u);
inline constexpr uint32_t kCardDetectPin = 23u;
inline constexpr uint32_t pin_mode_reg(uint32_t pin) noexcept {
    return 0x300u + (pin / 8u) * 0x10u;
}
inline constexpr uint32_t pin_mode(uint32_t reg, uint32_t pin) noexcept {
    return (reg >> ((pin % 8u) * 4u)) & 0xFu;
}
inline constexpr uint32_t pin_input_reg(uint32_t pin) noexcept {
    return 0x200u + (pin / 32u) * 0x10u;
}

/* MT6360 charger and USB-C port controller: read only here, no CRC. */
inline constexpr uint8_t kChargerI2cAddress = 0x34u;
inline constexpr uint8_t kChargerControl1 = 0x11u;
inline constexpr uint8_t kChargerStatus = 0x4Au;
inline constexpr uint8_t kPortI2cAddress = 0x4Eu;
inline constexpr uint8_t kPortPowerStatus = 0x1Eu;
inline constexpr uint8_t kPortFaultStatus =
    0x1Fu; /* bit 7, always seen: it was reset at some time, not a fault */

/* MT6360 LDO block: its own I2C address, 6-bit registers, CRC-8 (polynomial 7) over the 8-bit address, the
 * register and the data. A one-byte write is register, data, CRC, dummy; a read returns data, CRC. */
inline constexpr uint8_t kLdoI2cAddress = 0x64u;
inline constexpr uint8_t kLdo3Control = 0x05u; /* card I/O supply */
inline constexpr uint8_t kLdo3Voltage = 0x09u;
inline constexpr uint8_t kLdo5Control = 0x0Bu; /* card supply */
inline constexpr uint8_t kLdo5Voltage = 0x0Fu; /* 7 bits, and every code is within a card's 2.7 to 3.6 V */
inline constexpr uint8_t kLdoEnable = 0x40u;
inline constexpr uint8_t kLdoControlBits = 0x70u; /* enable and operating mode */
inline constexpr uint8_t kLdoIsOn = 0x04u;
inline constexpr uint8_t kLdoBySoftware = 0x80u; /* without it enable and mode have no effect */
inline constexpr uint8_t kLdo3At3v3 = 0xD0u;
inline constexpr uint8_t kLdo3At1v8 = 0x40u; /* as Linux sets it */
/* The touchscreen's supply, 2.8 V. The bootloader leaves its voltage at 1.8 V; Linux raises it. */
inline constexpr uint8_t kLdo2Control = 0x11u;
inline constexpr uint8_t kLdo2Voltage = 0x15u;
inline constexpr uint8_t kLdo2At2v8 = 0x8Au, kLdo2At2v8Last = 0x90u; /* all of these are 2.8 V */

inline constexpr uint8_t crc8(const uint8_t *data, size_t len) noexcept {
    uint32_t crc = 0u;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= data[i];
        for (uint32_t bit = 0u; bit < 8u; ++bit)
            crc = ((crc << 1) ^ ((crc & 0x80u) ? 7u : 0u)) & 0xFFu;
    }
    return static_cast<uint8_t>(crc);
}

inline constexpr size_t kLdoWriteBytes = 4u;
inline constexpr size_t kLdoReadBytes = 2u;

inline constexpr void ldo_write_frame(uint8_t reg, uint8_t value, uint8_t out[kLdoWriteBytes]) noexcept {
    const uint8_t covered[3] = {kLdoI2cAddress << 1, static_cast<uint8_t>(reg & 0x3Fu), value};
    out[0] = covered[1];
    out[1] = value;
    out[2] = crc8(covered, sizeof(covered));
    out[3] = 0u;
}

inline constexpr bool ldo_read_valid(uint8_t reg, const uint8_t reply[kLdoReadBytes]) noexcept {
    const uint8_t covered[3] = {(kLdoI2cAddress << 1) | 1u, static_cast<uint8_t>(reg & 0x3Fu), reply[0]};
    return crc8(covered, sizeof(covered)) == reply[1];
}

} // namespace malum::mt6893_sd
