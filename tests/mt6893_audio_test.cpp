// SPDX-License-Identifier: MIT
/* Host tests of the MT6893 audio driver's calculations. */
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "mt6893_audio_afe.hpp"
#include "mt6893_audio_codec.hpp"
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
    for (const Range &r : {kSpeakers, kHeadphones, kHeadphonesLoud}) {
        CHECK(output_gain(r, r.steps, false, r.top) == r.top);
        CHECK(std::abs(r.max_db / 65536.0 - 20 * std::log10(r.top / 65536.0)) < 1e-4);
        const double low = 20 * std::log10(output_gain(r, 1, false, r.top) / 65536.0);
        CHECK(std::abs(r.min_db() / 65536.0 - low) < 0.6);
        uint32_t last = 0;
        for (int v = 1; v <= int(r.steps); ++v) {
            const uint32_t g = output_gain(r, v, false, r.top);
            CHECK(g >= last && g <= r.top);
            last = g;
            CHECK(output_gain(r, v, true, r.top) == 0);
            CHECK(output_gain(r, v, false, 0) == 0);
            CHECK(output_gain(r, v, false, 100) <= 100);
            CHECK(output_gain(r, v, false, 0xFFFFFFFFu) == g); /* no cap above the constant */
        }
        for (int64_t v : {int64_t(-1), int64_t(r.steps) + 1, INT64_MIN, INT64_MAX, int64_t(1) << 32 | 5})
            CHECK(output_gain(r, v, false, r.top) == 0);
        CHECK(output_cap(r, 0, false) == r.top && output_cap(r, 0, true) == 0);
        CHECK(output_cap(r, 500, true) == 500 && output_cap(r, 0xFFFFFFFFu, true) == r.top);
    }

    /* Headphones start just below the level that was worn, and an old position at the top is not taken over. */
    const uint32_t start = output_gain(kHeadphones, kHeadphones.start, false, 65536);
    CHECK(start > 7500 && start <= kHeardLevel &&
          output_gain(kHeadphones, kHeadphones.start + 1, false, 65536) > kHeardLevel);
    CHECK(allowed(kHeadphones, start, false) && !allowed(kHeadphones, 65536, false) &&
          allowed(kHeadphones, 65536, true));
    /* Speakers and headphones on one control: the same range, other starts. What comes out, with the gains behind the samples. */
    CHECK(kSpeakers.steps == kHeadphonesLoud.steps && kSpeakers.top == kHeadphonesLoud.top);
    const auto out = [](uint32_t gain, uint32_t field, uint32_t step) {
        return 20 * std::log10(gain / 65536.0 * field / 65536.0) + 8.0 - step;
    };
    const auto gain = [](uint32_t v) { return output_gain(kHeadphonesLoud, v, false, 65536); };
    const auto speakers = [&](uint32_t v) {
        return out(speakers_gain(v, 65536), kGainFieldSpeakers, kGainSpeakers);
    };
    /* 25, 50, 75 and 100 % of macOS's slider. A user hears -28.3 dB barely, and -22.2 dB is not very loud. */
    CHECK(std::abs(speakers(176) + 3.3) < 0.05 && std::abs(speakers(152) + 7.8) < 0.1);
    CHECK(std::abs(speakers(124) + 13.1) < 0.1 && std::abs(speakers(88) + 19.9) < 0.1);
    CHECK(speakers_gain(88, 65536) <= kSpeakers.first && speakers(place_of(false, true).most) < -10.2);
    for (uint32_t v = 1; v <= 176; ++v) {
        CHECK(speakers_gain(v, 65536) > speakers_gain(v - 1, 65536) && speakers_gain(v, 65536) <= 65536);
        CHECK(speakers_gain(v, 100) <= 100 && speakers_gain(v, 0) == 0 &&
              speakers_gain(v, ~0u) == speakers_gain(v, 65536));
        if (v > 1) CHECK(speakers(v) - speakers(v - 1) < 0.35);
        CHECK(speakers(v) >
              out(gain(v), kGainFieldSpeakers, kGainInUse) + 6.9); /* louder than it was, everywhere */
    }
    CHECK(speakers_gain(0, 65536) == 0 && speakers_gain(177, 65536) == 0 && speakers_gain(~0u, 65536) == 0);
    for (const double slider : {0.25, 0.5, 0.75, 1.0}) {
        const uint32_t v = uint32_t(std::lround(176 * std::sqrt(slider)));
        std::printf("slider at %3.0f %% (%u): speakers %.1f dB, before %.1f; headphones %.1f\n", 100 * slider,
                    v, speakers(v), out(gain(v), kGainFieldSpeakers, kGainInUse),
                    out(gain(v), kGainFieldLoud, kGainLoud));
    }
    CHECK(std::abs(out(gain(176), kGainFieldLoud, kGainLoud) + 1.3) < 0.05);
    for (const bool loud :
         {false, true}) { /* never louder on the ears than the headphones alone would start */
        const Place p = place_of(true, loud);
        const double start = out(gain(p.start), loud ? kGainFieldLoud : kGainFieldMax,
                                 loud ? kGainLoud : kGainInUse),
                     most = out(gain(p.most), loud ? kGainFieldLoud : kGainFieldMax,
                                loud ? kGainLoud : kGainInUse);
        CHECK(std::abs(start + 37.4) < 0.2 && std::abs(most + 28.35) < 0.1);
    }

    /* As loud as in Android: the start and the most before anything is heard are, in front of the jack, what they are without it. */
    const double more = 20 * std::log10(63311.0 / 8000.0) + 9.0;
    const auto db = [](uint32_t g) { return 20 * std::log10(g / 65536.0); };
    const uint32_t quiet = output_gain(kHeadphonesLoud, kHeadphonesLoud.start, false, 65536);
    CHECK(std::abs(more - 26.97) < 0.01 && std::abs(db(quiet) + more - db(start)) < 0.4);
    CHECK(quiet <= kHeadphonesLoud.first && db(kHeadphonesLoud.first) + more <= db(kHeardLevel) + 0.01);
    CHECK(output_gain(kHeadphonesLoud, kHeadphonesLoud.start + 1, false, 65536) > kHeadphonesLoud.first);
    CHECK(!allowed(kHeadphonesLoud, 65536, false) && allowed(kHeadphonesLoud, 65536, true));
}

/* Who gets which volume, whoever sets it. */
static void volumes() {
    using Jack = Volumes::Jack;
    const auto play = [](Volumes &v, int ticks) {
        while (ticks-- > 0)
            v.sounds();
    };
    const auto fresh = [] {
        Volumes v;
        v.begin(true, 65536);
        return v;
    };
    const auto on = [](Volumes &v, bool headphones) {
        v.use(headphones, false);
        v.shown(true);
    };
    const uint32_t start = speakers_gain(88, 65536), quiet = output_gain(kHeadphonesLoud, 80, false, 65536);
    for (uint32_t remembered = 0; remembered <= 176;
         ++remembered) { /* by macOS, from before this start or this version */
        Volumes v = fresh();
        CHECK(v.take_idle(remembered, Jack::Unclear) == (remembered <= 139));
        CHECK(v.position() == std::min(remembered, 139u));
        Volumes ears = v;
        on(v, false);
        CHECK(v.gain() == speakers_gain(std::min(remembered, 88u), 65536) && v.gain() <= start);
        uint32_t last = v.gain();
        for (int i = 0; i < 150; ++i) { /* up in small steps */
            play(v, 1);
            CHECK(v.gain() >= last && v.gain() <= last * 1.05 + 1);
            last = v.gain();
        }
        CHECK(last == speakers_gain(std::min(remembered, 139u), 65536));
        on(ears, true);
        CHECK(ears.position() <= 104 && ears.gain() <= quiet);
        play(ears, 200);
        CHECK(ears.gain() <= output_gain(kHeadphonesLoud, 104, false, 65536));
    }
    { /* short sounds, each a stream of its own, and the slider moved between them */
        Volumes v = fresh();
        on(v, true);
        CHECK(!v.take(150, true)); /* the plug has just gone in */
        for (int i = 0; i < 7; ++i) {
            play(v, 30);
            on(v, true);
        }
        CHECK(v.take_idle(100, Jack::Plugged) && v.position() == 100);
        on(v, true);
        CHECK(v.gain() == output_gain(kHeadphonesLoud, 100, false, 65536)); /* at once, and kept */
        CHECK(!v.take_idle(150, Jack::Plugged) && v.position() == 104);     /* never been that loud */
        v.shown(true);
        CHECK(v.take(150, true) && v.position() == 150);
        play(v, 199);
        CHECK(v.take(120, true) && !v.take_idle(150, Jack::Plugged) && v.position() == 120);
        v.shown(true);
        CHECK(v.take(150, true));
        play(v, 200);
        CHECK(v.take_idle(90, Jack::Plugged) && v.take_idle(150, Jack::Plugged) && v.position() == 150);
        CHECK(!v.take_idle(176, Jack::Plugged) && v.position() == 150);
    }
    { /* loud speakers, and coreaudiod starts again with their volume while the plug is in, or before it is */
        Volumes v = fresh();
        on(v, false);
        play(v, 300);
        CHECK(v.take(176, true) && v.gain() == 65536);
        CHECK(!v.take_idle(176, Jack::Plugged) && v.headphones() && v.position() == 80);
        v.shown(true);
        CHECK(!v.take_idle(176, Jack::Plugged) && v.position() <= 104);
        CHECK(v.take_idle(176, Jack::Empty) && !v.headphones() && v.gain() == 65536);
        CHECK(v.take_idle(170, Jack::Unclear) && v.position() == 170);
        on(v, true);
        CHECK(v.position() <= 104);
        CHECK(!v.take(176, true));
    }
}

static void ramp() {
    for (uint32_t top : {kTestCap, 65536u}) {
        uint32_t g = 0, frames = 0;
        for (; g != top; frames += 128) {
            const uint32_t n = next_gain(g, top, 128, top);
            CHECK(n > g && n <= top);
            g = n;
        }
        CHECK(frames >= kRampFrames - 128 && frames <= kRampFrames + 128);
        while (g != 0) {
            const uint32_t n = next_gain(g, 0, 512, top);
            CHECK(n < g);
            g = n;
        }
    }
    CHECK(next_gain(5, 5, 0, kTestCap) == 5 && next_gain(0, 100, 0, kTestCap) == 0);

    /* What was written with a gain is allowed for as long as it can be in the ring, and not much longer. */
    for (uint32_t phase = 0; phase < Loudest::kKeepTicks; ++phase) {
        Loudest l;
        for (uint32_t i = 0; i < phase; ++i)
            CHECK(l.tick() == 0);
        l.raise(65536);
        l.raise(100);
        for (uint32_t i = 0; i * kTickMs * kRateHz / 1000 <= kRingFrames; ++i)
            CHECK(l.tick() == 65536);
        for (uint32_t i = 0; i < 2 * Loudest::kKeepTicks; ++i) {
            l.raise(100);
            (void)l.tick();
        }
        CHECK(l.tick() == 100);
    }
}

/* The whole output path: nothing a program can send gets past the limit. */
static void output() {
    const float loud[] = {1.0f,   -1.0f,    0.5f,      31.0f, -31.0f, 1e30f,
                          -1e30f, INFINITY, -INFINITY, NAN,   1e-30f, 0.0f};
    for (uint32_t cap : {65536u, 7843u, kTestCap, 1000u, 0u}) {
        const int32_t top = std::min(int32_t(cap * 128), 0x7FFFFF);
        std::vector<calc::mix_word> mix;
        for (float f : loud)
            mix.push_back(bits(f));
        uint64_t rng = calc::kDitherSeed;
        std::vector<int32_t> out;
        const uint32_t g = output_gain(kHeadphones, kHeadphones.steps, false, cap);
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
    CHECK(limit_sample(INT32_MIN, 0xFFFFFFFFu) == -0x7FFFFF && limit_sample(INT32_MAX, 65536) == 0x7FFFFF);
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

/* Positions in steps of 128 frames, a tick every 10 ms at an uneven time, and a crystal that is 80 ppm off. */
static void loop_clock() {
    LoopClock clock;
    const double loop = 12288 / 48000.0 * 1e9 * 1.00008;
    clock.begin(1000000000u);
    uint64_t last = 1000000000u;
    uint32_t seed = 1;
    double worst = 0;
    for (int n = 1; n < 2000; ++n) {
        seed = seed * 1664525u + 1013904223u;
        const double true_time = 1e9 + n * loop;
        const uint64_t at =
            clock.next(static_cast<uint64_t>(true_time + seed % 2666666u)); /* up to 128 frames late */
        CHECK(at > last);
        last = at;
        if (n > 300) worst = std::max(worst, std::abs(static_cast<double>(at) - true_time - 1333333));
    }
    CHECK(worst < 1300000);                                    /* 1.3 ms: a quarter of what was put in */
    CHECK(clock.next(last + 900000000u) == last + 900000000u); /* lost and found */
    CHECK(clock.next(5u) > last);                              /* never back */
}

/* The hardware never meets the same sound twice as long as the driver runs, also when nobody writes any more. */
static void played_once() {
    std::vector<uint32_t> ring(kRingFrames, 0); /* 0: silence, else a number that is written once */
    uint32_t cleared = 0, at = 0, written = 0, number = 0, last = 0;
    const auto clear = [&](uint32_t first, uint32_t count) {
        CHECK(first + count <= kRingFrames && count != 0u);
        std::fill_n(ring.begin() + first, count, 0u);
    };
    for (int tick = 0; tick < 600; ++tick) {
        const uint32_t ahead = (at + 480u + kOffsetFrames + 4096u) % kRingFrames;
        for (; tick < 500 && written != ahead; written = (written + 1u) % kRingFrames)
            ring[written] = ++number;
        for (uint32_t i = 0; i < 480u; ++i) {
            const uint32_t heard = ring[(at + i) % kRingFrames];
            CHECK(heard == 0u ? tick > 500 : heard == last + 1u); /* all of it, in order, never again */
            if (heard != 0u) last = heard;
        }
        at = (at + 480u) % kRingFrames;
        cleared = clear_played(cleared, at, clear);
        CHECK(cleared == at);
    }
    CHECK(last == number && std::count(ring.begin(), ring.end(), 0u) == kRingFrames);
    CHECK(clear_played(cleared, at, clear) == at && clear_played(5u, kRingFrames, clear) == 5u);
}

static double through(double hz, double size, double constant = 0) {
    HighPass f;
    double top = 0;
    for (int i = 0; i < 96000; ++i) {
        const int32_t y =
            f.step(static_cast<int32_t>(std::lround(constant + size * std::sin(2 * M_PI * hz * i / 48000))));
        if (i > 48000) top = std::max(top, std::abs(static_cast<double>(y)));
    }
    return top / size;
}
/* 12 dB more, and never past full scale. */
static void microphone_level() {
    for (int64_t s = INT32_MIN; s <= INT32_MAX; s += 65521) {
        const int64_t wanted = std::clamp<int64_t>(s * 4, -int64_t(INT32_MAX), INT32_MAX);
        CHECK(std::abs(louder(static_cast<int32_t>(s)) - wanted) <= 3);
    }
    CHECK(louder(0) == 0 && louder(INT32_MIN) == -INT32_MAX && louder(INT32_MAX) == INT32_MAX);
    CHECK(louder(-256) == -1024 && louder(256) == 1024);
}

/* What the chip delivers, told apart: a click while the supply comes up, one bad sample, and a sound that is too loud. */
static void microphone_notes() {
    uint64_t frame = 0;
    CHECK(!recorded_at(100u, 101u, frame) && recorded_at(100u, 100u, frame) && frame == 100u);
    CHECK(recorded_at(kRingFrames + 5u, 5u, frame) && frame == kRingFrames + 5u);
    CHECK(recorded_at(kRingFrames + 5u, 6u, frame) && frame == 6u);
    /* By the frame's own time, not by the time of the question. */
    CHECK(!settled(kMicrophoneSettleFrames + 1000u, kMicrophoneSettleFrames - 1u));
    CHECK(settled(kMicrophoneSettleFrames + 1000u, kMicrophoneSettleFrames));
    CHECK(settled(100ull * kRingFrames, 0u) && settled(100ull * kRingFrames, kRingFrames - 1u));

    constexpr int32_t kUnit = 1 << 8, kLimit = 1 << 21; /* of 24 bits: from here on 12 dB more are too much */
    MicrophoneNotes n;
    for (uint32_t i = 0; i < 48000u; ++i)
        n.add((i % 100u < 50u ? 40000 : -40000) * kUnit, i);
    CHECK(n.loudest == 40000u && n.jump == 80000u && n.clipped == 0u && n.rows == 0u && n.last_ms == 0u);
    n.add(-8388608 * kUnit, 48000u); /* one bad sample */
    n.add(40000 * kUnit, 48001u);
    CHECK(n.loudest == 8388608u && n.jump == 8428608u && n.clipped == 1u && n.rows == 1u && n.longest == 1u &&
          n.first_ms == 1000u && n.last_ms == 1000u);
    for (uint32_t i = 0; i < 30u; ++i) /* a loud sound, both ways */
        n.add((i < 15u ? kLimit : -kLimit) * kUnit, 96000u + i * 48u);
    n.add(0, 98000u);
    CHECK(n.clipped == 31u && n.rows == 2u && n.longest == 30u && n.first_ms == 1000u && n.last_ms == 2029u);
}

static void high_pass() {
    CHECK(std::abs(through(300, 1e6) - std::sqrt(0.5)) < 0.002);
    CHECK(through(30, 1e6) < 0.0102 && through(3000, 1e6) > 0.98 &&
          through(3000, 1e6) < 1.001);      /* 16 samples a period miss the peak */
    CHECK(through(1000, 1000, 1e6) < 1.01); /* the constant is gone */
    CHECK(through(1000, 8388607) < 1.01);
    HighPass f;
    int32_t y = 1;
    for (int i = 0; i < 48000; ++i)
        y = f.step(-8388608);
    CHECK(y == 0);
    for (int i = 0; i < 200000; ++i) /* the worst case for the numbers inside */
        CHECK(std::abs(f.step((i / 7) % 2 ? 8388607 : -8388608)) < 4 * 8388608);
}

static void average_limit() {
    AverageLimit a;
    const uint64_t top = 65536u << 7;
    const auto seconds = [&](double s, uint64_t square) {
        for (int i = 0; i < s * 48000 / 512; ++i)
            a.add(square * 1024u, 1024u, 512u, 65536u);
    };
    seconds(60, top * top / 9); /* just below, louder than most music (-9.5 dB): untouched */
    CHECK(a.factor() == AverageLimit::kFull);
    seconds(3, top * top); /* a square wave at the limit */
    CHECK(a.factor() < AverageLimit::kFull * 6 / 10);
    seconds(20, top * top);
    CHECK(a.factor() < AverageLimit::kFull / 50);
    seconds(60, 0);
    CHECK(a.factor() == AverageLimit::kFull);
    /* With the volume behind it, as in the driver: a steady tone at full scale ends at -12.3 dB at the amplifiers, a square wave, too. */
    for (const uint64_t part : {2u, 1u}) {
        AverageLimit t;
        double level = 0;
        for (int i = 0; i < 30 * 48000 / 512; ++i) {
            const uint64_t f = t.factor(), square = (top * f >> 16) * (top * f >> 16) / part;
            t.add(square * 1024u, 1024u, 512u, 65536u);
            level = 10 * std::log10(double(square) / double(top * top)) - 3.3;
        }
        CHECK(level < -11.8 && level > -13.5);
    }
    a.add(~0ull, 0u, 0u, 65536u);
    a.add(top * top * 8192u, 8192u, ~0u, ~0u);
    CHECK(a.factor() <= AverageLimit::kFull);
}

int main() {
    loop_clock();
    played_once();
    high_pass();
    microphone_level();
    microphone_notes();
    average_limit();
    rt();
    gains();
    volumes();
    ramp();
    output();
    input();
    position();
}
