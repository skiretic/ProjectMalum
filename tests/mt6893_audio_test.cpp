/* Host tests of the MT6893 audio driver's calculations. */
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "mt6893_audio_policy.hpp"

using namespace malum::mt6893_audio;

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x);                                              \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

static uint32_t bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}
static float real(uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

static void gains() {
    CHECK(kStartVolume == 0 && speaker_gain(kStartVolume, false, kSpeakerCap) == 0);
    CHECK(speaker_gain(kVolumeSteps, false, kSpeakerCap) == kSpeakerCap);
    CHECK(std::abs(kMaxDb / 65536.0 - 20 * std::log10(kSpeakerCap / 65536.0)) < 1e-4);
    uint32_t last = 0;
    for (int v = 1; v <= int(kVolumeSteps); ++v) {
        const uint32_t g = speaker_gain(v, false, kSpeakerCap);
        CHECK(g >= last && g <= kSpeakerCap);
        last = g;
        CHECK(speaker_gain(v, true, kSpeakerCap) == 0);
        CHECK(speaker_gain(v, false, 0) == 0);
        CHECK(speaker_gain(v, false, 100) <= 100);
        CHECK(speaker_gain(v, false, 0xFFFFFFFFu) == g); /* no cap above the constant */
    }
    for (int64_t v : {int64_t(-1), int64_t(kVolumeSteps) + 1, INT64_MIN, INT64_MAX, int64_t(1) << 32 | 5})
        CHECK(speaker_gain(v, false, kSpeakerCap) == 0);

    CHECK(speaker_cap(0, false) == kSpeakerCap && speaker_cap(0, true) == 0);
    CHECK(speaker_cap(500, true) == 500 && speaker_cap(65535, true) == kSpeakerCap);
}

static void ramp() {
    uint32_t g = 0, frames = 0;
    for (; g != kSpeakerCap; frames += 128) {
        const uint32_t n = next_gain(g, kSpeakerCap, 128);
        CHECK(n > g && n <= kSpeakerCap);
        g = n;
    }
    CHECK(frames >= kRampFrames - 128 && frames <= kRampFrames + 128);
    while (g != 0) {
        const uint32_t n = next_gain(g, 0, 512);
        CHECK(n < g);
        g = n;
    }
    CHECK(next_gain(5, 5, 0) == 5 && next_gain(0, 100, 0) == 0);
}

/* The whole output path: nothing a program can send gets past the limit. */
static void output() {
    const float loud[] = {1.0f,   -1.0f,    0.5f,      31.0f, -31.0f, 1e30f,
                          -1e30f, INFINITY, -INFINITY, NAN,   1e-30f, 0.0f};
    for (uint32_t cap : {kSpeakerCap, 1000u, 0u}) {
        const int32_t top = int32_t(cap * 128);
        std::vector<calc::mix_word> mix;
        for (float f : loud)
            mix.push_back(bits(f));
        uint64_t rng = calc::kDitherSeed;
        std::vector<int32_t> out;
        const uint32_t g = speaker_gain(kVolumeSteps, false, cap);
        calc::convert_mix(mix.data(), uint32_t(mix.size() / 2), 2, kSampleBits, g, g, 0, rng,
                          [&](uint32_t, const int32_t *s) {
                              for (int c = 0; c < 2; ++c)
                                  out.push_back(limit_sample(s[c], cap));
                          });
        for (size_t i = 0; i < out.size(); ++i) {
            CHECK(std::abs(out[i]) <= top);
            if (std::fabs(loud[i]) >= 1) CHECK(out[i] == (loud[i] < 0 ? -top : top));
        }
        CHECK(std::abs(out[2] - top / 2) <= 1);
        CHECK(out[9] == 0 && out[11] == 0);
    }
    CHECK(limit_sample(INT32_MIN, 0xFFFFFFFFu) == -int32_t(kSpeakerCap * 128));
}

static void input() {
    CHECK(float_bits(0) == 0 && real(float_bits(INT32_MIN)) == -1.0f && real(float_bits(1 << 30)) == 0.5f);
    CHECK(float_bits(-1) == bits(-0x1p-31f) && float_bits(1) == bits(0x1p-31f));
    uint32_t x = 1;
    for (int i = 0; i < 100000; ++i) {
        x = x * 1664525u + 1013904223u;
        const int32_t s = int32_t(x) >> (x % 31);
        const float f = real(float_bits(s));
        CHECK(std::fabs(f - s * 0x1p-31) <= std::fabs(s * 0x1p-31) * 0x1p-23 && f >= -1.0f && f < 1.0f);
        if (s % 256 == 0) CHECK(f * 0x1p31 == s); /* a 24-bit sample is exact */
    }
    for (uint32_t i = 0; i < 3 * kTonePeriod; ++i)
        CHECK(std::abs(tone(i) - 0.1 * 0x1p31 * std::sin(2 * M_PI * i / kTonePeriod)) <= 1.0);
    CHECK(kRingFrames % kTonePeriod != 0);
}

static void position() {
    CHECK(frame_in_loop(0, 0) == 0 && frame_in_loop(kRingFrames - 1, 0) == kRingFrames - 1);
    CHECK(frame_in_loop(kRingFrames, 0) == kRingFrames - 1); /* the wrap has not been reported */
    CHECK(frame_in_loop(kRingFrames, 1) == 0 && frame_in_loop(5ull * kRingFrames + 7, 5) == 7);
    CHECK(frame_in_loop(1ull << 40, (1ull << 40) / kRingFrames) == (1ull << 40) % kRingFrames);
    CHECK(kOffsetFrames > 2 * kTickMs * kRateHz / 1000);
}

static void rt() {
    const rt_limits device = wider({650, 650000}), qemu = wider({3125, 3125000}),
                    apple = wider({1200, 1200000});
    CHECK(device.least == 650 && device.most == 1200000);
    CHECK(qemu.least == 1200 && qemu.most == 3125000);
    CHECK(apple.least == 1200 && apple.most == 1200000);
}

int main() {
    rt();
    gains();
    ramp();
    output();
    input();
    position();
}
