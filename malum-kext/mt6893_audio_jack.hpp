#pragma once
/* Whether something is plugged into the 3.5 mm jack. The jack and the speakers' amplifiers hang on the same headphone buffer
 * of the MT6359, and nothing in the hardware switches the speakers off for headphones: mt6893_audio_path.hpp does, by
 * looking here at every tick. The power chip debounces the contact itself. Its two interrupts and the detection of
 * the plug's kind (a headset's microphone and buttons) are not used. */

#include <stdint.h>

#include "mt6893_audio_codec.hpp"

namespace malum::mt6893_audio::jack {

enum class State : uint8_t { Empty, Plugged, Unknown };
/* The boot argument malum_audio_jack. Ignore: as if it were always empty. Test: look and log, but the speakers never go on. */
enum class Mode : uint32_t { Ignore, Follow, Test };

inline constexpr uint16_t kStateRegister = 0x26BCu, kStateBits = 0x00C0u;

inline constexpr State state_of(uint16_t value) noexcept {
    if (value == 0xFFFFu) return State::Unknown; /* nobody answers */
    switch (value >> 6 & 3u) {
    case 0u:
        return State::Plugged;
    case 3u:
        return State::Empty;
    default:
        return State::Unknown;
    }
}

/* Once, after codec::set_up(). It runs on the 32 kHz clock and stays on. */
inline constexpr CodecWrite kSetUp[] = {
    {0x268Au, 0x0001u, 0x0000u, 0u},    {0x268Au, 0x0400u, 0x0000u, 0u}, /* Linux sets these for a plug */
    {0x252Cu, 0x1800u, 0x0000u, 0u},    {0x268Au, 0x0002u, 0x0002u, 2000u},
    {0x268Au, 0x0002u, 0x0000u, 1000u},                                  /* reset of its state machine */
    {0x2698u, 0xFFFFu, 0x0800u, 0u},    {0x269Au, 0xFFFFu, 0x0800u, 0u}, /* debounce times */
    {0x269Eu, 0xFFFFu, 0x0020u, 0u},    {0x26A0u, 0xFFFFu, 0x0044u, 0u},
    {0x26A4u, 0xF0FFu, 0x5035u, 0u},    {0x26A6u, 0xFFFFu, 0x000Eu, 0u},
    {0x2320u, 0x0002u, 0x0002u, 0u},    {0x2320u, 0x0002u, 0x0000u, 0u}, /* reset of the block */
    {0x2528u, 0x3070u, 0x0000u, 0u},    {0x268Eu, 0xFFFFu, 0x04FFu, 0u}, /* how often it looks */
    {0x2690u, 0xFFFFu, 0x04FFu, 0u},    {0x2692u, 0xFFFFu, 0x81F0u, 0u},
    {0x2528u, 0x3004u, 0x3004u, 0u},    {0x252Cu, 0x008Fu, 0x008Fu, 0u}, /* the voltage on the contact */
    {0x2530u, 0x0004u, 0x0004u, 0u},    {0x2532u, 0x0100u, 0x0100u, 0u},
    {0x24E2u, 0x0001u, 0x0001u, 0u},    {0x2532u, 0x0003u, 0x0003u, 0u},
    {0x252Eu, 0xFFFFu, 0x0000u, 0u},    {0x2694u, 0xFFFFu, 0x0041u, 0u},
    {0x26AEu, 0xFFFFu, 0x0027u, 0u},    {0x26ACu, 0x7000u, 0x1000u, 0u},
    {0x26B0u, 0xFFFFu, 0x0100u, 0u},    {0x268Au, 0x1000u, 0x0000u, 0u},
    {0x268Cu, 0xFFFFu, 0x0067u, 0u},    {0x268Au, 0x0040u, 0x0040u, 0u}, /* on */
};

/* The detection is on and as it was set up. Otherwise its answer means nothing. */
inline constexpr CodecWrite kReady[] = {
    {0x268Au, 0x1443u, 0x0040u, 0u}, {0x268Cu, 0xFFFFu, 0x0067u, 0u}, {0x2528u, 0x3074u, 0x3004u, 0u},
    {0x2532u, 0x0103u, 0x0103u, 0u}, {0x252Cu, 0x188Fu, 0x008Fu, 0u},
};
/* The supply of a headset's microphone. Linux may leave it on; what it should be is not known, so it is only logged. */
inline constexpr uint16_t kHeadsetSupply = 0x2528u;

} // namespace malum::mt6893_audio::jack
