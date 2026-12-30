// SPDX-License-Identifier: MIT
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

/* The hands-on tests: no sample above 8000 / 65536 of full scale (-18.3 dB), except in the speakers' test, where the gain field is the
 * only limit. Together with the field's own 8000 and the buffer's -10 dB it is -46.6 dB, and the speakers are not heard. */
inline constexpr uint32_t kTestCap = 8000u;

/* What an output may do. Volume 0 is silence; the others are the upper steps of calc::volume_gain(), 0.376 dB each. */
struct Range {
    uint32_t top;   /* of 65536, for every sample */
    uint32_t steps; /* of the volume control */
    uint32_t start;
    uint32_t first; /* the most until something has been heard since the start of macOS */
    int32_t max_db; /* 16.16, of `top` */
    constexpr int32_t min_db() const noexcept {
        return max_db - static_cast<int32_t>(static_cast<int64_t>(steps) * 24660375 / 1000);
    }
};
/* The volume's first position, and the most that is taken over while it is not known for whom it was meant: Volumes. */
struct Place {
    uint32_t start, most;
};
/* The speakers with a jack beside them. The samples may be full scale, the limit is the gain field (kGainFieldSpeakers): there is one limit
 * at a time, and tenths_at_amplifiers() tells what comes out. The top is -3.3 dB at the amplifiers. */
inline constexpr Range kSpeakers = {65536u, 176u, 88u, 9742u, 0};
/* Their curve. macOS shows (position / 176) squared, so 88, 124, 152 and 176 are 25, 50, 75 and 100 %: -19.9, -13.1, -7.8 and -3.3 dB at the
 * amplifiers, where a user could hear -28.3 dB barely and found -22.2 dB not very loud. A step is 0.19 dB from 88 on and 0.28 dB below. The
 * control's dB, which it shares with the headphones, are only right for them. */
inline constexpr uint32_t speakers_curve(uint32_t v) noexcept {
    if (v == 0u || v > kSpeakers.steps) return 0u;
    const uint32_t at = v >= 88u ? 22528u + 128u * v : 33792u - 192u * (88u - v), part = at & 255u;
    const uint32_t low = calc::volume_gain(at >> 8);
    return part == 0u ? low : low + ((calc::volume_gain((at >> 8) + 1u) - low) * part >> 8);
}
inline constexpr uint32_t speakers_gain(uint32_t v, uint32_t cap) noexcept {
    return static_cast<uint32_t>(
        static_cast<uint64_t>(speakers_curve(v)) * (cap < kSpeakers.top ? cap : kSpeakers.top) >> 16);
}
/* Until it is known better, the speakers get at most -10.3 dB. */
inline constexpr Place kPlace = {kSpeakers.start, 139u};
/* The headphones have a position of their own. Their top is -28.3 dB, which is not loud, with malum_audio_loud=1
 * Android's, -1.3 dB. Both start at -37.4 dB, Linux's level for them, and get at most -28.3 dB until it is known better. */
inline constexpr Place kPlug = {152u, 176u}, kPlugLoud = {80u, 104u};
inline constexpr Place place_of(bool headphones, bool loud) noexcept {
    return !headphones ? kPlace : loud ? kPlugLoud : kPlug;
}
/* Headphones, only while no amplifier can be switched on (jack::Mode::Headphones). The top is Linux's level after its start. 8000 is
 * not loud: macOS's slider gives that in its middle, and there it starts. A louder volume that macOS
 * remembers is refused, see allowed(). */
inline constexpr uint32_t kHeardLevel = 8000u;
inline constexpr Range kHeadphones = {65536u, 160u, 111u, kHeardLevel, 0};

/* The same with malum_audio_loud=1: the gains behind the samples are then stock Android's for a headset, -0.3 dB and -1 dB, together 27 dB
 * more than the -18.3 and -10 dB of kHeadphones. The top is Android's, 66 dB below it the lowest step. The start and what may come before
 * anything has been heard are as loud as they are there; its top is at a third of macOS's slider. */
inline constexpr Range kHeadphonesLoud = {65536u, 176u, 55u, 358u, 0};

inline constexpr uint32_t output_cap(const Range &r, uint32_t wanted, bool given) noexcept {
    return given && wanted < r.top ? wanted : r.top;
}
/* The only way to a gain (Q0.16). A volume outside the control's range is silence. */
inline constexpr uint32_t output_gain(const Range &r, int64_t volume, bool muted, uint32_t cap) noexcept {
    if (muted || volume <= 0 || volume > static_cast<int64_t>(r.steps)) return 0u;
    const uint32_t limit = cap < r.top ? cap : r.top;
    const uint32_t v = static_cast<uint32_t>(volume) + 176u - r.steps;
    return static_cast<uint32_t>((static_cast<uint64_t>(calc::volume_gain(v)) * limit) >> 16);
}

/* May the volume become `gain` now? macOS sets the volume that it remembers before anything plays; what was a normal position under
 * another limit can be much too loud. So louder than r.first is only for somebody who has heard something since the start. */
inline constexpr bool allowed(const Range &r, uint32_t gain, bool heard) noexcept {
    return heard || gain <= r.first;
}

/* The volumes of speakers and headphones, which share one control. Ears come first: what may have been meant for the speakers never becomes
 * the headphones' volume. macOS sets the volume that it remembers, whosever it was, when it starts and when coreaudiod starts again, and
 * nothing tells that from the user's hand. Each output keeps its position from one stream to the next. Only the first sound since the start
 * of macOS begins at Place::start, and half a second later it rises to the position, within a second. */
class Volumes {
  public:
    /* So many ticks of sound that really came out, of however many streams: 2 s, longer than a finger that is still on the slider when the
     * plug goes in. */
    static constexpr uint32_t kHeardTicks = 200u, kFirstTicks = 50u;
    enum class Jack : uint32_t { Empty, Plugged, Unclear };

    void begin(bool loud, uint32_t cap) noexcept {
        *this = {};
        cap_ = cap;
        for (uint32_t i = 0u; i < 2u; ++i) {
            place_[i] = place_of(i != 0u, loud);
            position_[i] = limit_[i] = place_[i].start;
        }
        proven_ = place_[1].most;
    }
    /* At every start, and with `changed` when the plug has gone in or out. The control must then show position(). */
    void use(bool headphones, bool changed) noexcept {
        if (changed || headphones != this->headphones()) heard_ = 0u;
        output_ = headphones ? 1u : 0u;
        shown_ = false;
    }
    void shown(bool yes) noexcept { shown_ = yes; }
    /* At every tick with sound. */
    void sounds() noexcept {
        if (heard_ < kHeardTicks) ++heard_;
        if (first_[output_] < kFirstTicks)
            ++first_[output_];
        else if (limit_[output_] < kSpeakers.steps)
            ++limit_[output_];
        if (output_ != 0u && limit_[1] >= position_[1] && at_ < kHeardTicks && ++at_ == kHeardTicks &&
            position_[1] > proven_)
            proven_ = position_[1];
    }
    /* The user, or macOS, moves the control while a stream runs. `sure`: the jack says the same as headphones(). False: refused, or not all
     * of it; the control must show position(). */
    bool take(uint32_t value, bool sure) noexcept {
        if (value > kSpeakers.steps) return false;
        if (!sure || output_ == 0u) {
            if (!sure && value < position_[1])
                headphones_to(value); /* louder is for the speakers alone, quieter for both */
            const bool all = speakers_to(value);
            if (output_ != 0u) shown_ = value == position_[1]; /* the slider may show the speakers' now */
            return all;
        }
        if (value > position_[1] && (!shown_ || heard_ < kHeardTicks)) return false;
        headphones_to(value);
        shown_ = true;
        return true;
    }
    /* The same while nothing plays, with what the jack says at that moment. */
    bool take_idle(uint32_t value, Jack jack) noexcept {
        if (value > kSpeakers.steps) return false;
        if (jack == Jack::Empty) {
            if (output_ != 0u) use(false, true);
            return speakers_to(value);
        }
        if (jack == Jack::Unclear) {
            /* Before the first sound it may be the headphones' own from before: they get at most Place::most of it. */
            if (first_[0] == 0u && first_[1] == 0u && value > position_[1])
                headphones_to(value < place_[1].most ? value : place_[1].most);
            return take(value, false);
        }
        if (output_ == 0u) { /* it was moved from where the speakers are */
            use(true, true);
            return false;
        }
        /* No louder than they have been for two seconds. More only while something plays. */
        const uint32_t to = value <= position_[1] || value <= proven_ ? value
                            : proven_ > position_[1]                  ? proven_
                                                                      : position_[1];
        if (to > position_[1] && !shown_) return false;
        headphones_to(to);
        shown_ = to == value;
        return shown_;
    }
    bool headphones() const noexcept { return output_ != 0u; }
    uint32_t position() const noexcept { return position_[output_]; }
    uint32_t gain() const noexcept {
        const uint32_t at = position() < limit_[output_] ? position() : limit_[output_];
        return output_ == 0u ? speakers_gain(at, cap_) : output_gain(kHeadphonesLoud, at, false, cap_);
    }

  private:
    bool speakers_to(uint32_t value) noexcept {
        const bool all = limit_[0] >= kSpeakers.steps || value <= place_[0].most;
        position_[0] = all ? value : place_[0].most;
        return all;
    }
    void headphones_to(uint32_t value) noexcept {
        if (value > position_[1]) at_ = 0u;
        position_[1] = value;
    }
    Place place_[2] = {};
    uint32_t position_[2] = {}, limit_[2] = {}, first_[2] = {}; /* limit_: rises after the first sound */
    uint32_t output_ = 0u, heard_ = 0u, cap_ = 0u;
    uint32_t proven_ = 0u, at_ = 0u; /* the loudest that the headphones have played at for kHeardTicks */
    bool shown_ = false;
};

/* A mix may exceed full scale and would then pass the gain too loud: the last word on every sample. `limit`, of 65536, is the gain,
 * so that a low volume stays low whatever a program sends. */
inline constexpr int32_t limit_sample(int32_t s, uint32_t limit) noexcept {
    constexpr int32_t kFull = (1 << (kSampleBits - 1u)) - 1;
    const int32_t top = limit >= 65536u ? kFull : static_cast<int32_t>(limit << (kSampleBits - 1u - 16u));
    return s > top ? top : s < -top ? -top : s;
}

/* The gain moves at most by the whole range in 50 ms: where it is after `frames` more frames. */
inline constexpr uint32_t kRampFrames = kRateHz / 20u;

inline constexpr uint32_t next_gain(uint32_t from, uint32_t target, uint32_t frames, uint32_t top) noexcept {
    const uint64_t step = (static_cast<uint64_t>(frames) * top + kRampFrames - 1u) / kRampFrames;
    if (from < target) return target - from > step ? static_cast<uint32_t>(from + step) : target;
    return from - target > step ? static_cast<uint32_t>(from - step) : target;
}

/* The loudest gain whose samples can still be on their way: the ring holds 256 ms, and what is remembered here is between one and two
 * times kKeepTicks old at most. The mixing thread calls raise(), the timer the rest. */
class Loudest {
  public:
    static constexpr uint32_t kKeepTicks = 50u;
    static_assert(kKeepTicks * kTickMs * kRateHz / 1000u > kRingFrames);
    void raise(uint32_t gain) noexcept { /* before the samples are written */
        uint32_t now = __atomic_load_n(&now_, __ATOMIC_RELAXED);
        while (gain > now &&
               !__atomic_compare_exchange_n(&now_, &now, gain, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        }
    }
    uint32_t tick() noexcept {
        if (++ticks_ >= kKeepTicks) {
            ticks_ = 0u;
            before_ = __atomic_exchange_n(&now_, 0u, __ATOMIC_ACQ_REL);
        }
        const uint32_t now = __atomic_load_n(&now_, __ATOMIC_ACQUIRE);
        return now > before_ ? now : before_;
    }

  private:
    uint32_t now_ = 0u, before_ = 0u, ticks_ = 0u;
};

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

/* The time at which the stream passed the start of its ring, from positions that are read every tick. A position moves in
 * the steps of the DMA's bursts, so each measurement is off by up to one of them; CoreAudio would hear that as a wavering
 * clock. This takes an eighth of each deviation, and follows the crystal's real rate slowly. Times in nanoseconds. */
class LoopClock {
  public:
    void begin(uint64_t start) noexcept {
        at_ = start;
        period_ = kNominal;
    }
    uint64_t next(uint64_t measured) noexcept {
        const uint64_t expected = at_ + period_;
        const int64_t off = static_cast<int64_t>(measured - expected);
        if (off > kLost || off < -kLost) { /* not a burst: the tick was away, or the stream was */
            at_ = measured > at_ ? measured : at_ + 1u;
            period_ = kNominal;
            return at_;
        }
        const int64_t rate = static_cast<int64_t>(period_) + off / 64;
        const int64_t most = static_cast<int64_t>(kNominal / 1000u); /* no crystal is further off */
        const int64_t low = static_cast<int64_t>(kNominal) - most,
                      high = static_cast<int64_t>(kNominal) + most;
        period_ = static_cast<uint64_t>(rate < low ? low : rate > high ? high : rate);
        at_ = expected + static_cast<uint64_t>(off / 8);
        return at_;
    }

  private:
    static constexpr uint64_t kNominal = kRingFrames * 1000000000ull / kRateHz;
    static constexpr int64_t kLost = 3000000;
    uint64_t at_ = 0u, period_ = kNominal;
};

/* The part of the ring that has been played since `from`, to be silenced, so that sound is only ever ahead of the
 * hardware: if programs stop writing, it plays what there is and then silence. If this driver stops, too, what was still
 * ahead repeats, about 100 ms in every round of the ring; for a panic there is hw::mute(). `at` is where the hardware
 * reads now; it has fetched a little more than that, never less. In frames; calls clear(first, count) up to twice. */
template <class Clear> inline uint32_t clear_played(uint32_t from, uint32_t at, Clear clear) noexcept {
    if (from >= kRingFrames || at >= kRingFrames) return from;
    if (at < from) {
        clear(from, kRingFrames - from);
        from = 0u;
    }
    if (at > from) clear(from, at - from);
    return at;
}

/* The speakers cannot play what is below 300 Hz, they only move and get warm from it. Butterworth, 2nd order, with 8
 * more bits than a sample; it takes away a constant voltage, too. */
class HighPass {
  public:
    int32_t step(int32_t x) noexcept {
        const int64_t in = static_cast<int64_t>(x) * 256;
        const int64_t sum = kB * (in - 2 * x1_ + x2_) + kA1 * y1_ - kA2 * y2_ + rest_;
        const int64_t y = sum >> kBits;
        rest_ = sum - (y << kBits); /* without it, quiet low tones would end in a small constant */
        x2_ = x1_;
        x1_ = in;
        y2_ = y1_;
        y1_ = y;
        return static_cast<int32_t>((y + 128) >> 8);
    }
    void reset() noexcept { *this = {}; }

  private:
    /* 300 Hz at 48 kHz, times 2^28 */
    static constexpr uint32_t kBits = 28u;
    static constexpr int64_t kB = 261084055, kA1 = 521966747, kA2 = 253934019;
    int64_t x1_ = 0, x2_ = 0, y1_ = 0, y2_ = 0, rest_ = 0;
};

/* Peaks are limited sample by sample, heat is not a matter of peaks: when the mean square over about a second is more
 * than an eighth of the square of the peak limit (-9 dB), the volume goes down by 3 dB a second, and comes back
 * slowly. At the amplifiers that is -12.3 dB. Linux has no such limit, and loud music (about -9 dB, an estimate) does
 * no harm there at this level. Low tones are gone here before this measures. So music and games stay as they are, and
 * a steady tone at full scale (-3 dB) goes down by 6 dB. A guess all the same: nothing says what these speakers
 * stand. */
class AverageLimit {
  public:
    static constexpr uint32_t kFull = 65536u;
    static constexpr uint64_t kPart = 8u;
    uint32_t factor() const noexcept { return factor_; }
    void reset() noexcept { *this = {}; }
    /* `sum`: squares of `count` samples of 24 bits after the volume, all channels; `frames`: how long that is. */
    void add(uint64_t sum, uint32_t count, uint32_t frames, uint32_t cap) noexcept {
        if (count == 0u || frames == 0u) return;
        if (frames > kRateHz / 4u) frames = kRateHz / 4u;
        const int64_t now = static_cast<int64_t>(sum / count), was = static_cast<int64_t>(mean_);
        mean_ = static_cast<uint64_t>(was + (now - was) / static_cast<int64_t>(kRateHz) * frames);
        const uint64_t top = static_cast<uint64_t>(cap < kSpeakers.top ? cap : kSpeakers.top)
                             << (kSampleBits - 17u);
        if (mean_ > top * top / kPart) {
            factor_ -= static_cast<uint32_t>(static_cast<uint64_t>(factor_) * 3u * frames / (10u * kRateHz));
        } else {
            const uint32_t more = factor_ + factor_ / 8u * frames / kRateHz + 1u;
            factor_ = more < kFull ? more : kFull;
        }
    }

  private:
    uint64_t mean_ = 0u;
    uint32_t factor_ = kFull;
};

/* A sample of the real microphone, of the 32 bits in the ring. Speech arrives at -30 to -37 dBFS after the preamp, so 12 dB
 * more. The first tenth of a second is the microphone's supply coming up, not sound. */
inline constexpr uint32_t kMicrophoneSettleFrames = kRateHz / 10u;
inline constexpr int32_t louder(int32_t s) noexcept {
    constexpr int32_t kTop = INT32_MAX / 4;
    return s > kTop ? INT32_MAX : s < -kTop ? -INT32_MAX : s * 4;
}

/* The frame at `index` of the ring was recorded this many frames after the start, if the hardware is at `age` now. False: it has
 * not been recorded yet. */
inline constexpr bool recorded_at(uint64_t age, uint32_t index, uint64_t &frame) noexcept {
    const uint64_t back = (age % kRingFrames + kRingFrames - index) % kRingFrames;
    if (back > age) return false;
    frame = age - back;
    return true;
}
/* What a program may have of it: nothing from the time in which the supply comes up, however late it asks. */
inline constexpr bool settled(uint64_t age, uint32_t index) noexcept {
    uint64_t frame = 0u;
    return recorded_at(age, index, frame) && frame >= kMicrophoneSettleFrames;
}

/* What the chip delivered since the start of the stream, in numbers only. A sound that is too loud is a row of samples at the
 * limit, many times; a bad bit on the way from the power chip is one sample alone, with a jump before and after it. */
struct MicrophoneNotes {
    uint32_t loudest = 0u;                /* of 8388608, before the 12 dB */
    uint32_t clipped = 0u, rows = 0u;     /* samples that the 12 dB take over the limit, and how often in a row */
    uint32_t longest = 0u, jump = 0u;     /* the longest row; the largest step from one sample to the next, of 16777216 */
    uint32_t first_ms = 0u, last_ms = 0u; /* the first and the last of them, after the start */
    int32_t before = 0;
    uint32_t row = 0u;
    bool any = false;

    /* `s` as in the ring, 32 bits. */
    void add(int32_t s, uint64_t frame) noexcept {
        const int32_t now = s >> (32u - kSampleBits);
        const uint32_t size = static_cast<uint32_t>(now < 0 ? -now : now);
        if (size > loudest) loudest = size;
        const uint32_t step = static_cast<uint32_t>(now > before ? now - before : before - now);
        if (any && step > jump) jump = step;
        before = now;
        any = true;
        if (louder(s) != INT32_MAX && louder(s) != -INT32_MAX) {
            row = 0u;
            return;
        }
        const uint32_t ms = static_cast<uint32_t>(frame * 1000u / kRateHz);
        if (clipped++ == 0u) first_ms = ms;
        last_ms = ms;
        if (row++ == 0u) ++rows;
        if (row > longest) longest = row;
    }
};

/* The microphone of the simulation: a 480 Hz sine at -20 dBFS. Its period of 100 frames does not divide the ring, so
 * old samples that are read again show as a jump. */
inline constexpr uint32_t kTonePeriod = 100u;
inline constexpr int32_t kToneQuarter[26] = {
    0,         13484161,  26915107,  40239831,  53405747,  66360894,  79054146,  91435407,  103455814,
    115067928, 126225922, 136885759, 147005372, 156544821, 165466459, 173735077, 181318041, 188185427,
    194310130, 199667980, 204237832, 208001650, 210944581, 213055010, 214324608, 214748365};

inline constexpr int32_t kTonePeak = kToneQuarter[25];

inline constexpr int32_t tone(uint64_t frame) noexcept {
    const uint32_t p = static_cast<uint32_t>(frame % kTonePeriod);
    const uint32_t q = p % 50u;
    const int32_t v = kToneQuarter[q <= 25u ? q : 50u - q];
    return p < 50u ? v : -v;
}

} // namespace malum::mt6893_audio
