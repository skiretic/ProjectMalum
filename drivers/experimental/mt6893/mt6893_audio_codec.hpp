// SPDX-License-Identifier: MIT
#pragma once
/* The playback half of the MT6359's audio codec: the order in which its parts go on and off. Every write goes through `put`
 * (register, mask, value, microseconds to wait afterwards), which returns false if it failed; mt6893_pmic.hpp lists
 * what is allowed. Nothing here is specific to the kernel: tests/mt6893_audio_path_test.cpp runs it.
 *
 * The analog side ends in the headphone buffer. The 3.5 mm jack and the speakers' amplifiers both hang on it.
 *
 * Registers, values and the order of the steps are from Linux's sound/soc/codecs/mt6359.c (GPL-2.0), through a
 * written description. The description gave the order as it is there, so this follows that file closely. To be
 * rewritten from the facts alone. */

#include <stdint.h>

namespace malum::mt6893_audio {

inline constexpr uint16_t kCodecCore = 0x2588u;     /* bits 7:0: the buffer and the DACs are powered */
inline constexpr uint16_t kCodecGain = 0x260Cu;     /* left 4:0, right 11:7, counted backwards */
inline constexpr uint16_t kCodecGainMask = 0x0F9Fu; /* 31: off */
inline constexpr uint16_t kCodecSupplyState = 0x1C9Eu;
inline constexpr uint32_t kGainOff = 31u, kGainQuiet = 30u, kGainInUse = 18u;
inline constexpr uint32_t kGainLoud =
    9u; /* -1 dB, stock Android's for a headset. Never while an amplifier can go on. */
inline constexpr uint32_t kGainSpeakers =
    11u; /* -3 dB, only for the speakers in macOS. Headphones never get it. */

inline constexpr uint16_t both(uint32_t index) noexcept {
    return static_cast<uint16_t>(index << 7 | index);
}

struct CodecWrite {
    uint16_t reg, mask, value, wait_us;
};

/* In use, before the amplifiers may go on: register, mask, value. */
inline constexpr CodecWrite kCodecRunning[] = {
    {0x2588u, 0xFFFFu, 0x3AFFu, 0u},
    {0x258Au, 0xFFFFu, 0x7703u, 0u},
    {0x239Au, 0xFFFFu, 0xCBA1u, 0u},
    {0x239Eu, 0x000Fu, 0x000Bu, 0u},
    {0x2394u, 0x0003u, 0u, 0u}, /* no test tone */
    {0x2388u, 0x0001u, 0x0001u, 0u},
    {0x238Au, 0x0001u, 0x0001u, 0u},
    {kCodecGain, kCodecGainMask, both(kGainInUse), 0u},
    {kCodecSupplyState, 0x0001u, 0x0001u, 0u},
};

namespace codec {

template <class Put, uint32_t n> inline bool all(Put &put, const CodecWrite (&list)[n]) noexcept {
    for (const CodecWrite &w : list)
        if (!put(w.reg, w.mask, w.value, w.wait_us)) return false;
    return true;
}
/* What playback and recording both need: the digital part, the clocks, the global bias, the crystal's audio output. */
inline constexpr bool shared(uint16_t reg, uint16_t mask) noexcept {
    return (reg == 0x2388u && mask == 1u) || (reg == 0x2396u && (mask == 0x0080u || mask == 0x0005u)) ||
           (reg == 0x230Cu && (mask == 0x0002u || mask == 0x0004u)) || (reg == 0x2536u && mask == 1u) ||
           (reg == 0x25A2u && mask == 0x0010u) || (reg == 0x07A8u && mask == 0x2000u);
}
/* Off must not end half way: the rest is still worth writing. `keep`: the other direction runs, so leave the shared parts. */
template <class Put, uint32_t n>
inline bool every(Put &put, const CodecWrite (&list)[n], bool keep = false) noexcept {
    bool good = true;
    for (const CodecWrite &w : list)
        if (!keep || !shared(w.reg, w.mask)) good = put(w.reg, w.mask, w.value, w.wait_us) && good;
    return good;
}

/* Once: gain at its lowest before anything else, clock source, pins. The buffer's short-circuit protection is off because
 * the sequence below does not work with it. */
inline constexpr CodecWrite kSetUp[] = {
    {0x07A8u, 0x2000u, 0x2000u, 0u}, {0x2536u, 0x0002u, 0x0000u, 0u}, {0x2588u, 0x3000u, 0x3000u, 0u},
    {0x0032u, 0x3FF0u, 0x3FF0u, 0u}, {0x003Cu, 0xFFFFu, 0x8888u, 0u}, {0x003Eu, 0xFFFFu, 0x8888u, 0u},
    {0x0040u, 0x00FFu, 0x0088u, 0u}, {0x2608u, 0xFFFFu, 0x0000u, 0u}, {0x07A8u, 0x2000u, 0x0000u, 0u},
};

inline constexpr CodecWrite kSupplies[] = {
    {0x00DCu, 0xFFFFu, 0x0FFEu, 0u}, /* pins */
    {0x00DAu, 0xFFFFu, 0x0249u, 0u}, {0x00E2u, 0xFFFFu, 0x0006u, 0u},
    {0x00E0u, 0xFFFFu, 0x0001u, 0u}, {0x1C9Au, 0x0001u, 0x0001u, 240u}, /* VAUD18 */
    {0x07A8u, 0x2000u, 0x2000u, 0u}, {0x25A2u, 0x0010u, 0x0000u, 0u},
};
inline constexpr CodecWrite kDigital[] = {
    {0x2536u, 0x0001u, 0x0001u, 0u},
    {0x230Cu, 0x0064u, 0x0000u, 0u}, /* clocks */
    {0x230Cu, 0x0002u, 0x0000u, 250u},
    {0x2396u, 0x0045u, 0x0000u, 0u}, /* power */
    {0x2396u, 0x0080u, 0x0000u, 250u},
    {0x239Eu, 0x0002u, 0x0002u, 0u}, /* modulator, scrambler */
    {0x239Eu, 0xFFFDu, 0x0004u, 0u},
    {0x239Au, 0xFFFFu, 0xCBA1u, 0u},
    {0x239Eu, 0xFFFDu, 0x0001u, 0u},
    {0x239Eu, 0xFFFDu, 0x0009u, 0u},
    {0x24DEu, 0xFFFFu, 0xC800u, 0u},
    {0x24DEu, 0xFFFFu, 0xC801u, 0u}, /* charge pump */
    {0x2394u, 0x0003u, 0x0000u, 0u},
    {0x2388u, 0x0001u, 0x0001u, 0u},
    {0x238Au, 0x0001u, 0x0001u, 0u},
    {0x258Cu, 0x0100u, 0x0100u, 250u},
    {kCodecGain, 0xFFFFu, both(kGainQuiet), 0u},
    {0x25A4u, 0x0004u, 0x0004u, 0u}, /* regulators */
    {0x25A4u, 0x0001u, 0x0001u, 0u},
    {0x25A4u, 0x0010u, 0x0010u, 100u},
    {0x25A0u, 0x0100u, 0x0000u, 0u},
};
/* A helper stage takes the load, the main stage grows in steps, then the helper leaves. That prevents a pop. */
inline constexpr CodecWrite kBuffer[] = {
    {0x259Eu, 0x0380u, 0x0080u, 0u}, {0x25A0u, 0x00C3u, 0x0000u, 0u}, {0x259Cu, 0xFFFFu, 0x0087u, 0u},
    {0x2590u, 0xFFFFu, 0x0000u, 0u}, {0x258Cu, 0xFFFFu, 0xF133u, 0u}, {0x258Au, 0xFFFFu, 0x000Cu, 0u},
    {0x258Au, 0xFFFFu, 0x003Cu, 0u}, {0x259Au, 0xFFFFu, 0x0C00u, 0u}, {0x2588u, 0xFFFFu, 0x30C0u, 0u},
    {0x2588u, 0xFFFFu, 0x30F0u, 0u}, {0x258Au, 0xFFFFu, 0x00FCu, 0u}, {0x259Au, 0xFFFFu, 0x0E00u, 0u},
    {0x259Au, 0xFFFFu, 0x0200u, 0u},
};
inline constexpr CodecWrite kConnect[] = {
    {0x258Au, 0xFFFFu, 0x77C3u, 0u},   {0x258Au, 0xFFFFu, 0x7703u, 100u},
    {0x25A2u, 0x0001u, 0x0001u, 0u},   {0x2588u, 0xFFFFu, 0x30FFu, 0u}, /* DACs */
    {0x259Au, 0xFFFFu, 0xF200u, 100u}, {0x2588u, 0xFFFFu, 0x32FFu, 0u}, /* their inputs */
    {0x2588u, 0xFFFFu, 0x3AFFu, 0u},
};

inline constexpr CodecWrite kDisconnect[] = {
    {0x2588u, 0x0F00u, 0x0000u, 0u}, {0x259Au, 0xFFFFu, 0xF200u, 0u}, {0x2588u, 0xFFFFu, 0x30F0u, 0u},
    {0x25A2u, 0x0001u, 0x0000u, 0u}, {0x258Au, 0xFFFFu, 0x77C3u, 0u}, {0x258Au, 0xFFFFu, 0x77CFu, 0u},
};
inline constexpr CodecWrite kBufferOff[] = {
    {0x258Au, 0xFFFFu, 0x00FCu, 0u}, {0x259Au, 0xFFFFu, 0x0E01u, 0u}, {0x259Au, 0xFFFFu, 0x0C01u, 0u},
    {0x258Au, 0xFFFFu, 0x003Cu, 0u}, {0x2588u, 0xFFFFu, 0x30C0u, 0u}, {0x2588u, 0xFFFFu, 0x3000u, 0u},
    {0x259Au, 0xFFFFu, 0x0201u, 0u}, {0x258Au, 0xFFFFu, 0x000Cu, 0u}, {0x258Au, 0xFFFFu, 0x0000u, 0u},
};
/* The buffer at once, without the steps that prevent a pop. */
inline constexpr CodecWrite kBufferCut[] = {
    {kCodecGain, 0xFFFFu, both(kGainOff), 0u}, {0x2588u, 0x0F00u, 0x0000u, 0u},
    {0x2588u, 0xFFFFu, 0x3000u, 0u},           {0x258Au, 0xFFFFu, 0x0000u, 0u},
    {0x259Au, 0xFFFFu, 0x0201u, 0u},
};
inline constexpr CodecWrite kPowerOff[] = {
    {0x25A0u, 0x0100u, 0x0100u, 0u},           {0x25A4u, 0x0010u, 0x0000u, 0u},
    {0x25A4u, 0x0001u, 0x0000u, 0u},           {0x25A4u, 0x0004u, 0x0000u, 0u},
    {kCodecGain, 0xFFFFu, both(kGainOff), 0u}, {0x259Cu, 0xFFFFu, 0x0000u, 0u},
    {0x258Cu, 0x0100u, 0x0000u, 0u},           {0x238Au, 0x0001u, 0x0000u, 0u},
    {0x2388u, 0x0001u, 0x0000u, 0u},           {0x24DEu, 0xFFFFu, 0xC800u, 0u},
    {0x239Eu, 0xFFFDu, 0x0000u, 0u},           {0x239Au, 0xFFFFu, 0xCBA0u, 0u},
    {0x239Eu, 0x0002u, 0x0000u, 250u},         {0x2396u, 0x0080u, 0x0080u, 0u},
    {0x2396u, 0x0040u, 0x0040u, 0u},           {0x2396u, 0x0005u, 0x0005u, 250u},
    {0x230Cu, 0x0002u, 0x0002u, 0u},           {0x230Cu, 0x0060u, 0x0060u, 0u},
    {0x230Cu, 0x0004u, 0x0004u, 0u},           {0x2536u, 0x0001u, 0x0000u, 0u},
};
/* The supply VAUD18 stays on: whether somebody else needs it is not known. */
inline constexpr CodecWrite kSuppliesOff[] = {
    {0x25A2u, 0x0010u, 0x0010u, 0u},
    {0x07A8u, 0x2000u, 0x0000u, 0u},
    {0x00DCu, 0xFFFFu, 0x0FF8u, 0u},
    {0x0088u, 0x0E00u, 0x0000u, 0u}, /* the data pins are boot straps */
};

/* The outputs' pull-down, bits 14:12 of 0x258C, step by step. */
template <class Put> inline bool pull(Put &put, bool down) noexcept {
    bool good = true;
    for (uint32_t i = 0u; i < 8u; ++i)
        good = put(0x258Cu, 0x7000u, static_cast<uint16_t>((down ? i : 7u - i) << 12), 100u) && good;
    return good;
}

template <class Put> inline bool set_up(Put &&put) noexcept {
    return put(kCodecGain, 0xFFFFu, both(kGainOff), 0u) && all(put, kSetUp);
}

/* About 25 ms. The amplifiers must be off. It ends with kCodecRunning, the gain at `step`. */
template <class Put> inline bool up(Put &&put, uint32_t step = kGainInUse) noexcept {
    if (!all(put, kSupplies) || !pull(put, true) || !all(put, kDigital) || !all(put, kBuffer)) return false;
    for (uint32_t n = 0u; n < 8u; ++n) { /* the main stage grows */
        const uint32_t before = n == 0u ? 0u : n - 1u;
        if (!put(0x258Au, 0xFFFFu, static_cast<uint16_t>(0x00FFu | before << 12 | n << 8), 0u) ||
            !put(0x258Au, 0xFFFFu, static_cast<uint16_t>(0x00FFu | n << 12 | n << 8), 600u))
            return false;
    }
    for (uint32_t n = 0u; n < 16u; ++n) /* the helper leaves */
        if (!put(0x259Au, 0xFFFFu, static_cast<uint16_t>(0x0200u | n << 12), 600u)) return false;
    if (!put(0x258Au, 0xFFFFu, 0x77CFu, 0u)) return false;
    for (uint32_t i = kGainQuiet - 1u; i >= step; --i)
        if (!put(kCodecGain, kCodecGainMask, both(i), 600u)) return false;
    return all(put, kConnect) && pull(put, false);
}

/* The buffer to another gain, both sides, a dB at a time. */
template <class Put> inline bool go_to(Put &&put, uint32_t from, uint32_t to) noexcept {
    while (from != to) {
        from = from < to ? from + 1u : from - 1u;
        if (!put(kCodecGain, kCodecGainMask, both(from), 600u)) return false;
    }
    return true;
}

/* Quietly, from kCodecRunning. */
template <class Put> inline bool down(Put &&put, bool keep = false, uint32_t step = kGainInUse) noexcept {
    bool good = pull(put, true);
    good = every(put, kDisconnect) && good;
    for (uint32_t i = step + 1u; i <= kGainQuiet; ++i)
        good = put(kCodecGain, kCodecGainMask, both(i), 600u) && good;
    good = put(0x258Au, 0xFFFFu, 0x77FFu, 0u) && good;
    for (uint32_t n = 16u; n-- > 0u;)
        good = put(0x259Au, 0xFFFFu, static_cast<uint16_t>(0x0200u | n << 12), 600u) && good;
    for (uint32_t n = 8u; n-- > 0u;)
        good = put(0x258Au, 0xFFFFu, static_cast<uint16_t>(0x00FFu | n << 12 | n << 8), 600u) && good;
    good = every(put, kBufferOff) && good;
    good = every(put, kPowerOff, keep) && good;
    good = pull(put, false) && good;
    return every(put, kSuppliesOff, keep) && good;
}

/* From any state, for the start and after an error. */
template <class Put> inline bool cut(Put &&put, bool keep = false) noexcept {
    bool good = every(put, kBufferCut);
    good = every(put, kPowerOff, keep) && good;
    good = pull(put, false) && good;
    return every(put, kSuppliesOff, keep) && good;
}

} // namespace codec
} // namespace malum::mt6893_audio
