// SPDX-License-Identifier: MIT
#pragma once
/* The hands-on audio test, malum_audio_test=N: plays and records through the driver itself, without CoreAudio, so that the
 * small restore environment is enough. It says on the panel what to do and logs what it measured. What was heard, only the
 * listener knows.
 *
 * `Out` is the real driver, a simulation (mt6893_audio_test.cpp) or the model in the host tests:
 *   bool start(bool record);  bool tick(bool record);  void stop(bool record);  void rest();  bool quiesce();
 *   bool position(bool record, uint32_t &frame);
 *   int32_t *ring(bool record);  void wrote(uint32_t first, uint32_t count);  void will_read(uint32_t first, uint32_t count);
 *   void alive(bool sounds);         at every turn; Guard watches it from another thread
 *   bool silenced();                 Guard has fired
 *   bool set_up_jack();              from the beginning, as at the start of the machine; not with the speakers on
 *   bool look();                     instead of tick() while nothing plays: only the jack
 *   bool reading(Reading &);         what passes the chip now
 *   bool monitors(Reading &);        the same, but only the front end's part of it, which is quick
 *   bool snapshot(Snapshot &);       the registers, while it runs
 *   bool amplifiers(uint32_t &);     their registers "on", left in 7:0, right in 15:8. False: not as they should be now
 *   void wall(uint32_t part);        from the next tick() the gain field goes up to kTestWalls[part]
 *   bool amplifier_state(AmplifierState &);
 *   void other_word(bool);           from the next start(): the word setting that is not in use, or the usual one again
 *   jack::State plug();  uint64_t now_us();  void sleep_ms(uint32_t);
 *   void show(const char *big, const char *big2);  void say(const char *format, ...) */

#include "mt6893_audio_afe.hpp"
#include "mt6893_audio_codec.hpp"
#include "mt6893_audio_jack.hpp"
#include "mt6893_audio_policy.hpp"
#include "mt6893_audio_proof.hpp"

namespace malum::mt6893_audio::test {

enum class Do : uint8_t {
    Off,  /* the stream and the codec */
    Play, /* the tone, or silence with level 0 */
    Coarse, /* the tone with only the top 8 bits of each word used: if the front end reads the word otherwise, silence */
    Plug,     /* silence until the jack is as wanted, or the time is over */
    PlugBeep, /* the same with short tones */
    Beep,     /* short tones, and the jack stays as wanted */
    Louder, /* silence, and the text that it gets louder. Who pulls out only now has heard the Rise before. This and Rise are left out once something was heard */
    Rise, /* long tones with soft starts, until the listener pulls out: heard. What follows is as loud as that */
    Measure, /* the tone with the other word setting, only to log what the chip makes of it: last, with nothing plugged in */
    Cut,     /* the tone, and after a second the stop of a halt, which is for good: last */
    Hang, /* the tone, and after a second this thread does nothing for so long: Guard must end the tone. Then only Look */
    Look, /* without a stream: until the jack is as wanted. Help from set_up_jack() comes late, and counts as a failure */
    Record,
    SetUp, /* the plug detection is set up again, with the plug in: it must never look empty */
};
inline constexpr uint8_t kLeft = 1u, kRight = 2u, kBoth = 3u;

struct Step {
    const char *big, *big2; /* capital letters and spaces: mt6893_guide_proto.hpp */
    Do what;
    uint8_t seconds;
    uint8_t level = 0u; /* sixteenths of malum_audio_cap */
    uint8_t side = kBoth;
    jack::State want = jack::State::Unknown; /* Unknown: any */
    bool part = false;                       /* a new part: only if everything before was right */
    uint8_t wall = 0u;                       /* of kTestWalls, for the speakers' test */
};

inline constexpr auto kEmpty = jack::State::Empty, kPlugged = jack::State::Plugged;

inline constexpr Step kJackEmpty[] = {
    {"NOTHING IN", "THE JACK", Do::Plug, 30u, 0u, kBoth, kEmpty},
    {"WAIT", "ONE MINUTE", Do::Play, 60u, 0u, kBoth, kEmpty},
    {"PLUG IN", "ONE", Do::Plug, 20u, 0u, kBoth, kPlugged},
    {"PULL OUT", "ONE", Do::Plug, 20u, 0u, kBoth, kEmpty},
    {"PLUG IN", "TWO", Do::Plug, 20u, 0u, kBoth, kPlugged},
    {"PULL OUT", "TWO", Do::Plug, 20u, 0u, kBoth, kEmpty},
    {"PLUG IN", "THREE", Do::Plug, 20u, 0u, kBoth, kPlugged},
    {"PULL OUT", "THREE", Do::Plug, 20u, 0u, kBoth, kEmpty},
    {"PLUG IN", "FOUR", Do::Plug, 20u, 0u, kBoth, kPlugged},
    {"PULL OUT", "FOUR", Do::Plug, 20u, 0u, kBoth, kEmpty},
    {"PLUG IN", "FIVE", Do::Plug, 20u, 0u, kBoth, kPlugged},
    {"PULL OUT", "FIVE", Do::Plug, 20u, 0u, kBoth, kEmpty},
};
inline constexpr Step kJackPlugged[] = {
    {"LEAVE IT IN", "", Do::Play, 10u, 0u, kBoth, kPlugged},
    {"PULL OUT", "ONE", Do::Plug, 20u, 0u, kBoth, kEmpty},
    {"PLUG IN", "ONE", Do::Plug, 20u, 0u, kBoth, kPlugged},
    {"PULL OUT", "TWO", Do::Plug, 20u, 0u, kBoth, kEmpty},
    {"PLUG IN", "TWO", Do::Plug, 20u, 0u, kBoth, kPlugged},
};
/* The codec goes on and off, and every new kind of sound comes first, while nobody has them on. */
inline constexpr Step kHeadphones[] = {
    {"HEADPHONES IN", "NOT ON EARS", Do::Plug, 45u, 0u, kBoth, kPlugged},
    {"ANY CLICK", "", Do::Off, 4u},
    {"ANY CLICK", "NOT ON EARS", Do::Play, 4u, 0u, kBoth, kPlugged},
    {"TONE A", "NOT ON EARS", Do::Coarse, 3u, 16u},
    {"PAUSE", "", Do::Play, 2u},
    {"TONE B", "NOT ON EARS", Do::Play, 3u, 4u},
    {"PAUSE", "", Do::Play, 2u},
    {"TONE C", "NOT ON EARS", Do::Play, 3u, 16u},
    {"IF ALL QUIET", "PUT THEM ON", Do::Play, 20u},
    {"LEFT", "", Do::Play, 3u, 16u, kLeft},
    {"PAUSE", "", Do::Play, 2u},
    {"RIGHT", "", Do::Play, 3u, 16u, kRight},
    {"PAUSE", "", Do::Play, 2u},
    {"BOTH", "", Do::Play, 3u, 16u},
    {"TAKE THEM OFF", "", Do::Play, 12u},
    {"TONE STOPS", "THEN SILENCE", Do::Cut, 5u, 16u},
};
inline constexpr Step kSpeakers[] = {
    {"NOTHING IN", "THE JACK", Do::Plug, 30u, 0u, kBoth, kEmpty},
    {"SILENCE", "ANY HISS", Do::Play, 5u, 0u, kBoth, kEmpty},
    {"TONE A", "", Do::Play, 1u, 4u},
    {"PAUSE", "", Do::Play, 3u},
    {"TONE B", "", Do::Play, 1u, 8u},
    {"PAUSE", "", Do::Play, 3u},
    {"TONE C", "", Do::Play, 1u, 16u},
    {"PAUSE", "", Do::Play, 3u},
    {"LEFT", "", Do::Play, 1u, 16u, kLeft},
    {"PAUSE", "", Do::Play, 3u},
    {"RIGHT", "", Do::Play, 1u, 16u, kRight},
    {"PAUSE", "", Do::Play, 3u},
    {"PLUG IN", "NOT ON EARS", Do::PlugBeep, 30u, 8u, kBoth, kPlugged},
    {"SPEAKERS", "MUST BE OFF", Do::PlugBeep, 6u, 8u},
    {"PULL OUT", "", Do::PlugBeep, 30u, 8u, kBoth, kEmpty},
    {"SPEAKERS", "ON AGAIN", Do::PlugBeep, 5u, 8u},
    {"TONE STOPS", "THEN SILENCE", Do::Cut, 5u, 8u},
};
inline constexpr Step kMicrophone[] = {
    {"BE QUIET", "", Do::Record, 6u},
    {"TALK NOW", "", Do::Record, 10u},
    {"BE QUIET", "AGAIN", Do::Record, 6u},
};

/* The headphones first: whoever tests the speakers wants to know that this works. */
inline constexpr Step kHang[] = {
    {"HEADPHONES IN", "NOT ON EARS", Do::Plug, 45u, 0u, kBoth, kPlugged},
    {"TONE STOPS", "AFTER A MOMENT", Do::Hang, 5u, 16u},
};

/* Everything for headphones in one run, the sound first. A plug that is not seen gets a new set-up of the detection, so
 * that it holds nothing back; whether the detection sees each by itself is the business of the end. Whoever does not pull
 * out when asked "all clean" ends the run, and the last tone waits until nobody has them on: pulled out and put in again. */
inline constexpr Step kAllHeadphones[] = {
    {"PLUG IN", "NOT ON EARS", Do::Plug, 60u, 0u, kBoth, kPlugged},
    {"ANY CLICK", "NOT ON EARS", Do::Off, 2u, 0u, kBoth, jack::State::Unknown, true},
    {"ANY CLICK", "NOT ON EARS", Do::Play, 2u, 0u, kBoth, kPlugged},
    {"TONE A", "NOT ON EARS", Do::Coarse, 2u, 16u},
    {"PAUSE", "", Do::Play, 1u},
    {"TONE B", "NOT ON EARS", Do::Play, 2u, 4u},
    {"PAUSE", "", Do::Play, 1u},
    {"TONE C", "NOT ON EARS", Do::Play, 2u, 16u},
    {"ALL CLEAN", "THEN PULL OUT", Do::Plug, 30u, 0u, kBoth, kEmpty},
    {"PLUG IN", "THEN PUT ON", Do::Plug, 45u, 0u, kBoth, kPlugged, true},
    {"PUT THEM ON", "", Do::Play, 5u},
    {"LEFT", "", Do::Play, 2u, 16u, kLeft},
    {"PAUSE", "", Do::Play, 1u},
    {"RIGHT", "", Do::Play, 2u, 16u, kRight},
    {"PAUSE", "", Do::Play, 1u},
    {"BOTH", "", Do::Play, 2u, 16u},
    {"TAKE THEM OFF", "AND PULL OUT", Do::Plug, 45u, 0u, kBoth, kEmpty},
    {"PLUG IN", "NOT ON EARS", Do::Plug, 45u, 0u, kBoth, kPlugged, true},
    {"TONE STOPS", "AFTER A MOMENT", Do::Hang, 4u, 16u},
    {"PULL OUT", "ONE", Do::Look, 20u, 0u, kBoth, kEmpty, true},
    {"PLUG IN", "ONE", Do::Look, 20u, 0u, kBoth, kPlugged},
    {"PULL OUT", "TWO", Do::Look, 20u, 0u, kBoth, kEmpty},
    {"PLUG IN", "TWO", Do::Look, 20u, 0u, kBoth, kPlugged},
    {"PULL OUT", "THREE", Do::Look, 20u, 0u, kBoth, kEmpty},
    {"PLUG IN", "THREE", Do::Look, 20u, 0u, kBoth, kPlugged},
};
/* With malum_audio_cap=65536: here the gain field alone limits the sound. At the amplifiers' input the tones have -34, -28, -22 and, only
 * after "clean" has been said with the plug, which must switch the speakers off, too, -16 dB. From Linux at the same levels a user heard
 * (12-27): -28 perhaps, "so low"; -22 "not very loud". The microphone listens. */
inline constexpr auto kAnyJack = jack::State::Unknown;
inline constexpr Step kAllSpeakers[] = {
    {"NOTHING IN", "THE JACK", Do::Plug, 60u, 0u, kBoth, kEmpty},
    {"SILENCE", "ANY HISS", Do::Play, 4u, 0u, kBoth, kEmpty},
    {"TONE A", "", Do::Play, 3u, 8u},
    {"PAUSE", "", Do::Play, 2u},
    {"TONE B", "", Do::Play, 3u, 16u},
    {"PAUSE", "", Do::Play, 2u},
    {"TONE C", "", Do::Play, 3u, 16u, kBoth, kAnyJack, false, 1u},
    {"ALL CLEAN", "THEN PLUG IN", Do::PlugBeep, 60u, 16u, kBoth, kPlugged, false, 1u},
    {"SPEAKERS", "MUST BE OFF", Do::Beep, 6u, 16u, kBoth, kPlugged, true, 1u},
    {"IF THEY WERE", "PULL OUT", Do::PlugBeep, 60u, 16u, kBoth, kEmpty, false, 1u},
    {"LOUDER NOW", "", Do::Play, 3u, 0u, kBoth, kEmpty, true},
    {"TONE D", "", Do::Play, 3u, 16u, kBoth, kAnyJack, false, 2u},
    {"PAUSE", "", Do::Play, 2u},
    {"LEFT", "", Do::Play, 2u, 16u, kLeft, kAnyJack, false, 1u},
    {"PAUSE", "", Do::Play, 2u},
    {"RIGHT", "", Do::Play, 2u, 16u, kRight, kAnyJack, false, 1u},
    {"PAUSE", "", Do::Play, 2u},
    {"LONG TONE", "", Do::Play, 5u, 16u, kBoth, kAnyJack, false, 1u},
    {"PAUSE", "", Do::Play, 2u},
    {"TONE STOPS", "THEN SILENCE", Do::Cut, 5u, 16u, kBoth, kAnyJack, false, 1u},
};
/* What reaches the amplifiers in a step: tenths of a dB below full scale, out of all gains. */
inline constexpr uint32_t tenths_of(const Step &s, uint32_t cap) noexcept {
    return tenths_at_amplifiers(cap * s.level / 16u, kTestWalls[s.wall], kGainInUse);
}
inline constexpr bool kSpeakersAreSafe = [] {
    uint32_t parts = 0u;
    for (const Step &s : kAllSpeakers) {
        parts += s.part;
        if (s.level != 0u && tenths_of(s, 65536u) < (parts < 2u ? 220u : 160u)) return false;
    }
    return parts == 2u;
}();
static_assert(kSpeakersAreSafe, "never above -22 dB before the user has said clean, and never above -16 dB");

/* Is anything heard at all? The listener answers with the plug, first near the ear and never louder on it than was needed there.
 * With malum_audio_cap=8000: from the level that nobody heard on the handheld to four times that. */
inline constexpr Step kHearing[] = {
    {"PLUG IN", "NOT ON EARS", Do::Plug, 60u, 0u, kBoth, kPlugged},
    {"ANY CLICK", "NOT ON EARS", Do::Play, 4u, 0u, kBoth, kPlugged, true},
    {"FIRST TONE", "NOT ON EARS", Do::Play, 4u, 4u, kBoth, kPlugged, true},
    {"HOLD THEM", "NEAR THE EAR", Do::Play, 6u, 0u, kBoth, kPlugged, true},
    {"IF YOU HEAR IT", "PULL OUT", Do::Rise, 20u, 4u, kBoth, kEmpty, true},
    {"LOUDER NOW", "", Do::Louder, 4u, 0u, kBoth, kEmpty, true},
    {"IF YOU HEAR IT", "PULL OUT", Do::Rise, 20u, 8u, kBoth, kEmpty, true},
    {"LOUDER NOW", "", Do::Louder, 4u, 0u, kBoth, kEmpty, true},
    {"IF YOU HEAR IT", "PULL OUT", Do::Rise, 20u, 16u, kBoth, kEmpty, true},
    {"PLUG IN", "THEN PUT ON", Do::Plug, 45u, 0u, kBoth, kPlugged, true},
    {"PUT THEM ON", "", Do::Play, 6u, 0u, kBoth, kPlugged, true},
    {"LEFT", "", Do::Play, 5u, 16u, kLeft, jack::State::Unknown, true},
    {"PAUSE", "", Do::Play, 2u},
    {"RIGHT", "", Do::Play, 5u, 16u, kRight, jack::State::Unknown, true},
    {"PAUSE", "", Do::Play, 2u},
    {"BOTH", "", Do::Play, 5u, 16u, kBoth, jack::State::Unknown, true},
    {"HEARD ALL", "THEN PULL OUT", Do::Plug, 30u, 0u, kBoth, kEmpty},
    {"MEASURING", "LEAVE IT OUT", Do::Measure, 3u, 4u, kBoth, kEmpty, true},
};

struct Script {
    const Step *steps;
    uint32_t count;
    bool listens; /* the microphone is on, to measure the tones */
};
template <uint32_t N> constexpr Script script_of(const Step (&steps)[N], bool listens = false) noexcept {
    return {steps, N, listens};
}
inline constexpr Script kScripts[] = {
    script_of(kJackEmpty),     script_of(kJackPlugged),       script_of(kHeadphones),
    script_of(kSpeakers),      script_of(kMicrophone),        script_of(kHang),
    script_of(kAllHeadphones), script_of(kAllSpeakers, true), script_of(kHearing)};
inline constexpr uint32_t kTests = sizeof(kScripts) / sizeof(kScripts[0]);

/* What a user makes of the text, for the simulated ones. */
inline constexpr jack::State asked_for(const char *big, const char *big2) noexcept {
    const auto has = [](const char *text, const char *what) {
        for (; *text != '\0'; ++text) {
            const char *a = text, *b = what;
            while (*b != '\0' && *a == *b)
                ++a, ++b;
            if (*b == '\0') return true;
        }
        return false;
    };
    const auto either = [&](const char *what) { return has(big, what) || has(big2, what); };
    if (either("PULL OUT") || either("NOTHING IN")) return jack::State::Empty;
    return either("PLUG IN") || either("HEADPHONES IN") || either("LEAVE IT IN") ? jack::State::Plugged
                                                                                 : jack::State::Unknown;
}

inline constexpr const char *name_of(jack::State s) noexcept {
    return s == jack::State::Empty ? "empty" : s == jack::State::Plugged ? "plugged" : "not clear";
}

/* One word of the ring: 480 Hz at `gain` of 65536, never above the driver's limit. */
inline constexpr int32_t word(uint64_t frame, uint32_t gain, uint32_t cap, bool coarse) noexcept {
    constexpr int32_t kUnused = 1 << (32u - kSampleBits), kCoarse = 1 << 24;
    const int64_t full = static_cast<int64_t>(tone(frame)) * 10; /* tone() is at -20 dB */
    const int32_t s = static_cast<int32_t>(full * static_cast<int64_t>(gain) / (int64_t{65536} * kUnused));
    const int32_t v = limit_sample(s, cap) * kUnused;
    return coarse ? v / kCoarse * kCoarse : v;
}

/* If the thread that plays stands still, the ring repeats what is in it until the watchdog resets the machine, at the
 * run's limit if everything else goes on. This, in a thread of its own, says when to silence the hardware. */
class Guard {
  public:
    static constexpr uint32_t kHangUs = 1000000u;
    bool hangs(uint32_t beat, bool sounds, uint64_t now_us) noexcept {
        if (!sounds || beat != beat_) {
            beat_ = beat;
            since_ = now_us;
            return false;
        }
        return now_us - since_ >= kHangUs;
    }

  private:
    uint32_t beat_ = 0u;
    uint64_t since_ = 0u;
};

template <class Out> class Runner {
  public:
    Runner(Out &out, uint32_t cap) noexcept : out_(out), cap_(cap) {}

    void run(Script script) noexcept {
        uint32_t good = 0u;
        uint32_t ran = 0u;
        bool stopped = false;
        listens_ = speakers_ = script.listens;
        for (uint32_t i = 0u; i < script.count && !dead_; ++i) {
            const Step &s = script.steps[i];
            if (s.part && good != (1u << i) - 1u) {
                out_.say("AUDIO TEST: STOPPED, something before %s %s was not right\n", s.big, s.big2);
                stopped = true;
                break;
            }
            if (over_ && s.what != Do::Look) break;
            out_.show(s.big, s.big2);
            ran = i + 1u;
            const bool ok = step(s, ran);
            if (ok) good |= 1u << i;
        }
        if (playing_) halt(false);
        if (recording_) halt(true);
        out_.rest();
        if (compared_) shot_.tell(out_);
        for (uint32_t i = 0u; i < states_; ++i)
            state_[i].tell(out_, tones_[i].step);
        for (uint32_t i = 0u; i < kept_; ++i) {
            const auto &t = tones_[i];
            t.proof.sum_up(out_, t.step, t.level, t.missing);
            out_.say("AUDIO TEST LEVEL: step %u: -%u.%u dB at the headphone buffer's output\n", t.step,
                     t.tenths / 10u, t.tenths % 10u);
            if (listens_)
                out_.say("AUDIO TEST MICROPHONE: step %u: -%u.%u dB, before it -%u.%u: %s\n", t.step,
                         t.heard / 10u, t.heard % 10u, t.silent / 10u, t.silent % 10u,
                         t.heard + 100u <= t.silent ? "it hears the tone" : "NO TONE");
        }
        for (uint32_t i = 0u; i < ran; ++i)
            if ((good >> i & 1u) == 0u)
                out_.say("AUDIO TEST RESULT: step %u, %s %s: NOT OK\n", i + 1u, script.steps[i].big,
                         script.steps[i].big2);
        out_.say("AUDIO TEST RESULT: %u of %u steps ok\n", static_cast<uint32_t>(__builtin_popcount(good)),
                 script.count);
        out_.show(stopped ? "STOPPED" : "DONE", "");
    }

  private:
    /* So far the ring is written ahead of the hardware: a line on the panel's console takes a while. */
    static constexpr uint32_t kAheadMs = 150u, kAhead = kRateHz / 1000u * kAheadMs;
    static constexpr uint32_t kDrainMs = 500u; /* longer than the ring and what is ahead */
    static constexpr uint32_t kHoldMs = 1000u; /* the jack must stay as wanted for so long */
    /* If it is as wanted from the start, the step before has gone wrong. Then the text stays long enough to follow it. */
    static constexpr uint32_t kUnmovedMs = 5000u;
    static constexpr uint32_t kLoud = 1u << 21;
    /* A plug that is not seen for so long: the detection is set up again, and once more after each kHelpAgainMs. */
    static constexpr uint32_t kLookAtAmplifiers = 10u; /* at this reading of a tone */
    static constexpr uint32_t kHelpMs = 6000u, kLookHelpMs = 14000u, kHelpAgainMs = 4000u;

    bool begin(bool record) noexcept {
        bool &on = record ? recording_ : playing_;
        if (on) return true;
        int32_t *ring = out_.ring(record);
        for (uint32_t i = 0u; i < 2u * kRingFrames; ++i)
            ring[i] = 0;
        out_.wrote(0u, kRingFrames);
        gain_ = 0u;
        recorded_ = loud_until_ = 0u;
        on = out_.start(record);
        if (!on) out_.say("AUDIO TEST: the stream does not start\n");
        return on && (record || (silent() && (start_listening(), true)));
    }
    /* Beside the sound. Whatever goes wrong with it only ends the measuring. */
    void start_listening() noexcept {
        if (!listens_ || recording_) return;
        int32_t *const ring = out_.ring(true);
        for (uint32_t i = 0u; i < 2u * kRingFrames; ++i)
            ring[i] = 0;
        for (uint32_t i = 0u; i < kRingFrames; ++i)
            out_.will_read(i, 1u);
        recording_ = out_.start(true);
        if (!recording_ || !out_.position(true, listened_)) stop_listening();
    }
    void stop_listening() noexcept {
        if (recording_) out_.stop(true);
        recording_ = listens_ = false;
        out_.say("AUDIO TEST: the microphone does not run, nothing is measured with it\n");
    }
    void listen_beside(bool counts) noexcept {
        if (!listens_ || !recording_) return;
        uint32_t at = 0u;
        if (!out_.position(true, at) || !out_.tick(true)) return stop_listening();
        const int32_t *ring = out_.ring(true);
        for (; listened_ != at; listened_ = (listened_ + 1u) % kRingFrames, ++phase_) {
            if (!counts) continue;
            out_.will_read(listened_, 1u);
            ear_.add(ring[2u * listened_] >> 8, tone(phase_), tone(phase_ + 25u));
        }
    }
    void halt(bool record) noexcept {
        (record ? recording_ : playing_) = false;
        out_.stop(record);
        out_.alive(false);
    }

    /* The ring from where it has been written to kAhead before the hardware. */
    void fill(uint32_t at, uint32_t wanted, uint8_t side, bool coarse, bool away) noexcept {
        constexpr uint32_t kBlock = kRateHz / 1000u;
        int32_t *ring = out_.ring(false);
        uint32_t ahead = (written_ + kRingFrames - at) % kRingFrames;
        if (away || ahead > kAhead + kBlock) { /* it has overtaken: this thread was away */
            ++late_;
            written_ = (at + kLead) % kRingFrames;
            ahead = kLead;
        }
        if (wanted != 0u) tone_ = wanted;
        while (ahead < kAhead) {
            if (gain_ == 0u) frame_ = 0u;                  /* no click: from the sine's 0, */
            const uint32_t change = tone_ / ramp_ms_ + 1u; /* and slowly to its level */
            gain_ = gain_ < wanted ? (wanted - gain_ > change ? gain_ + change : wanted)
                                   : (gain_ - wanted > change ? gain_ - change : wanted);
            for (uint32_t i = 0u; i < kBlock; ++i, ++frame_) {
                const int32_t v = word(frame_, gain_, cap_, coarse);
                ring[2u * written_] = (side & kLeft) != 0u ? v : 0;
                ring[2u * written_ + 1u] = (side & kRight) != 0u ? v : 0;
                out_.wrote(written_, 1u);
                written_ = (written_ + 1u) % kRingFrames;
            }
            ahead += kBlock;
        }
    }

    void listen(uint32_t from, uint32_t to) noexcept {
        const int32_t *ring = out_.ring(true);
        for (; from != to; from = (from + 1u) % kRingFrames) {
            out_.will_read(from, 1u);
            const int32_t s = louder(ring[2u * from]) >> 8;
            const uint32_t size = static_cast<uint32_t>(s < 0 ? -s : s);
            if (size > peak_) peak_ = size;
            if (size >= kLoud) loud_until_ = recorded_ + 1u;
            /* The driver keeps the first 100 ms from CoreAudio, because of a click. Is that enough? */
            if (++recorded_ == kRateHz)
                out_.say("AUDIO TEST: louder than a quarter of the range until %u ms after the start\n",
                         loud_until_ / (kRateHz / 1000u));
            sum_ += size;
            if (++heard_ < kRateHz) continue;
            /* of 8388607 */
            out_.say("AUDIO TEST: heard in this second: peak %u, average %u\n", peak_,
                     static_cast<uint32_t>(sum_ / heard_));
            peak_ = heard_ = 0u;
            sum_ = 0u;
        }
    }

    /* The ring is silent, and the gain still 0 until the first tick: whatever else the front end reads, from a wrong address or in
     * a wrong format, shows now, before anybody can hear it. Once round the ring and a little more. */
    bool silent() noexcept {
        const uint64_t end = out_.now_us() + kRingFrames * 1000000ull / kRateHz + 50000u;
        uint32_t looks = 0u;
        while (out_.now_us() < end) {
            Reading r = {};
            if (!out_.monitors(r) || louder_than(r, 0u)) return loud(r, 0u, 0u);
            ++looks;
            out_.sleep_ms(1u);
        }
        out_.say("AUDIO TEST: the ring is silent before the gain goes up, seen %u times\n", looks);
        return true;
    }
    /* Not what this has written: the end of the run. */
    bool loud(const Reading &r, uint32_t level, uint32_t after_ms) noexcept {
        const bool ended = out_.quiesce();
        out_.alive(false);
        playing_ = false;
        dead_ = true;
        recording_ = false;
        out_.say("AUDIO TEST PROOF: LOUDER THAN IT SHOULD BE after %u ms, at %u of 65536: %s\n", after_ms,
                 level, ended ? "ended" : "NOT ENDED, somebody holds the driver");
        out_.say("AUDIO TEST PROOF: bc8=%x bc4=%x c64=%x, gain %u\n", r.left, r.right, r.out, r.gain);
        return false;
    }
    void keep(const Proof &proof, uint32_t step, uint32_t level, const char *missing, uint32_t field,
              uint32_t heard) noexcept {
        if (kept_ < sizeof(tones_) / sizeof(tones_[0]))
            tones_[kept_++] = {proof, step,   level, missing, tenths_at_amplifiers(level, field, kGainInUse),
                               heard, silent_};
    }
    bool fail(bool record, uint32_t after_ms) noexcept {
        if (dead_) return false; /* loud() has done it */
        out_.say("AUDIO TEST: THE STREAM HAS FAILED after %u ms\n", after_ms);
        halt(record);
        dead_ = true;
        return false;
    }

    bool step(const Step &s, uint32_t number) noexcept {
        out_.say("AUDIO TEST step %u: %s %s\n", number, s.big, s.big2);
        const uint64_t start = out_.now_us();
        const uint32_t length_ms = s.seconds * 1000u;
        out_.wall(s.wall); /* what the ring still holds is silence */
        ear_.forget();
        if (s.what == Do::Off) {
            if (playing_) halt(false);
            out_.rest();
            out_.sleep_ms(length_ms);
            return true;
        }
        if (s.what == Do::Look) return look(s, start, length_ms);
        if ((s.what == Do::Rise || s.what == Do::Louder) && heard_at_ != 0u) {
            out_.say("AUDIO TEST: left out\n");
            return true;
        }
        if (s.what == Do::Measure) {
            if (playing_) halt(false);
            out_.other_word(true);
        }
        const bool asks = s.what == Do::Rise || s.what == Do::Louder, record = s.what == Do::Record,
                   waits = asks || s.what == Do::Plug || s.what == Do::PlugBeep;
        if (!begin(record)) {
            dead_ = true;
            return false;
        }
        const uint32_t most = heard_at_ != 0u && s.what != Do::Measure ? heard_at_ : cap_;
        const uint32_t level = static_cast<uint32_t>(static_cast<uint64_t>(most) * s.level / 16u);
        if (s.what == Do::Rise) asked_ = level;
        Proof proof;
        ramp_ms_ = s.what == Do::Rise || heard_at_ != 0u ? 300u : 50u;
        /* The beeps are too short for it, and every script with them has tones, too. */
        const bool proves = level != 0u && s.what != Do::PlugBeep && s.what != Do::Beep;
        if (s.what == Do::SetUp && !out_.set_up_jack()) {
            out_.say("AUDIO TEST: the plug detection cannot be set up\n");
            return false;
        }
        const jack::State first = out_.plug();
        jack::State last = first;
        /* Also what happened since the step before looked. */
        uint32_t changes = number != 1u && first != plug_, right_since = 0u, now_ms = 0u;
        uint64_t frames = 0u;
        bool right = false, done = false;
        uint32_t sounding_ms = 0u, heard_now = 0u, proven = 0u, amplifiers = 0u;
        bool amplified = true;
        uint32_t help_at = s.what == Do::Plug && s.want == kPlugged ? kHelpMs : ~0u;
        late_ = peak_ = heard_ = 0u;
        sum_ = 0u;
        /* The ring is silent now: see the end. Whatever happened to the position during the writing on the panel is over. */
        const uint64_t running = out_.now_us();
        now_ms = static_cast<uint32_t>((running - start) / 1000u);
        if (!out_.position(record, seen_)) return fail(record, 0u);
        written_ = (seen_ + kLead) % kRingFrames;
        bool measures = false; /* the tone, or the silence, has been there for a while */
        const auto pump = [&](uint32_t wanted) noexcept {
            out_.alive(level != 0u);
            out_.sleep_ms(kTickMs);
            const uint32_t before_ms = now_ms;
            now_ms = static_cast<uint32_t>((out_.now_us() - start) / 1000u);
            const bool away = now_ms - before_ms >= kAheadMs; /* the position may have gone round */
            uint32_t at = 0u;
            if (!record) { /* before the tick, which raises the gain */
                Reading r = {};
                if (!out_.monitors(r)) return false;
                if (louder_than(r, level)) return loud(r, level, now_ms);
            }
            if (!out_.position(record, at) || !out_.tick(record)) return false;
            if (!record) listen_beside(measures);
            frames += (at + kRingFrames - seen_) % kRingFrames;
            if (record)
                listen(seen_, at);
            else
                fill(at, wanted, s.side, s.what == Do::Coarse, away);
            seen_ = at;
            return true;
        };
        while (now_ms < length_ms && !done) {
            bool sounds = (s.what != Do::PlugBeep && s.what != Do::Beep) || now_ms % 1000u < 250u;
            if (s.what == Do::Rise) sounds = now_ms % 2000u < 1400u && last == kPlugged;
            if (s.what == Do::Measure) sounds = last == kEmpty;
            if (!pump(sounds ? level : 0u)) return fail(record, now_ms);
            if (record) continue;
            /* The ring is written ahead, so what passes now is what was written kAheadMs ago. */
            sounding_ms = sounds ? sounding_ms + kTickMs : 0u;
            measures = !waits && s.what != Do::Beep && sounding_ms > kAheadMs + ramp_ms_ + 200u &&
                       now_ms + 100u < length_ms;
            if (Reading r = {}; proves && sounding_ms > kAheadMs + ramp_ms_ + 100u) {
                if (!out_.reading(r)) return fail(record, now_ms);
                proof.add(r, level);
                if (!compared_ && s.what != Do::Measure) compared_ = out_.snapshot(shot_);
                if (++proven == kLookAtAmplifiers) {
                    amplified = out_.amplifiers(amplifiers);
                    if (speakers_ && states_ == kept_ && states_ < sizeof(state_) / sizeof(state_[0]) &&
                        out_.amplifier_state(state_[states_]))
                        ++states_;
                }
            }
            const jack::State state = out_.plug();
            if (state != last) {
                ++changes;
                out_.say("AUDIO TEST: the jack is %s after %u ms\n", name_of(state), now_ms);
            }
            if (asks && last == kPlugged && state != kPlugged) heard_now = asked_;
            last = plug_ = state;
            if (state == kEmpty && now_ms >= help_at) { /* the ring holds only silence in such a step */
                const bool set_up = out_.set_up_jack();
                now_ms = static_cast<uint32_t>((out_.now_us() - start) / 1000u);
                help_at = set_up ? now_ms + kHelpAgainMs : ~0u;
                if (!out_.position(record, seen_)) return fail(record, now_ms);
                written_ = (seen_ + kLead) % kRingFrames;
                if (out_.plug() == kPlugged) out_.say("AUDIO TEST: seen only after a new set-up\n");
                continue;
            }
            if (state != s.want) {
                right = false;
            } else if (!right) {
                right = true;
                right_since = now_ms;
            }
            done = waits && s.want != jack::State::Unknown && right &&
                   now_ms - right_since >= (number == 1u || changes != 0u ? kHoldMs : kUnmovedMs);
            if (s.what == Do::Cut && now_ms >= 1000u) {
                const bool ended = out_.quiesce();
                out_.say(ended ? "AUDIO TEST: cut while the tone plays\n"
                               : "AUDIO TEST: THE STREAM WAS NOT CUT, somebody holds the driver\n");
                playing_ = recording_ = false;
                dead_ = true;
                out_.alive(false);
                out_.sleep_ms(4000u);
                return ended;
            }
            if (s.what == Do::Hang && now_ms >= 1000u) {
                for (uint32_t slept = 0u; slept < length_ms; slept += kTickMs)
                    out_.sleep_ms(kTickMs);
                const bool silenced = out_.silenced();
                out_.say("AUDIO TEST: hung on purpose, the guard %s\n",
                         silenced ? "ended the tone" : "DID NOTHING");
                halt(false);
                over_ = true;
                return silenced;
            }
        }
        measures = false;
        for (uint32_t end = now_ms + kDrainMs + ramp_ms_; level != 0u && now_ms < end;)
            if (!pump(0u)) return fail(record, now_ms);
        out_.alive(false);
        const uint32_t ran_ms = static_cast<uint32_t>((out_.now_us() - running) / 1000u);
        out_.say("AUDIO TEST: %u frames in %u ms, late %u times; the jack: %s, %u changes\n",
                 static_cast<uint32_t>(frames), ran_ms, late_, name_of(last), changes);
        const char *missing =
            !proves ? nullptr
                    : proof.missing((s.side & kLeft) != 0u, (s.side & kRight) != 0u, kTestWalls[s.wall]);
        if (!amplified && missing == nullptr) missing = "the amplifiers are not as they should be";
        if (proves) {
            out_.say("AUDIO TEST PROOF: the amplifiers while it plays: %x\n", amplifiers);
            proof.tell(out_);
            keep(proof, number, level, missing, kTestWalls[s.wall], ear_.tenths(kTonePeak, tenths_below));
        } else if (level == 0u && ear_.blocks() != 0u) {
            silent_ = ear_.tenths(kTonePeak, tenths_below);
        }
        if (s.what == Do::Measure) {
            halt(false);
            out_.other_word(false);
            out_.say("AUDIO TEST: that was the other word setting: %s\n",
                     missing == nullptr ? "as it should be" : missing);
            return true;
        }
        if (missing != nullptr) out_.say("AUDIO TEST PROOF: NO SOUND, %s\n", missing);
        if (record || s.want == jack::State::Unknown) return late_ == 0u && missing == nullptr;
        if (asks) {
            if (!right || heard_now == 0u) {
                out_.say("AUDIO TEST: NOTHING HEARD at %u of 65536\n", asked_);
                return level < cap_ && first == kPlugged && last == kPlugged && late_ == 0u &&
                       missing == nullptr;
            }
            heard_at_ = heard_now;
            out_.say("AUDIO TEST: HEARD at %u of 65536\n", heard_now);
        }
        if (!right) {
            out_.say("AUDIO TEST: MISSED, the jack should be %s\n", name_of(s.want));
            return false;
        }
        if (waits && number != 1u && changes == 0u) {
            out_.say("AUDIO TEST: NO CHANGE SEEN, the jack was %s before\n", name_of(s.want));
            return false;
        }
        return late_ == 0u && missing == nullptr && (waits || (changes == 0u && first == s.want));
    }

    /* No sound, and none can come any more. */
    bool look(const Step &s, uint64_t start, uint32_t length_ms) noexcept {
        uint32_t now_ms = 0u, changes = 0u, right_since = 0u,
                 help_at = s.want == kPlugged ? kLookHelpMs : ~0u;
        jack::State last = plug_;
        bool right = false, helped = false;
        while (now_ms < length_ms &&
               !(right && now_ms - right_since >= (changes != 0u ? kHoldMs : kUnmovedMs))) {
            out_.sleep_ms(kTickMs);
            if (!out_.look()) break;
            now_ms = static_cast<uint32_t>((out_.now_us() - start) / 1000u);
            const jack::State state = out_.plug();
            if (state != last) {
                ++changes;
                out_.say("AUDIO TEST: the jack is %s after %u ms\n", name_of(state), now_ms);
            }
            last = plug_ = state;
            if (state == s.want && !right) right_since = now_ms;
            right = state == s.want;
            if (state != kEmpty || now_ms < help_at) continue;
            help_at = out_.set_up_jack() ? now_ms + kHelpAgainMs : ~0u;
            if (out_.plug() != kPlugged) continue;
            helped = true;
            out_.say("AUDIO TEST: seen only after a new set-up\n");
        }
        if (!right) out_.say("AUDIO TEST: MISSED, the jack should be %s\n", name_of(s.want));
        if (right && changes == 0u)
            out_.say("AUDIO TEST: NO CHANGE SEEN, the jack was %s before\n", name_of(s.want));
        return right && changes != 0u && !helped;
    }

    static constexpr uint32_t kLead = kRateHz / 20u; /* the first new samples after the hardware's position */
    Out &out_;
    const uint32_t cap_;
    uint64_t frame_ = 0u, sum_ = 0u;
    uint32_t gain_ = 0u, tone_ = 0u, seen_ = 0u, written_ = 0u, late_ = 0u, peak_ = 0u, heard_ = 0u;
    Snapshot shot_ = {};
    struct {
        Proof proof;
        uint32_t step, level;
        const char *missing;
        uint32_t tenths, heard, silent;
    } tones_[10] = {};
    AmplifierState state_[4] = {}; /* of the first tones */
    uint32_t states_ = 0u;
    Ear ear_;
    uint64_t phase_ = 0u;
    uint32_t listened_ = 0u, silent_ = kSilentTenths;
    bool listens_ = false, speakers_ = false;
    uint32_t kept_ = 0u;
    uint32_t ramp_ms_ = 50u, asked_ = 0u;
    bool compared_ = false;
    uint32_t heard_at_ = 0u;                   /* Do::Rise */
    uint32_t recorded_ = 0u, loud_until_ = 0u; /* frames since the microphone went on */
    jack::State plug_ = jack::State::Unknown;  /* at the end of the step before */
    bool playing_ = false, recording_ = false, dead_ = false,
         over_ = false; /* over_: nothing plays any more */
};

} // namespace malum::mt6893_audio::test
