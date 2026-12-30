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

/* One write, exactly: with another mask or another value it does not pass. */
struct Write {
    uint16_t reg, mask, value;
};
template <uint32_t n>
inline constexpr bool in_list(const Write (&list)[n], uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    for (const Write &w : list)
        if (w.reg == reg && w.mask == mask && w.value == value) return true;
    return false;
}

/* The audio codec: every write that mt6359_playback.hpp and mt6893_microphone.hpp make, by address. Those whose values are worked out
 * are in audio_write(). */
inline constexpr Write kAudioWrites[] = {
    {0x0032u, 0x3FF0u, 0x3FF0u}, /* pins to the application processor: Schmitt inputs, 4 mA */
    {0x003Cu, 0xFFFFu, 0x8888u},
    {0x003Eu, 0xFFFFu, 0x8888u},
    {0x0040u, 0x00FFu, 0x0088u},
    {0x0088u, 0x0E00u, 0x0000u}, /* their directions: inputs. Playback's three, then recording's five */
    {0x0088u, 0xE000u, 0x0000u},
    {0x008Eu, 0x0003u, 0x0000u},
    {0x07A8u, 0x2000u, 0x0000u},
    {0x07A8u, 0x2000u, 0x2000u}, /* crystal clock for audio. The other bits are other chips' clocks. */
    {0x1C9Au, 0x0001u, 0x0001u}, /* VAUD18: on, never off */
    {0x230Cu, 0x0006u, 0x0000u},
    {0x230Cu, 0x0006u, 0x0006u}, /* clock gates: shared, playback's, all */
    {0x230Cu, 0x0020u, 0x0020u},
    {0x230Cu, 0x0040u, 0x0040u},
    {0x230Cu, 0x0060u, 0x0060u},
    {0x230Cu, 0x0066u, 0x0000u},
    {0x230Cu, 0x0066u, 0x0066u},
    {0x2388u, 0x0001u, 0x0000u},
    {0x2388u, 0x0001u, 0x0001u}, /* digital part */
    {0x238Au, 0x0001u, 0x0000u},
    {0x238Au, 0x0001u, 0x0001u}, /* downlink filter */
    {0x238Eu, 0x0003u, 0x0000u},
    {0x238Eu, 0x0003u, 0x0001u}, /* uplink filter, never the digital microphone */
    {0x2394u, 0x0003u, 0x0000u}, /* no test tone */
    {0x2396u, 0x0038u,
     0x0038u}, /* power of the digital parts, 1 is off: recording's, playback's, shared, on for each */
    {0x2396u, 0x0040u, 0x0040u},
    {0x2396u, 0x0085u, 0x0085u},
    {0x2396u, 0x00BDu, 0x0000u},
    {0x2396u, 0x00C5u, 0x0000u},
    {0x2396u, 0x00C5u, 0x00C5u},
    {0x239Au, 0xFFFFu, 0xCBA0u},
    {0x239Au, 0xFFFFu, 0xCBA1u}, /* scrambler */
    {0x239Eu, 0xFFFFu, 0x0000u},
    {0x239Eu, 0xFFFFu, 0x0002u},
    {0x239Eu, 0xFFFFu, 0x0003u},
    {0x239Eu, 0xFFFFu, 0x000Bu}, /* modulator */
    {0x23CAu, 0xFFFFu, 0x0210u}, /* sender to the application processor */
    {0x23E0u, 0x0001u, 0x0000u},
    {0x23E0u, 0x0001u,
     0x0001u}, /* clock of the microphone's coupling: generator, power (1 is off), 50 kHz while both rest */
    {0x23E0u, 0x0002u, 0x0000u},
    {0x23E0u, 0x0002u, 0x0002u},
    {0x23E0u, 0x0003u, 0x0002u},
    {0x23E0u, 0xFFF7u, 0x2062u},
    {0x23E2u, 0xFFFFu, 0x0100u},
    {0x23E8u, 0x0100u, 0x0000u}, /* sender's FIFO alone: only off */
    {0x23E8u, 0xFF00u, 0x3000u},
    {0x23E8u, 0xFF00u, 0x3800u},
    {0x23E8u, 0xFF00u, 0x3900u},
    {0x23FAu, 0x000Fu, 0x0000u},
    {0x24DEu, 0xFFFFu, 0xC800u},
    {0x24DEu, 0xFFFFu, 0xC801u}, /* charge pump */
    {0x2508u, 0x0001u, 0x0001u}, /* the microphone's preamp and converter, one after the other, and all off */
    {0x2508u, 0x0002u, 0x0002u},
    {0x2508u, 0x0004u, 0x0000u},
    {0x2508u, 0x1000u, 0x1000u},
    {0x2508u, 0x1007u, 0x0000u},
    {0x2508u, 0x77C0u,
     0x4440u}, /* built-in microphone, 24 dB, through the preamp: before power, and with the quick charge */
    {0x2508u, 0x77C7u, 0x4444u},
    {0x2512u, 0x0001u, 0x0000u},
    {0x2512u, 0x0001u, 0x0001u}, /* the converter's clock, 6.5 MHz */
    {0x2512u, 0x0060u, 0x0000u},
    {0x2512u, 0x0060u, 0x0020u},
    {0x2512u, 0x007Fu, 0x0000u},
    {0x2524u, 0xFFFFu, 0x0004u},
    {0x2526u, 0xFFFFu, 0x0000u},
    {0x2526u, 0xFFFFu, 0x0020u},
    {0x2526u, 0xFFFFu, 0x0021u}, /* the microphone's supply, 1.9 V */
    {0x2536u, 0x0001u, 0x0000u},
    {0x2536u, 0x0001u, 0x0001u}, /* 26 MHz input, from the crystal */
    {0x2536u, 0x0002u, 0x0000u},
    {0x2536u, 0x0003u, 0x0001u},
    {0x2588u, 0xFFFFu, 0x3000u},
    {0x2588u, 0xFFFFu, 0x30C0u},
    {0x2588u, 0xFFFFu, 0x30F0u},
    {0x2588u, 0xFFFFu, 0x30FFu},
    {0x2588u, 0xFFFFu, 0x3AFFu}, /* headphone buffer, always without its protection. The inputs last */
    {0x258Au, 0xFFFFu, 0x0000u},
    {0x258Au, 0xFFFFu, 0x003Cu},
    {0x258Au, 0xFFFFu, 0x00FCu},
    {0x258Au, 0xFFFFu, 0x00FFu},
    {0x258Au, 0xFFFFu, 0x11FFu},
    {0x258Au, 0xFFFFu, 0x22FFu},
    {0x258Au, 0xFFFFu, 0x33FFu},
    {0x258Au, 0xFFFFu, 0x44FFu},
    {0x258Au, 0xFFFFu, 0x55FFu},
    {0x258Au, 0xFFFFu, 0x66FFu},
    {0x258Au, 0xFFFFu, 0x77FFu},
    {0x258Au, 0xFFFFu, 0x77CFu},
    {0x258Au, 0xFFFFu, 0x77C3u},
    {0x258Au, 0xFFFFu, 0x7703u}, /* its stages: helper, main stage in steps, helper off */
    {0x258Cu, 0x0100u, 0x0000u}, /* reference ground */
    {0x258Cu, 0x7000u, 0x0000u},
    {0x258Cu, 0x7000u, 0x1000u},
    {0x258Cu, 0x7000u, 0x2000u},
    {0x258Cu, 0x7000u, 0x3000u},
    {0x258Cu, 0x7000u, 0x4000u},
    {0x258Cu, 0x7000u, 0x5000u},
    {0x258Cu, 0x7000u, 0x6000u},
    {0x258Cu, 0x7000u, 0x7000u}, /* pull-down */
    {0x258Cu, 0xFFFFu, 0xF133u},
    {0x2590u, 0xFFFFu, 0x0000u},
    {0x259Cu, 0xFFFFu, 0x0000u},
    {0x259Cu, 0xFFFFu, 0x0087u},
    {0x259Eu, 0x0380u, 0x0080u}, /* bias of the headphone driver */
    {0x25A0u, 0x00C3u, 0x0000u},
    {0x25A0u, 0x0100u, 0x0000u},
    {0x25A0u, 0x0100u, 0x0100u},
    {0x25A2u, 0x0001u, 0x0000u},
    {0x25A2u, 0x0001u, 0x0001u},
    {0x25A2u, 0x0010u, 0x0000u},
    {0x25A2u, 0x0010u, 0x0010u},
    {0x25A4u, 0x0001u, 0x0001u}, /* the codec's own regulators */
    {0x25A4u, 0x0004u, 0x0004u},
    {0x25A4u, 0x0005u, 0x0000u},
    {0x25A4u, 0x0010u, 0x0000u},
    {0x25A4u, 0x0010u, 0x0010u},
    {0x2608u, 0xFFFFu, 0x0000u}, /* zero crossing: off */
};

/* mt6359_playback.hpp and mt6893_microphone.hpp: the audio codec. mt6359_plug.hpp has a list of its own. */
inline constexpr bool audio_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    const bool whole = mask == 0xFFFFu;
    const auto some_of = [value](uint16_t bits) { return value != 0u && (value & ~bits) == 0; };
    switch (reg) {
    /* Pin functions: set, clear, set, clear. 1 is audio, and nothing else is ever set. Cleared are all of a direction, or only the bits
     * that are wrong. Playback's and recording's never in one write. */
    case 0x00DAu:
        return whole && some_of(0x0249u);
    case 0x00DCu:
        return whole && (value == 0x0FFEu || value == 0x0FF8u || some_of(0x0DB6u));
    case 0x00E0u:
        return whole && (value == 0x0001u || value == 0x0200u);
    case 0x00E2u:
        return whole && (value == 0x0E00u || some_of(0x0006u) || some_of(0x0C00u));
    case 0x00E6u:
        return whole && some_of(0x0009u);
    case 0x00E8u:
        return whole && (value == 0x003Fu || some_of(0x0036u));
    case 0x23E4u: { /* phases of the lanes; the test pattern is on both, at the same phase */
        const uint32_t first = value & 0x7Fu, second = value >> 8 & 0x7Fu, pattern = value & 0x8080u;
        return whole && first <= 42u && second <= 42u &&
               (pattern == 0u || (pattern == 0x8080u && first == second));
    }
    case 0x259Au: /* common mode: the main stage takes over in 16 steps beside its helper */
        return whole && (value == 0u || value == 0x0C00u || value == 0xF200u || (value & 0x0FFFu) == 0x0E00u);
    case 0x260Cu: { /* gain of the headphone buffer, which also feeds the speaker amplifiers. It counts backwards: 0 is
                     * +8 dB, 18 is -10 dB, 30 is -22 dB, 31 is off. Louder than 18: see below. */
        const uint32_t left = value & 31u;
        return (whole || mask == 0x0F9Fu) && left >= 18u && value == (left << 7 | left);
    }
    default:
        return in_list(kAudioWrites, reg, mask, value);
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

/* mt6359_plug.hpp: every write to the plug detection, by address. */
inline constexpr Write kJackWrites[] = {
    {0x2320u, 0x0002u, 0x0000u},
    {0x2320u, 0x0002u, 0x0002u}, /* its reset, none of the others */
    {0x2334u, 0xFFFFu, 0x0060u}, /* writing 1 clears: only the detection's own two interrupts */
    {0x24E2u, 0x0001u, 0x0001u},
    /* The voltage on the contact. Bit 0 would supply a headset's microphone: it has no line here. */
    {0x2528u, 0x3074u, 0x3004u},
    {0x252Cu, 0x188Fu, 0x008Fu},
    {0x252Eu, 0xFFFFu, 0x0000u},
    {0x2530u, 0x0004u, 0x0004u},
    {0x2532u, 0x0103u, 0x0103u},
    {0x268Au, 0x0002u, 0x0000u},
    {0x268Au, 0x0002u, 0x0002u}, /* the state machine's reset */
    {0x268Au, 0x0040u, 0x0040u}, /* on */
    {0x268Au, 0x1441u, 0x0000u}, /* off, and the kind of the plug and water stay off */
    {0x268Cu, 0xFFFFu, 0x0067u},
    {0x268Eu, 0xFFFFu, 0x04FFu},
    {0x2690u, 0xFFFFu, 0x04FFu},
    {0x2692u, 0xFFFFu, 0x81F0u},
    {0x2694u, 0xFFFFu, 0x0041u},
    {0x2698u, 0xFFFFu, 0x0800u},
    {0x269Au, 0xFFFFu, 0x0800u},
    {0x269Eu, 0xFFFFu, 0x0020u},
    {0x26A0u, 0xFFFFu, 0x0044u},
    {0x26A4u, 0xF0FFu, 0x5035u},
    {0x26A6u, 0xFFFFu, 0x000Eu},
    {0x26ACu, 0x0500u, 0x0000u},
    {0x26ACu, 0x0500u, 0x0500u}, /* acknowledge */
    {0x26ACu, 0x7000u, 0x1000u},
    {0x26AEu, 0xFFFFu, 0x0027u},
    {0x26B0u, 0xFFFFu, 0x0100u},
};
inline constexpr bool jack_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return in_list(kJackWrites, reg, mask, value);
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
