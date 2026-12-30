// SPDX-License-Identifier: MIT
#pragma once
/* Pure, host-testable facts and conversions for mt6893_safety.cpp: temperature sensors, fan, battery gauge, and the
 * calibration that Linux hands over.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/thermal/mediatek/lvts_thermal.c with its MT6893 part by wuer2023,
 * drivers/iio/adc/mt6577_auxadc.c, drivers/iio/adc/mt6359-auxadc.c, drivers/clk/mediatek/clk-mt6893-infra_ao.c, the
 * MT6893 device tree and MediaTek's MT6359 gauge driver, which is not in mainline. Battery and resistor values are
 * the Retroid Pocket 4 Pro's. clock_count() follows lvts_thermal.c. To be rewritten with mt6893_lvts.hpp. */

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_safety {

inline constexpr int32_t kUnknownMc = INT32_MIN; /* temperatures are in thousandths of a degree Celsius */

/* LVTS, the sensors in the chip: controllers of up to four sensors, which Linux sets up and leaves measuring. */
inline constexpr uint64_t kLvtsCpuPhys = 0x11278000ULL;
inline constexpr uint64_t kLvtsSocPhys = 0x1100B000ULL;
inline constexpr uint32_t kLvtsEnable = 0x00u;  /* bits 3:0: sensors being measured */
inline constexpr uint32_t kLvtsScale = 0x54u;   /* one word per sensor, computed by Linux from the fuses */
inline constexpr uint32_t kLvtsReading = 0x90u; /* one word per sensor */
inline constexpr uint32_t kLvtsClock = 0xE4u;
inline constexpr uint32_t kLvtsValid = 1u << 16;
inline constexpr uint32_t kLvtsTimeoutUs = 4000u;

struct LvtsController {
    bool cpu; /* which of the two blocks */
    uint32_t offset, sensors;
};
inline constexpr LvtsController kLvts[] = {
    {true, 0x000u, 2u},  /* the big cores 0 and 1 */
    {true, 0x100u, 2u},  /* 2 and 3 */
    {true, 0x200u, 4u},  /* the little cores */
    {false, 0x000u, 2u}, /* VPU */
    {false, 0x100u, 2u}, /* GPU */
    {false, 0x200u, 2u}, /* infrastructure, camera */
    {false, 0x300u, 3u}, /* modem */
};
inline constexpr uint32_t kSensors = 17u;
inline constexpr uint32_t kGpuSensors = 10u; /* and the next */
inline constexpr uint32_t kCpuSensors = 8u;  /* the first ones; all of them have to work */

/* The one calibration value that is not in the controllers' registers: the temperature at which the chip was measured in
 * the factory, in half degrees of offset. Linux ignores values from 62 on. Not knowing it, take the largest: that gives
 * the hottest reading, never one that is too cool. */
inline constexpr uint32_t kGoldenMax = 61u;
inline constexpr int32_t lvts_mc(uint32_t reading, uint32_t golden) noexcept {
    const auto slope = static_cast<int32_t>((static_cast<int64_t>(reading & 0xFFFFu) * -252500) >> 14);
    return slope + static_cast<int32_t>(golden) * 500 + 252500;
}
inline constexpr bool plausible_mc(int32_t mc) noexcept {
    return mc >= -20000 && mc <= 150000;
}

/* AUXADC channel 0: a 100 kOhm thermistor on the board to ground, 100 kOhm to 1.8 V. 12 bits for 1.5 V. */
inline constexpr uint64_t kAuxadcPhys = 0x11001000ULL;
inline constexpr uint32_t kAuxadcRequest = 0x04u;
inline constexpr uint32_t kAuxadcStatus = 0x10u; /* bit 0: busy */
inline constexpr uint32_t kAuxadcData = 0x14u;
inline constexpr uint32_t kAuxadcReady = 1u << 12;
inline constexpr uint32_t kAuxadcPower = 0x94u;
inline constexpr uint32_t kAuxadcPowerOn = 1u << 14;
inline constexpr uint32_t kAuxadcTimeoutUs = 10000u;

/* Resistance from 0 to 125 degrees, every 5. */
inline constexpr uint32_t kThermistorOhm[] = {357012u, 272500u, 209710u, 162651u, 127080u, 100000u, 79222u,
                                              63167u,  50677u,  40904u,  33195u,  27091u,  22224u,  18323u,
                                              15184u,  12635u,  10566u,  8873u,   7481u,   6337u,   5384u,
                                              4594u,   3934u,   3380u,   2916u,   2522u};
inline constexpr uint32_t kThermistorPoints = sizeof(kThermistorOhm) / sizeof(kThermistorOhm[0]);

/* False outside of 0 to 125 degrees: a broken or shorted thermistor, or a dead converter. */
inline constexpr bool board_mc(uint32_t raw, int32_t &mc) noexcept {
    const uint64_t up = static_cast<uint64_t>(raw & 0xFFFu) * 1500u, all = 1800u * 4096u;
    const auto ohm = static_cast<uint32_t>(up * 100000u / (all - up));
    if (ohm > kThermistorOhm[0] || ohm < kThermistorOhm[kThermistorPoints - 1u]) return false;
    uint32_t i = 1u;
    while (ohm < kThermistorOhm[i])
        ++i;
    const uint32_t cold = kThermistorOhm[i - 1u], hot = kThermistorOhm[i];
    mc = static_cast<int32_t>((i - 1u) * 5000u + (cold - ohm) * 5000u / (cold - hot));
    return true;
}

/* infracfg_ao clock gates: run register, status register (1 = stopped), bit. */
struct Clock {
    uint32_t run, status, bit;
};
inline constexpr Clock kClockLvts = {0x84u, 0x90u, 1u << 10};
inline constexpr Clock kClockAuxadc = {0x8Cu, 0x94u, 1u << 10};

/* The power chip's gauge and converter, behind mt6893_pmic.cpp. */
inline constexpr uint16_t kGaugeLatch = 0x0D0Au;
inline constexpr uint16_t kGaugeLatchRead = 1u << 0;
inline constexpr uint16_t kGaugeLatchClear = 1u << 3;
inline constexpr uint16_t kGaugeLatched = 1u << 15;
inline constexpr uint16_t kGaugeCharge = 0x0D16u; /* low half, then the high one */
inline constexpr uint16_t kGaugeTime = 0x0D38u;   /* low half: stands still if the gauge is off */
inline constexpr uint16_t kGaugeCurrent = 0x0D8Au;
inline constexpr uint16_t kVoltageRequest = 0x1108u;
inline constexpr uint16_t kVoltageData = 0x1088u;
inline constexpr uint16_t kVoltageReady = 1u << 15;

/* Positive while charging. */
inline constexpr int32_t gauge_ma(uint16_t raw) noexcept {
    return static_cast<int32_t>(static_cast<int64_t>(static_cast<int16_t>(raw)) * 610352 / 1000000);
}
/* Between two counter values, which may wrap. */
inline constexpr int32_t gauge_uah(uint32_t from, uint32_t to) noexcept {
    return static_cast<int32_t>(static_cast<int64_t>(static_cast<int32_t>(to - from)) * 85 / 1000);
}
inline constexpr int32_t battery_mv(uint16_t raw) noexcept {
    return static_cast<int32_t>((raw & 0x7FFFu) * 6300u >> 15);
}
inline constexpr bool plausible_mv(int32_t mv) noexcept {
    return mv >= 2500 && mv <= 4800;
}

/* Charge from the voltage without load: percent, every 10, and what the cell and its path lose per ampere. */
inline constexpr int32_t kRestMv[] = {3556, 3658, 3700, 3730, 3761, 3806, 3869, 3945, 4046, 4152, 4333};
inline constexpr int32_t kBatteryMilliohm = 116;
inline constexpr uint32_t battery_percent(int32_t mv, int32_t ma) noexcept {
    const int32_t rest = mv - ma * kBatteryMilliohm / 1000;
    if (rest <= kRestMv[0]) return 0u;
    for (uint32_t i = 1u; i <= 10u; ++i)
        if (rest < kRestMv[i])
            return (i - 1u) * 10u +
                   static_cast<uint32_t>((rest - kRestMv[i - 1u]) * 10 / (kRestMv[i] - kRestMv[i - 1u]));
    return 100u;
}

/* Second charger (SGM41513): only ever switched off. Registers 0x09 and 0x0E would lose what they hold when read.
 * Register facts from SG Micro's SGM41513 data sheet, through our own Linux driver rp4pro-sgm41513.c (GPL-2.0). No code taken. */
inline constexpr uint8_t kCharger2Control = 0x01u;
inline constexpr uint8_t kCharger2On = 1u << 4;
inline constexpr uint8_t kCharger2Converter = 1u << 5; /* gives 5 V to the port */
inline constexpr uint8_t kCharger2Restart = 1u << 6;   /* restarts its watchdog */
inline constexpr uint8_t kCharger2Timer = 0x05u, kCharger2Watchdog = 3u << 4;
inline constexpr uint8_t kCharger2Part = 0x0Bu, kCharger2PartMask = 0x78u;
/* 0 is this device's, 1 the same chip with another start value. */
inline constexpr bool charger2_known(uint8_t part) noexcept {
    return (part & kCharger2PartMask) <= 1u << 3;
}
inline constexpr uint8_t kCharger2Status = 0x08u;
inline constexpr uint8_t kCharger2Charging = 3u << 3; /* 0: not charging */

/* What thermal_handover.py puts on the kernel command line in Linux and loader.c leaves in memory. Little endian. */
inline constexpr uint64_t kHandoverPhys = 0x49102000ULL;
inline constexpr uint64_t kHandoverMagic = 0x444E483339383654ULL; /* "T6893HND" */
inline constexpr uint32_t kHandoverData = 0x10u;                  /* after the magic and the length */
inline constexpr uint32_t kHandoverBytes = 56u;
inline constexpr uint32_t kRecordMagic = 0x4854364Du; /* "M6TH" */
inline constexpr uint16_t kRecordVersion = 1u;
inline constexpr int16_t kRecordUnknown = 0x7FFF;

struct Handover {
    uint32_t golden; /* 0: not known */
    int32_t board_mc;
    int32_t sensor_mc[kSensors]; /* as Linux read them last */
};

inline constexpr uint32_t record_crc(const uint8_t *data, size_t size) noexcept { /* as zlib's */
    uint32_t crc = ~0u;
    for (size_t i = 0u; i < size; ++i) {
        crc ^= data[i];
        for (uint32_t bit = 0u; bit < 8u; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return ~crc;
}

/* Null, or why the record is not used. `out` then has nothing known in it. */
inline const char *read_handover(const uint8_t *r, uint64_t size, Handover &out) noexcept {
    const auto u16 = [r](uint32_t at) { return static_cast<uint16_t>(r[at] | r[at + 1u] << 8); };
    const auto u32 = [u16](uint32_t at) { return u16(at) | static_cast<uint32_t>(u16(at + 2u)) << 16; };
    const auto mc = [u16](uint32_t at) {
        const auto tenths = static_cast<int16_t>(u16(at));
        return tenths == kRecordUnknown ? kUnknownMc : tenths * 100;
    };
    out.golden = 0u;
    out.board_mc = kUnknownMc;
    for (int32_t &t : out.sensor_mc)
        t = kUnknownMc;
    if (size == 0u) return "Linux passed none";
    if (size != kHandoverBytes || u32(0u) != kRecordMagic || u16(4u) != kRecordVersion ||
        u16(6u) != kHandoverBytes || r[9] != kSensors)
        return "unknown format";
    if (record_crc(r, kHandoverBytes - 4u) != u32(kHandoverBytes - 4u)) return "wrong checksum";
    if (r[8] == 0u || r[8] > kGoldenMax) return "the value is out of range";
    out.golden = r[8];
    out.board_mc = mc(10u);
    for (uint32_t i = 0u; i < kSensors; ++i)
        out.sensor_mc[i] = mc(12u + 2u * i);
    return nullptr;
}

/* The chip's fuse values, if the first bootloader started loader.c without Linux in between: behind the record above, its
 * property /chosen/atag,devinfo as it is (boards/experimental/retroid-pocket-4-pro/boot/fuses.h). A count of words, then the words. */
inline constexpr uint32_t kFusesAt = 0x100u; /* magic, length, CRC-32 */
inline constexpr uint32_t kFusesData = 0x110u;
inline constexpr uint64_t kFusesMagic = 0x5355463339383654ULL; /* "T6893FUS" */
inline constexpr uint32_t kFusesMaxBytes = 0x400u;
inline constexpr uint32_t kControllers = sizeof(kLvts) / sizeof(kLvts[0]);

/* The sensors' values are 22 of the words, 116 to 119 and 190 to 207, here seen as one row of bytes. */
inline constexpr uint32_t kFuseWordsMin = 208u;
inline constexpr uint32_t fuse_byte(uint32_t at) noexcept { /* in the property */
    const uint32_t word = at < 16u ? 116u + at / 4u : 190u + (at - 16u) / 4u;
    return 4u * (1u + word) + at % 4u;
}
/* A controller's oscillator count: its three bytes, the lowest first, lie between the sensors' values. */
inline constexpr uint8_t kFuseClock[kControllers][3] = {
    {0x54u, 0x55u, 0x56u}, {0x0Fu, 0x0Bu, 0x07u}, {0x1Bu, 0x17u, 0x13u}, {0x27u, 0x23u, 0x1Fu},
    {0x33u, 0x2Fu, 0x2Bu}, {0x3Fu, 0x3Bu, 0x37u}, {0x4Bu, 0x47u, 0x43u}};
/* What a chip without values gets from Linux, and so the usual size. Far from it, the words are not what they should be. */
inline constexpr uint32_t kUsualGain = 35000u;
inline constexpr uint32_t kUsualClock = 2750u;
inline constexpr bool near_usual(uint32_t value, uint32_t usual) noexcept {
    return value > usual - usual / 4u && value < usual + usual / 4u;
}

/* For the CPU's voltages, words 50 to 63. mt6893_voltage.hpp judges them. */
inline constexpr uint32_t kFuseCpuWord = 50u, kFuseCpuWords = 14u;

struct Fuses {
    uint32_t cpu[kFuseCpuWords];
    uint32_t golden;
    uint32_t chip; /* which class of the MT6893: word 30 */
    uint32_t gain[kSensors];
    uint32_t clock[kControllers];
};

/* Null, or why they are not used. */
inline const char *read_fuses(const uint8_t *p, uint32_t size, uint32_t crc, Fuses &out) noexcept {
    out = {};
    if (size < 4u * (1u + kFuseWordsMin) || size > kFusesMaxBytes) return "wrong length";
    if (record_crc(p, size) != crc) return "wrong checksum";
    if ((p[0] | static_cast<uint32_t>(p[1]) << 8) < kFuseWordsMin || p[2] != 0u || p[3] != 0u)
        return "wrong count";
    const auto three = [p](uint32_t a, uint32_t b, uint32_t c) {
        return p[fuse_byte(a)] | static_cast<uint32_t>(p[fuse_byte(b)]) << 8 |
               static_cast<uint32_t>(p[fuse_byte(c)]) << 16;
    };
    Fuses f = {};
    f.golden = p[fuse_byte(3u)];
    const auto word = [p](uint32_t n) {
        const uint8_t *const w = p + 4u * (1u + n);
        return w[0] | static_cast<uint32_t>(w[1]) << 8 | static_cast<uint32_t>(w[2]) << 16 |
               static_cast<uint32_t>(w[3]) << 24;
    };
    f.chip = word(30u);
    for (uint32_t i = 0u; i < kFuseCpuWords; ++i)
        f.cpu[i] = word(kFuseCpuWord + i);
    if (f.golden == 0u || f.golden > kGoldenMax) return "the temperature is out of range";
    for (uint32_t i = 0u; i < kSensors; ++i) {
        f.gain[i] = three(4u + 4u * i, 5u + 4u * i, 6u + 4u * i);
        if (!near_usual(f.gain[i], kUsualGain)) return "a sensor's value is out of range";
    }
    for (uint32_t i = 0u; i < kControllers; ++i) {
        f.clock[i] = three(kFuseClock[i][0], kFuseClock[i][1], kFuseClock[i][2]);
        if (!near_usual(f.clock[i], kUsualClock)) return "a controller's value is out of range";
    }
    out = f;
    return nullptr;
}

/* The count that the controller measures now is used unless it is more than 6.1 % from the factory's. */
inline constexpr uint32_t clock_count(uint32_t measured, uint32_t factory) noexcept {
    const uint32_t high = measured > factory ? measured : factory,
                   low = measured > factory ? factory : measured;
    return low == 0u || static_cast<uint64_t>(high) * 1000u / low > 1061u ? factory : measured;
}

} // namespace malum::mt6893_safety
