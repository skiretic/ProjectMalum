#pragma once
/* Calculations of the MT6893 audio driver, without anything of the kernel: tests/mt6893_audio_test.cpp runs them. */

#include <stddef.h>
#include <stdint.h>

#include "hdmi_audio_calc.hpp"

namespace malum::mt6893_audio {

namespace calc = hdmi_audio::calc;

inline constexpr uint32_t kRateHz = 48000u;
inline constexpr uint32_t kRingFrames = 12288u; /* 256 ms */
inline constexpr uint32_t kTickMs = 10u;
/* How far CoreAudio stays ahead of the output position and behind the input position: more than one tick. */
inline constexpr uint32_t kOffsetFrames = 1024u;
inline constexpr uint32_t kSampleBits = 24u; /* at the top of a 32-bit word */

/* The speakers. Their amplifiers do not protect them, and they hang on the headphone output, which is too loud for
 * them at its lowest step. So samples never leave this driver above kSpeakerCap / 65536 of full scale (-18.3 dB), which
 * is half of what is a normal level under Linux. Nothing can raise it at run time; a boot argument can lower it. */
inline constexpr uint32_t kSpeakerCap = 8000u;
static_assert(kSpeakerCap <= 8000u, "a higher limit needs measurements on the speakers");

inline constexpr uint32_t speaker_cap(uint32_t wanted, bool given) noexcept {
    return given && wanted < kSpeakerCap ? wanted : kSpeakerCap;
}

inline constexpr uint32_t kVolumeSteps = 176u; /* calc::volume_gain(), 0.376 dB each; 0 is silence */
inline constexpr uint32_t kStartVolume = 0u;
/* In 16.16 dB: 20 log10(kSpeakerCap / 65536), and that minus the range of the volume control. */
inline constexpr int32_t kMaxDb = -1197198;
inline constexpr int32_t kMinDb = kMaxDb - 4340226;

/* The only way to a gain (Q0.16). A volume outside the control's range is silence. */
inline constexpr uint32_t speaker_gain(int64_t volume, bool muted, uint32_t cap) noexcept {
    if (muted || volume <= 0 || volume > static_cast<int64_t>(kVolumeSteps)) return 0u;
    const uint32_t limit = cap < kSpeakerCap ? cap : kSpeakerCap;
    return static_cast<uint32_t>(
        (static_cast<uint64_t>(calc::volume_gain(static_cast<uint32_t>(volume))) * limit) >> 16);
}

/* A mix may exceed full scale and would then pass the gain too loud: the last word on every sample. */
inline constexpr int32_t limit_sample(int32_t s, uint32_t cap) noexcept {
    const uint32_t limit = cap < kSpeakerCap ? cap : kSpeakerCap;
    const int32_t top = static_cast<int32_t>(limit << (kSampleBits - 1u - 16u));
    return s > top ? top : s < -top ? -top : s;
}

/* The gain moves at most by the whole range in 50 ms: where it is after `frames` more frames. */
inline constexpr uint32_t kRampFrames = kRateHz / 20u;

inline constexpr uint32_t next_gain(uint32_t from, uint32_t target, uint32_t frames) noexcept {
    const uint64_t step = (static_cast<uint64_t>(frames) * kSpeakerCap + kRampFrames - 1u) / kRampFrames;
    if (from < target) return target - from > step ? static_cast<uint32_t>(from + step) : target;
    return from - target > step ? static_cast<uint32_t>(from - step) : target;
}

/* Bits of the float in [-1, 1) that a signed 32-bit sample stands for; the kext has no floating point. */
inline constexpr uint32_t float_bits(int32_t s) noexcept {
    if (s == 0) return 0u;
    const uint32_t sign = s < 0 ? 0x80000000u : 0u;
    const uint32_t m = s < 0 ? 0u - static_cast<uint32_t>(s) : static_cast<uint32_t>(s);
    const uint32_t zeros = static_cast<uint32_t>(__builtin_clz(m));
    return sign | ((127u - zeros) << 23) | (((m << zeros) >> 8) & 0x7FFFFFu);
}

/* CoreAudio asks for real-time threads as if every Mac's timer ran at 24 MHz: always between 1200 and 1,200,000 ticks of
 * computing time, 50 us and 50 ms there. Those are the kernel's limits too, but in real time. With another timer they
 * are other numbers, the request is refused, and playing or recording fails to start: at 13 MHz with every buffer above
 * 1300 frames. */
inline constexpr uint32_t kLeastTicks = 1200u, kMostTicks = 1200000u;

struct rt_limits {
    uint32_t least, most;
};
inline constexpr rt_limits wider(rt_limits now) noexcept {
    return {now.least > kLeastTicks ? kLeastTicks : now.least, now.most < kMostTicks ? kMostTicks : now.most};
}

/* Position in a stream that has run for `frames` frames, as IOAudioFamily wants it: inside the loop it has been told of.
 * Between the wrap and the tick that reports it, the last frame of the old loop. */
inline constexpr uint32_t frame_in_loop(uint64_t frames, uint64_t loops) noexcept {
    return frames / kRingFrames == loops ? static_cast<uint32_t>(frames % kRingFrames) : kRingFrames - 1u;
}

/* The microphone of the simulation: a 480 Hz sine at -20 dBFS. Its period of 100 frames does not divide the ring, so
 * old samples that are read again show as a jump. */
inline constexpr uint32_t kTonePeriod = 100u;
inline constexpr int32_t kToneQuarter[26] = {
    0,         13484161,  26915107,  40239831,  53405747,  66360894,  79054146,  91435407,  103455814,
    115067928, 126225922, 136885759, 147005372, 156544821, 165466459, 173735077, 181318041, 188185427,
    194310130, 199667980, 204237832, 208001650, 210944581, 213055010, 214324608, 214748365};

inline constexpr int32_t tone(uint64_t frame) noexcept {
    const uint32_t p = static_cast<uint32_t>(frame % kTonePeriod);
    const uint32_t q = p % 50u;
    const int32_t v = kToneQuarter[q <= 25u ? q : 50u - q];
    return p < 50u ? v : -v;
}

} // namespace malum::mt6893_audio
