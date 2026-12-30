// SPDX-License-Identifier: MIT
#pragma once
/* Registers of the MT6893's audio front end (AFE), with the clocks, the power domain and the pins that belong
 * to it, and the limits of what may be written to the AFE. Without anything of the kernel.
 *
 * Hardware facts of the front end from Linux (GPL-2.0): sound/soc/mediatek/mt8192/mt8192-reg.h and mt8192-afe-pcm.c;
 * of its clocks and pins: drivers/clk/mediatek/clk-mt6893-topckgen.c, clk-mt6893-infra_ao.c,
 * drivers/pinctrl/mediatek/pinctrl-mt6893.c; of the power domain: drivers/pmdomain/mediatek/mtk-pm-domains.c and
 * mt6893-pm-domains.h, include/linux/soc/mediatek/infracfg.h; the domain's registers and order also in Arm Trusted
 * Firmware (BSD-3-Clause): plat/mediatek/mt8192/drivers/spm/mt_spm_reg.h, plat/mediatek/drivers/mtcmos/mtcmos.c. The
 * gains named Android's are the vendor's settings. No code taken. */

#include <stdint.h>

namespace malum::mt6893_audio {

enum class Block : uint32_t { Afe, Topckgen, Infra, Spm, Gpio, Pads };
inline constexpr uint32_t kBlocks = 6u;
struct BlockInfo {
    uint64_t phys;
    uint32_t bytes;
};
inline constexpr BlockInfo kBlockInfo[kBlocks] = {{0x11210000u, 0x2000u}, {0x10000000u, 0x1000u},
                                                  {0x10001000u, 0x1000u}, {0x10006000u, 0x1000u},
                                                  {0x10005000u, 0x1000u}, {0x11F30000u, 0x1000u}};

/* AFE. */
inline constexpr uint32_t kAfeGates = 0x000u; /* a 1 stops the clock */
inline constexpr uint32_t kGateAfe = 1u << 2, kGateDownlink = 3u << 25;
inline constexpr uint32_t kAfeStreams = 0x010u;
inline constexpr uint32_t kAfeOn = 1u << 0, kDl1On = 1u << 4;
inline constexpr uint32_t kO3Sources = 0x02Cu, kO4Sources = 0x030u, kO3Sources2 = 0x90Cu,
                          kO4Sources2 = 0x910u;
inline constexpr uint32_t kAllConnections24 = 0x048u, kAllConnections24b = 0x994u, kConnectionMode = 0x8CCu;
inline constexpr uint32_t kDl1Format = 0x04Cu;
inline constexpr uint32_t kDl1FormatMask = 0x0F000113u, kDl1FormatValue = 10u << 24; /* 48 kHz, stereo */
/* The ring has 24 bits at the top of a 32-bit word. Two settings fit: 24 bits at the top, or a 32-bit sample. Which one
 * DL1 plays: Linux uses the second, and that is heard. With the first nothing is. */
inline constexpr uint32_t kDl1WordTop = 0x11u, kDl1Word32 = 0x02u;
inline constexpr uint32_t kDl1StartHigh = 0x050u, kDl1Start = 0x054u, kDl1EndHigh = 0x060u, kDl1End = 0x064u;
inline constexpr uint32_t kDl1Position = 0x05Cu;
inline constexpr uint32_t kDownlink = 0x108u,
                          kDownlinkValue = 0x83001802u; /* 48 kHz, gain stage active, off */
inline constexpr uint32_t kGain = 0x10Cu;               /* bits 31:16, 65536 would be 0 dB */
inline constexpr uint32_t kAdda = 0x124u, kPredistortion1 = 0x260u, kPredistortion2 = 0x264u;
inline constexpr uint32_t kModulator = 0xC50u, kModulatorRestart = 0xC74u;
inline constexpr uint32_t kModulatorMask = 1u << 28 | 0x3Fu, kModulatorValue = 0x1Du;
/* Recording: ADDA left -> O21, O22 -> VUL12 -> memory. The one microphone is on both channels. */
inline constexpr uint32_t kGateUplink = 1u << 24, kVul12On = 1u << 31;
inline constexpr uint32_t kVul12Format = 0x374u,
                          kVul12FormatMask = 0x0F000913u; /* as DL1's; bit 11: four channels */
inline constexpr uint32_t kVul12StartHigh = 0x378u, kVul12Start = 0x37Cu, kVul12EndHigh = 0x388u,
                          kVul12End = 0x38Cu, kVul12Position = 0x384u;
inline constexpr uint32_t kO21Sources = 0x470u, kO22Sources = 0x474u, kFromMicrophone = 1u << 3;
inline constexpr uint32_t kUplink = 0x114u, kUplinkValue = 0x00060400u; /* 48 kHz, filter on, off */
inline constexpr uint32_t kDigitalMicrophone1 = 0x120u, kDigitalMicrophone2 = 0xE20u; /* bit 0 */
struct AfeWrite {
    uint32_t reg, value;
};
inline constexpr AfeWrite kUplinkFilter[] = {/* high-pass, 35 Hz */
                                             {0x290u, 0u},
                                             {0x294u, 0x00003FB8u},
                                             {0x298u, 0x3FB80000u},
                                             {0x29Cu, 0x3FB80000u},
                                             {0x2A0u, 0x0000C048u}};
/* The link's receiver: FIFO, protocol, and how the two lanes are aligned (mt6893_microphone.hpp measures it). */
inline constexpr uint32_t kReceiver = 0xE40u, kReceiverOff = 0x38u, kReceiverOn = 0x39u;
inline constexpr uint32_t kLink = 0xE00u, kLinkProtocol2 = 0x00010000u, kLinkCalibrated = 1u << 31;
inline constexpr uint32_t kLinkDelay = 0xE28u, kLinkDelayMask = 0xF100u;
inline constexpr uint32_t kPhaseMeter = 0x32Cu, kPhaseCounts = 0x330u; /* topckgen */
inline constexpr uint32_t kPhaseMeterSetup = 4u, kPhaseMeterRun = 1u, kPhaseLane0 = 1u << 28,
                          kPhaseLane1 = 1u << 29;

inline constexpr uint32_t kAfeState = 0x2ECu, kIrqEnable = 0x3A0u, kIrqClear = 0x3A8u;

/* The hard limit of the sound, behind all software: it also holds for a buffer that repeats. The field's usual value is
 * 0xF74F, which the speakers do not stand for long. */
inline constexpr uint32_t kGainFieldMax = 8000u;
/* -0.3 dB, stock Android's. Only for headphones, while no amplifier can go on: mt6893_audio_path.hpp, top(). */
inline constexpr uint32_t kGainFieldLoud = 63311u;
inline constexpr bool afe_write_loud(uint32_t reg, uint32_t value) noexcept {
    return reg == kGain && (value & 0xFFFFu) == 0u && (value >> 16) <= kGainFieldLoud;
}

/* The speakers in macOS, with full-scale samples and the headphone buffer at kGainSpeakers, -3 dB: -3.3 dB at the
 * amplifiers' input, the loudest they get. By ear -10.3 dB is clean, but a little quiet, -3.3 dB has done no harm in
 * hours of use, and at +3.7 dB, Android's, they rattle. */
inline constexpr uint32_t kGainFieldSpeakers = 63311u;
inline constexpr bool afe_write_speakers(uint32_t reg, uint32_t value) noexcept {
    return reg == kGain && (value & 0xFFFFu) == 0u && (value >> 16) <= kGainFieldSpeakers;
}

/* The headphone buffer of the MT6359, behind the field: 0x260C, left 4:0, right 11:7, counted backwards in dB. 8 would be 0 dB, 31 is
 * off. mt6893_pmic.hpp has the limits. */
inline constexpr uint16_t kCodecGain = 0x260Cu, kCodecGainMask = 0x0F9Fu;
inline constexpr uint32_t kGainInUse = 18u;
inline constexpr uint32_t kGainLoud =
    9u; /* -1 dB, stock Android's for a headset. Never while an amplifier can go on. */
inline constexpr uint32_t kGainSpeakers =
    11u; /* -3 dB, only for the speakers in macOS. Headphones never get it. */

/* Only for the hands-on test of the speakers: how far the field may go in each of its parts. With full-scale samples and the headphone
 * buffer at -10 dB that is -28.3, -22.2 and -16.0 dB at the amplifiers' input. */
inline constexpr uint32_t kTestWalls[] = {kGainFieldMax, 16000u, 32768u};
inline constexpr bool afe_write_test(uint32_t reg, uint32_t value, uint32_t wall) noexcept {
    bool known = false;
    for (const uint32_t w : kTestWalls)
        known = known || w == wall;
    return known && reg == kGain && (value & 0xFFFFu) == 0u && (value >> 16) <= wall;
}

/* All the gains between a sample and the output of the headphone buffer, on which the amplifiers hang, in tenths of a dB below full
 * scale: `peak` of 65536, the gain field, the buffer's step. They add up: 8000 of 65536 in the samples and in the field, too, is -46.6 dB
 * and cannot be heard. Up to 0.2 dB off. */
inline constexpr uint32_t kSilentTenths = 999u;
inline constexpr uint32_t tenths_below(uint64_t part, uint64_t full) noexcept {
    uint32_t tenths = 0u;
    for (uint64_t x = full << 16, y = part << 16; x > y && tenths < kSilentTenths; ++tenths)
        x -= x * 7502u / 655360u; /* a tenth of a dB */
    return tenths;
}
inline constexpr uint32_t tenths_at_amplifiers(uint32_t peak, uint32_t field, uint32_t step) noexcept {
    const uint32_t digital = tenths_below(uint64_t{peak} * field, uint64_t{1} << 32);
    return digital >= kSilentTenths || step < 8u ? kSilentTenths : digital + (step - 8u) * 10u;
}

/* What the driver may write to the AFE. Everything else is a mistake in the driver. */
inline constexpr bool afe_write_allowed(uint32_t reg, uint32_t value) noexcept {
    switch (reg) {
    case kGain:
        return (value & 0xFFFFu) == 0u && (value >> 16) <= kGainFieldMax;
    case kDownlink: /* without its gain stage the limit above would not count */
        return value == kDownlinkValue || value == (kDownlinkValue | 1u);
    case kO3Sources:
        return value == 1u << 5;
    case kO4Sources:
        return value == 1u << 6;
    case kO3Sources2:
    case kO4Sources2:
    case kPredistortion1:
    case kPredistortion2:
    case kIrqEnable:
        return value == 0u;
    case kDl1StartHigh:
    case kDl1EndHigh:
    case kVul12StartHigh:
    case kVul12EndHigh:
        return value < 4u;
    case kO21Sources:
    case kO22Sources:
        return value == kFromMicrophone;
    case kUplink:
        return value == kUplinkValue || value == (kUplinkValue | 1u);
    case kLink:
        return (value & ~kLinkCalibrated) == kLinkProtocol2;
    case kDigitalMicrophone1:
    case kDigitalMicrophone2:
        return (value & 1u) == 0u;
    case kAfeGates:
    case kAfeStreams:
    case kAllConnections24:
    case kAllConnections24b:
    case kConnectionMode:
    case kDl1Format:
    case kDl1Start:
    case kDl1End:
    case kAdda:
    case kModulator:
    case kModulatorRestart:
    case kIrqClear:
    case kVul12Format:
    case kVul12Start:
    case kVul12End:
        return true;
    case kReceiver: /* its FIFO on or off, nothing else */
        return (value & 0xFFu) == kReceiverOff || (value & 0xFFu) == kReceiverOn;
    case kLinkDelay: /* by no cycle, or by some, and for which lane */
        return (value & kLinkDelayMask) != 0x0100u;
    default:
        for (const AfeWrite &w : kUplinkFilter)
            if (w.reg == reg) return value == w.value;
        return false;
    }
}

/* infracfg_ao clock gates: set stops, a 1 in the state means stopped. */
struct ClockGate {
    uint32_t run, state, bit;
};
inline constexpr ClockGate kAudioGates[] = {{0x8Cu, 0x94u, 1u << 25},
                                            {0xA8u, 0xACu, 1u << 4}}; /* bus, 26 MHz */

/* topckgen multiplexers, both on the 26 MHz crystal: clear the input and the gate, then an update strobe. */
struct ClockMux {
    uint32_t state, set, clear, mask, gate, update_bit;
};
inline constexpr uint32_t kMuxUpdate = 0x008u;
inline constexpr ClockMux kAudioSel = {0x080u, 0x084u, 0x088u, 3u << 24, 1u << 31, 1u << 0};
inline constexpr ClockMux kAudioMuxes[] = {{0x090u, 0x094u, 0x098u, 3u << 0, 1u << 7, 1u << 1}, kAudioSel};

/* The power domain. Touching the AFE while it is off may hang the bus. */
inline constexpr uint32_t kDomainState1 = 0x16Cu, kDomainState2 = 0x170u, kDomainOn = 1u << 21;
inline constexpr uint32_t kDomainControl = 0x354u;
inline constexpr uint32_t kDomainMemoryOff = 1u << 8, kDomainMemoryState = 1u << 12;
inline constexpr uint32_t kBusProtection = 0x724u, kBusProtectionClear = 0x718u, kAudioProtected = 1u << 4;
/* Its control register, as Linux switches it on: power, second power, clock no longer stopped, no longer isolated, out of
 * reset. The register reads kDomainRunning while Linux plays. */
inline constexpr uint32_t kDomainReset = 1u << 0, kDomainIsolated = 1u << 1, kDomainPower = 1u << 2,
                          kDomainPower2 = 1u << 3, kDomainClockOff = 1u << 4;
inline constexpr uint32_t kDomainRunning = kDomainReset | kDomainPower | kDomainPower2;
inline constexpr uint32_t kSpmUnlock = 0x000u, kSpmUnlockValue = 0xB16u << 16 | 1u;

/* Pins 214 to 219 of the link to the power chip: clock, sync, two lanes out, two lanes in. Function 1; set and clear
 * registers at +4, +8. `pull_bits`: which of them are pulled down while they are off. */
struct Pins {
    uint32_t mode_reg, mode_mask, mode_value, direction_bits, pad_bits, pull_bits;
};
inline constexpr Pins kClockPins = {0x4A0u,   0xFFu << 24,       0x11u << 24,
                                    3u << 22, 1u << 0 | 1u << 9, 1u << 0 | 1u << 9};
inline constexpr Pins kDataPins = {0x4B0u, 0xFFu, 0x11u, 3u << 24, 1u << 4 | 1u << 5, 1u << 4 | 1u << 5};
inline constexpr Pins kMicrophonePins = {0x4B0u, 0xFF00u, 0x1100u, 3u << 26, 1u << 1 | 1u << 2, 1u << 1};
inline constexpr uint32_t kPinSet = 4u, kPinClear = 8u, kPinDirection = 0x060u;
inline constexpr uint32_t kPadInput = 0x050u, kPadDown = 0x070u, kPadUp = 0x090u, kPadSchmitt = 0x0F0u;

} // namespace malum::mt6893_audio
