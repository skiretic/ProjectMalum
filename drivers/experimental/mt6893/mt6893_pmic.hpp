// SPDX-License-Identifier: MIT
#pragma once
/* The MT6359 power chip behind the MT6893's "pwrap" (mt6893_pmic.cpp): the only way to it, for every driver that needs
 * it. A Session holds the interface from its constructor to its destructor; a thread must not open a second one.
 *
 * Register numbers of the chip from Linux (GPL-2.0): include/linux/mfd/mt6359p/registers.h,
 * include/linux/mfd/mt6359/registers.h. No code taken. Each driver's list has its own sources, in that driver. */

#include <stdint.h>

namespace malum::mt6893_pmic {

/* Everything that may be written, by owner. The other regulators, the charger detection and the power hold bit live in the
 * same chip, and it feeds the processors and the memory: add to these lists with care.
 *
 * This is not every power chip register that the kext writes. The GPU's driver also writes the MT6315 no. 7, over SPMI
 * and past this class: 0x1440 (switches) and 0x1449 (voltage), in pmic_change() of mt6893_gpu_power.hpp, with a list of
 * its own there. Bit 2 of 0x1440 is the supply of the Cortex-A55 cores. */

/* mt6893_safety.cpp: the gauge's read latch, and the request for a battery voltage sample. */
inline constexpr bool safety_write(uint16_t reg, uint16_t mask, uint16_t) noexcept {
    return (reg == 0x0D0Au && (mask & ~0x0009u) == 0u) || (reg == 0x1108u && mask == 0x0001u);
}

/* mt6893_gpu_power.hpp: voltage and switch of vsram_others, which supplies the GPU's memories. */
inline constexpr bool gpu_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return (reg == 0x1B48u && mask == 0x007Fu && value == 0x0028u) || /* 750 mV and nothing else */
           (reg == 0x1F08u && mask == 0x0001u && value == 0x0001u);   /* on, never off */
}

/* mt6893_radio_power.hpp: the four supplies of Wi-Fi and Bluetooth. Their set and clear registers act on the written
 * ones, so they take only whole words: a read-modify-write would act on the bits that were read, too. */
inline constexpr bool radio_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    const bool whole = mask == 0xFFFFu;
    switch (reg) {
    case 0x1C2Eu: /* VCN18 */
    case 0x1C1Cu: /* VCN13: on or off, and low power allowed */
        return mask == 1u || (mask == 2u && value == 2u);
    case 0x1C36u: /* VCN18: enable set, mode clear */
    case 0x1C3Eu:
    case 0x1C24u: /* VCN13: the same */
    case 0x1C2Cu:
        return whole && value == 0x00F0u;
    case 0x202Eu: /* VCN13: 1.3 V */
        return mask == 0x0F0Fu && value == 0x0400u;
    case 0x1BE2u: /* VCN33_1 */
    case 0x1C08u: /* VCN33_2: only low power not allowed; the hardware switches them */
        return mask == 2u && value == 0u;
    case 0x1BEAu: /* VCN33_1: enable set, enable clear, mode clear */
    case 0x1BECu:
    case 0x1BF2u:
        return whole && value == 0x0060u;
    case 0x1C10u: /* VCN33_2: the same */
    case 0x1C12u:
    case 0x1C18u:
        return whole && value == 0x0040u;
    case 0x1F98u: /* VCN33_1 and VCN33_2: 3.3 V */
    case 0x1F9Cu:
        return mask == 0x0F00u && value == 0x0D00u;
    default:
        return false;
    }
}

/* One field of a register. `Only`: it takes this value and is written as a whole, so that no part of it can be left at something
 * else. `Free`: its bits are switches, each may be 0 or 1. Registers that are written as a whole have a mask of 0xFFFF. */
struct Field {
    enum Kind : uint8_t { Only, Free };
    uint16_t reg, bits;
    Kind kind;
    uint16_t value = 0u;
};
/* Every bit of `mask` belongs to a field of that register, and each field gets what it may get. */
template <uint32_t n>
inline constexpr bool fields_allow(const Field (&fields)[n], uint16_t reg, uint16_t mask,
                                   uint16_t value) noexcept {
    uint16_t left = mask;
    for (const Field &f : fields) {
        if (f.reg != reg || (mask & f.bits) == 0u) continue;
        if (f.kind == Field::Only && ((mask & f.bits) != f.bits || (value & f.bits) != f.value)) return false;
        left = static_cast<uint16_t>(left & ~f.bits);
    }
    return left == 0u && mask != 0u;
}

/* mt6893_audio_codec.hpp and mt6893_audio_capture.hpp: the audio codec. mt6893_audio_jack.hpp has a list of its own. A field that has only one safe value takes only that. */
inline constexpr bool audio_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    const bool whole = mask == 0xFFFFu;
    const auto within = [mask](uint16_t bits) { return (mask & ~bits) == 0; };
    switch (reg) {
    case 0x0032u: /* the pins to the application processor: Schmitt inputs, 4 mA */
        return mask == 0x3FF0u && value == 0x3FF0u;
    case 0x003Cu:
    case 0x003Eu:
        return whole && value == 0x8888u;
    case 0x0040u:
        return mask == 0x00FFu && value == 0x0088u;
    case 0x0088u: /* data pins as inputs */
        return (mask == 0x0E00u || mask == 0xE000u) && value == 0u;
    case 0x008Eu:
        return mask == 0x0003u && value == 0u;
    case 0x00DAu: /* pin functions: set, clear, set, clear */
        return whole && value == 0x0249u;
    case 0x00DCu:
        return whole && (value == 0x0FFEu || value == 0x0FF8u);
    case 0x00E0u:
        return whole && (value == 0x0001u || value == 0x0200u);
    case 0x00E2u:
        return whole && (value == 0x0006u || value == 0x0E00u);
    case 0x00E6u:
        return whole && value == 0x0009u;
    case 0x00E8u:
        return whole && value == 0x003Fu;
    case 0x07A8u: /* crystal clock for audio. The other bits are other chips' clocks. */
        return mask == 0x2000u;
    case 0x1C9Au: /* VAUD18: on, never off */
        return mask == 1u && value == 1u;
    case 0x230Cu: /* clock gates of the codec */
        return within(0x0066u);
    case 0x2388u: /* digital part, downlink filter */
    case 0x238Au:
        return mask == 1u;
    case 0x238Eu: /* uplink filter, never the digital microphone */
        return mask == 1u || (mask == 2u && value == 0u);
    case 0x2394u: /* no test tone */
        return mask == 3u && value == 0u;
    case 0x2396u: /* power of the digital part */
        return within(0x00FDu);
    case 0x239Au: /* scrambler */
        return whole && (value == 0xCBA0u || value == 0xCBA1u);
    case 0x239Eu: /* modulator */
        return mask == 2u || (mask == 0xFFFDu && (value == 0u || value == 1u || value == 4u || value == 9u));
    case 0x23CAu: /* sender to the application processor */
        return whole && value == 0x0210u;
    case 0x23E0u:
        return mask == 0xFFF7u && (value == 0x2060u || value == 0x2061u || value == 0x2062u);
    case 0x23E2u:
        return whole && value == 0x0100u;
    case 0x23E4u: /* phases of the lanes, and the test pattern */
        return whole && (value & 0x7Fu) <= 42u && (value >> 8 & 0x7Fu) <= 42u;
    case 0x23E8u:
        return mask == 0xFF00u && (value == 0x3000u || value == 0x3800u || value == 0x3900u);
    case 0x23FAu:
        return mask == 0x000Fu && value == 0u;
    case 0x2508u: /* the microphone's preamp and converter: only the built-in microphone, 24 dB */
        return mask == 0x0001u || mask == 0x0002u || mask == 0x0004u || mask == 0x1000u ||
               (mask == 0x00C0u && value == 0x0040u) || (mask == 0x6000u && value == 0x4000u) ||
               (mask == 0x0700u && value == 0x0400u);
    case 0x2512u: /* the converter's clock */
        return mask == 0x0001u || ((mask == 0x0018u || mask == 0x0006u) && value == 0u) ||
               (mask == 0x0060u && (value == 0u || value == 0x0020u));
    case 0x2524u:
        return whole && value == 0x0004u;
    case 0x2526u: /* the microphone's supply, 1.9 V */
        return mask == 0x0001u || (whole && (value == 0u || value == 0x0020u));
    case 0x24DEu: /* charge pump */
        return whole && (value == 0xC800u || value == 0xC801u);
    case 0x2536u:
        return mask == 1u || (mask == 2u && value == 0u);
    case 0x2588u: /* headphone buffer: core, DACs, inputs */
        return (whole && (value == 0x3000u || value == 0x30C0u || value == 0x30F0u || value == 0x30FFu ||
                          value == 0x32FFu || value == 0x3AFFu)) ||
               (mask == 0x3000u && value == 0x3000u) || (mask == 0x0F00u && value == 0u);
    case 0x258Au: /* its output stages */
        return whole &&
               ((value & 0x88FFu) == 0x00FFu || value == 0u || value == 0x000Cu || value == 0x003Cu ||
                value == 0x00FCu || value == 0x77CFu || value == 0x77C3u || value == 0x7703u);
    case 0x258Cu: /* pull-down, reference */
        return mask == 0x7000u || mask == 0x0100u || (whole && value == 0xF133u);
    case 0x2590u:
        return whole && value == 0u;
    case 0x259Au: /* common mode */
        return whole && ((value & 0x0FFFu) == 0x0200u || value == 0x0C00u || value == 0x0E00u ||
                         value == 0x0E01u || value == 0x0C01u || value == 0x0201u);
    case 0x259Cu:
        return whole && (value == 0u || value == 0x0087u);
    case 0x259Eu:
        return mask == 0x0380u && value == 0x0080u;
    case 0x25A0u:
        return (mask == 0x00C3u && value == 0u) || mask == 0x0100u;
    case 0x25A2u:
        return within(0x0011u);
    case 0x25A4u: /* the codec's own regulators */
        return within(0x0015u);
    case 0x2608u:
        return whole && value == 0u;
    case 0x260Cu: { /* gain of the headphone buffer, which also feeds the speaker amplifiers. It counts backwards: 0 is
                     * +8 dB, 18 is -10 dB, 30 is -22 dB, 31 is off. Louder than 18: see below. */
        const uint32_t left = value & 31u;
        return (whole || mask == 0x0F9Fu) && left >= 18u && value == (left << 7 | left);
    }
    default:
        return false;
    }
}

/* The headphone buffer between -9 and -1 dB, which audio_write() forbids: only after allow_loud_headphones(). */
inline constexpr bool loud_headphones_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    const uint32_t left = value & 31u;
    return reg == 0x260Cu && mask == 0x0F9Fu && left >= 9u && left < 18u && value == (left << 7 | left);
}
/* False, and not allowed, unless the speakers' amplifiers are locked off. Whoever locks them reads them back as off before calling this. */
bool allow_loud_headphones() noexcept;
/* Takes that back, and gives the amplifiers free again if only hold_amplifiers() had locked them. False, and they stay locked, unless the
 * buffer reads -10 dB or less. */
bool end_loud_headphones() noexcept;

/* The same between -9 and -3 dB, for the speakers in macOS: only after allow_loud_speakers(). */
inline constexpr bool loud_speakers_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return loud_headphones_write(reg, mask, value) && (value & 31u) >= 11u;
}
/* Once, by the audio driver, and never in its hands-on tests. */
void allow_loud_speakers() noexcept;

/* mt6359_plug.hpp: the plug detection. By address. */
inline constexpr Field kJackFields[] = {
    {0x2320u, 0x0002u, Field::Free},          /* its reset, none of the others */
    {0x2334u, 0xFFFFu, Field::Only, 0x0060u}, /* writing 1 clears: only the detection's own two interrupts */
    {0x24E2u, 0x0001u, Field::Only, 0x0001u},
    /* The voltage on the contact. Bit 0 would supply a headset's microphone: it has no line here. */
    {0x2528u, 0x0004u, Field::Only, 0x0004u},
    {0x2528u, 0x0070u, Field::Only},
    {0x2528u, 0x3000u, Field::Only, 0x3000u},
    {0x252Cu, 0x000Fu, Field::Only, 0x000Fu},
    {0x252Cu, 0x0080u, Field::Only, 0x0080u},
    {0x252Cu, 0x0800u, Field::Only},
    {0x252Cu, 0x1000u, Field::Only},
    {0x252Eu, 0xFFFFu, Field::Only},
    {0x2530u, 0x0004u, Field::Only, 0x0004u},
    {0x2532u, 0x0003u, Field::Only, 0x0003u},
    {0x2532u, 0x0100u, Field::Only, 0x0100u},
    {0x268Au, 0x0042u,
     Field::Free}, /* on, and the state machine's reset. Kind of the plug and water: stay off */
    {0x268Au, 0x0001u, Field::Only},
    {0x268Au, 0x0400u, Field::Only},
    {0x268Au, 0x1000u, Field::Only},
    {0x268Cu, 0xFFFFu, Field::Only, 0x0067u},
    {0x268Eu, 0xFFFFu, Field::Only, 0x04FFu},
    {0x2690u, 0xFFFFu, Field::Only, 0x04FFu},
    {0x2692u, 0xFFFFu, Field::Only, 0x81F0u},
    {0x2694u, 0xFFFFu, Field::Only, 0x0041u},
    {0x2698u, 0xFFFFu, Field::Only, 0x0800u},
    {0x269Au, 0xFFFFu, Field::Only, 0x0800u},
    {0x269Eu, 0xFFFFu, Field::Only, 0x0020u},
    {0x26A0u, 0xFFFFu, Field::Only, 0x0044u},
    {0x26A4u, 0x000Fu, Field::Only, 0x0005u},
    {0x26A4u, 0x00F0u, Field::Only, 0x0030u},
    {0x26A4u, 0xF000u, Field::Only, 0x5000u},
    {0x26A6u, 0xFFFFu, Field::Only, 0x000Eu},
    {0x26ACu, 0x0500u, Field::Free}, /* acknowledge */
    {0x26ACu, 0x7000u, Field::Only, 0x1000u},
    {0x26AEu, 0xFFFFu, Field::Only, 0x0027u},
    {0x26B0u, 0xFFFFu, Field::Only, 0x0100u},
};
inline constexpr bool jack_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return fields_allow(kJackFields, reg, mask, value);
}

/* mt6893_usb_phy.hpp: the supplies of the USB PHY, on, never off. */
inline constexpr bool usb_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return (reg == 0x1D08u || reg == 0x1C64u || reg == 0x1C40u) && mask == 1u && value == 1u;
}

inline constexpr bool write_allowed(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return mask != 0u && (value & ~mask) == 0u &&
           (safety_write(reg, mask, value) || gpu_write(reg, mask, value) || radio_write(reg, mask, value) ||
            audio_write(reg, mask, value) || jack_write(reg, mask, value) || usb_write(reg, mask, value));
}

class Session {
  public:
    static constexpr uint32_t kForever = ~0u;
    explicit Session(uint32_t wait_ms = kForever) noexcept;
    ~Session() noexcept;
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    bool ready() const noexcept { return ready_; }
    bool read(uint16_t reg, uint16_t &value) noexcept;
    /* Changes only the bits of `mask`. */
    bool update(uint16_t reg, uint16_t mask, uint16_t value) noexcept;
    /* The same, but nothing is written unless the register still reads as `expected`: a wrong answer from the chip
     * must not become the other bits of a regulator's register. */
    bool update_from(uint16_t expected, uint16_t reg, uint16_t mask, uint16_t value) noexcept;

  private:
    bool change(const uint16_t *expected, uint16_t reg, uint16_t mask, uint16_t value) noexcept;
    bool held_ = false, ready_ = false;
};

} // namespace malum::mt6893_pmic
