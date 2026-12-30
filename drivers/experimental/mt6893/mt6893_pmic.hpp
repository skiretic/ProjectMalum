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

/* The audio codec: mt6359_playback.hpp and mt6893_microphone.hpp. By address. Registers with more than one whole value, and those
 * whose fields depend on each other, are in audio_write(). */
inline constexpr Field kAudioFields[] = {
    {0x0032u, 0x3FF0u, Field::Only,
     0x3FF0u}, /* the pins to the application processor: Schmitt inputs, 4 mA */
    {0x003Cu, 0xFFFFu, Field::Only, 0x8888u},
    {0x003Eu, 0xFFFFu, Field::Only, 0x8888u},
    {0x0040u, 0x00FFu, Field::Only, 0x0088u},
    {0x0088u, 0x0E00u, Field::Only}, /* their directions: inputs. Playback's three, then recording's five */
    {0x0088u, 0xE000u, Field::Only},
    {0x008Eu, 0x0003u, Field::Only},
    {0x07A8u, 0x2000u, Field::Free}, /* crystal clock for audio. The other bits are other chips' clocks. */
    {0x1C9Au, 0x0001u, Field::Only, 0x0001u}, /* VAUD18: on, never off */
    {0x230Cu, 0x0066u, Field::Free},          /* clock gates of the codec */
    {0x2388u, 0x0001u, Field::Free},          /* digital part */
    {0x238Au, 0x0001u, Field::Free},          /* downlink filter */
    {0x238Eu, 0x0001u, Field::Free},          /* uplink filter, */
    {0x238Eu, 0x0002u, Field::Only},          /* never the digital microphone */
    {0x2394u, 0x0003u, Field::Only},          /* no test tone */
    {0x2396u, 0x00FDu, Field::Free},          /* power of the digital part */
    {0x23CAu, 0xFFFFu, Field::Only, 0x0210u}, /* sender to the application processor */
    {0x23E0u, 0x0003u, Field::Free},          /* clock of the microphone's coupling: on, without power; */
    {0x23E0u, 0x0014u, Field::Only},          /* its source */
    {0x23E0u, 0xFFE0u, Field::Only, 0x2060u}, /* and 50 kHz */
    {0x23E2u, 0xFFFFu, Field::Only, 0x0100u},
    {0x23FAu, 0x000Fu, Field::Only},
    {0x2508u, 0x1007u, Field::Free},          /* the microphone's preamp and converter: only */
    {0x2508u, 0x00C0u, Field::Only, 0x0040u}, /* the built-in microphone, */
    {0x2508u, 0x0700u, Field::Only, 0x0400u}, /* 24 dB, */
    {0x2508u, 0x6000u, Field::Only, 0x4000u}, /* through the preamp */
    {0x2512u, 0x0001u, Field::Free},          /* the converter's clock */
    {0x2512u, 0x0006u, Field::Only},
    {0x2512u, 0x0018u, Field::Only},
    {0x2524u, 0xFFFFu, Field::Only, 0x0004u},
    {0x2536u, 0x0001u, Field::Free}, /* 26 MHz input, */
    {0x2536u, 0x0002u, Field::Only}, /* from the crystal */
    {0x258Cu, 0x0100u, Field::Free}, /* reference ground */
    {0x2590u, 0xFFFFu, Field::Only},
    {0x259Eu, 0x0380u, Field::Only, 0x0080u}, /* bias of the headphone driver */
    {0x25A0u, 0x0003u, Field::Only},
    {0x25A0u, 0x00C0u, Field::Only},
    {0x25A0u, 0x0100u, Field::Free},
    {0x25A2u, 0x0011u, Field::Free},
    {0x25A4u, 0x0015u, Field::Free}, /* the codec's own regulators */
    {0x2608u, 0xFFFFu, Field::Only}, /* zero crossing: off */
};

/* mt6359_playback.hpp and mt6893_microphone.hpp: the audio codec. mt6359_plug.hpp has a list of its own. A field that has only one
 * safe value takes only that. */
inline constexpr bool audio_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    const bool whole = mask == 0xFFFFu;
    const auto one_of = [value](auto... allowed) { return ((value == allowed) || ...); };
    const auto only_bits = [value](uint16_t bits) { return value != 0u && (value & ~bits) == 0; };
    /* Left and right of a pair, or of two pairs that must be alike. */
    const auto alike = [value](uint32_t a, uint32_t b, uint32_t bits) {
        return (value >> a & bits) == (value >> b & bits);
    };
    switch (reg) {
    case 0x00DAu: /* pin functions: set, clear, set, clear. 1 is audio, and nothing else is ever set. */
        return whole && only_bits(0x0249u);
    case 0x00DCu: /* the clock pin's own bit stays */
        return whole && only_bits(0x0FFEu);
    case 0x00E0u:
        return whole && only_bits(0x0201u);
    case 0x00E2u: /* and the sync pin's */
        return whole && only_bits(0x0E06u);
    case 0x00E6u:
        return whole && only_bits(0x0009u);
    case 0x00E8u:
        return whole && only_bits(0x003Fu);
    case 0x239Au: /* scrambler */
        return whole && one_of(0xCBA0u, 0xCBA1u);
    case 0x239Eu: /* modulator */
        return whole && one_of(0u, 0x0002u, 0x0003u, 0x000Bu);
    case 0x23E4u: /* phases of the lanes, and the test pattern */
        return whole && (value & 0x7Fu) <= 42u && (value >> 8 & 0x7Fu) <= 42u;
    case 0x23E8u: /* sender: its FIFO alone only goes off */
        return (mask == 0xFF00u && one_of(0x3000u, 0x3800u, 0x3900u)) || (mask == 0x0100u && value == 0u);
    case 0x24DEu: /* charge pump */
        return whole && one_of(0xC800u, 0xC801u);
    case 0x2512u:
        if ((mask & 0x0060u) != 0u) /* the generator of the converter's clock: off or 6.5 MHz */
            return (mask & 0x0060u) == 0x0060u && (value & 0x0060u) <= 0x0020u &&
                   (mask == 0x0060u || fields_allow(kAudioFields, reg, mask & 0xFF9Fu, value & 0xFF9Fu));
        break;
    case 0x2526u: /* the microphone's supply, 1.9 V */
        return (whole && one_of(0u, 0x0020u, 0x0021u)) || mask == 0x0001u; /* mt6893_audio_capture.hpp: the switch alone */
    case 0x2588u: /* headphone buffer. The converters and their second supply alike; an input only while everything behind it is on */
        return whole && (value & 0xF000u) == 0x3000u && alike(0u, 2u, 3u) &&
               ((value & 0x0F00u) == 0u || (value & 0x0FFFu) == 0x0AFFu);
    case 0x258Au: /* its output stages: both sides alike, and strength only for a main stage that is on */
        return whole && (value & 0x8800u) == 0u && alike(8u, 12u, 7u) && alike(0u, 1u, 1u) &&
               alike(2u, 3u, 1u) && alike(4u, 5u, 1u) && alike(6u, 7u, 1u) &&
               ((value & 0x7000u) == 0u || (value & 3u) == 3u);
    case 0x258Cu: /* pull-down, reference */
        if (mask == 0x7000u) return true;
        if (whole) return value == 0xF133u;
        break;
    case 0x259Au: /* common mode: the helper's feedback fades only while the main stage has its loop */
        return whole && (value & 0x01FFu) == 0u && alike(10u, 11u, 1u) &&
               ((value & 0xF000u) == 0u || (value & 0x0200u) != 0u);
    case 0x259Cu:
        return whole && one_of(0u, 0x0087u);
    case 0x260Cu: { /* gain of the headphone buffer, which also feeds the speaker amplifiers. It counts backwards: 0 is
                     * +8 dB, 18 is -10 dB, 30 is -22 dB, 31 is off. Louder than 18: see below. */
        const uint32_t left = value & 31u;
        return (whole || mask == 0x0F9Fu) && left >= 18u && value == (left << 7 | left);
    }
    default:
        break;
    }
    return fields_allow(kAudioFields, reg, mask, value);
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
