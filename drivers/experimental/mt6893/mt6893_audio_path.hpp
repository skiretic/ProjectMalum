// SPDX-License-Identifier: MIT
#pragma once
/* Playback on the MT6893, from the ring in memory to the two speaker amplifiers:
 *
 *   memory -> DL1 -> ADDA (gain field) -> MT6359 codec -> headphone buffer -+-> 3.5 mm jack
 *                                                                          +-> AW87390 0x58, 0x5A -> speakers
 *
 * The amplifiers do not watch the speakers, and the usual settings of this path make them rattle. So the order matters:
 * the amplifiers are the last thing that goes on, after everything before them has been read back, and the first that
 * goes off. Any error ends with them off, and they stay off until the next start. They are also off while something is
 * plugged into the jack, and whenever that is not known.
 *
 * `Hw` is the kernel (mt6893_audio_hw.cpp) or the model in tests/mt6893_audio_path_test.cpp:
 *   uint32_t read(Block, uint32_t);  void write(Block, uint32_t, uint32_t);
 *   bool pmic(uint16_t reg, uint16_t mask, uint16_t value);  bool pmic_read(uint16_t reg, uint16_t &);
 *   bool amplifiers_ready();         the safety layer has switched them off and read that back
 *   bool amplifiers_off();           both, with read-back
 *   const uint8_t *tuning();         kTuningPairs pairs, or null
 *   class Hw::Amplifier(Hw &, address): bool read(reg, uint8_t &), write(reg, value); holds the bus while it lives
 *   uint32_t word_mode();            kDl1WordTop or kDl1Word32
 *   jack::Mode jack_mode();
 *   uint32_t wall();                 the most for the gain field with speakers: kGainFieldMax, in their hands-on test one of kTestWalls
 *   bool loud();                     headphones may be as loud as in Android: with Mode::Headphones the amplifiers are locked off for good,
 *                                    with Mode::Follow only between loud_plug(true) and loud_plug(false)
 *   bool loud_plug(bool on);         on: locks the amplifiers and reads them back as off. off: gives them free, if the buffer is at -10 dB or less
 *   bool desktop();                  not a hands-on test: the speakers get kGainFieldSpeakers and kGainSpeakers
 *   bool ending();                   the machine stops and waits for this
 *   void say(const char *, uint32_t reg, uint32_t value);
 *   void say_jack(...);              mt6893_audio_jack.hpp
 *   void wait_us(uint32_t);  uint64_t now_us();  void say(const char *)
 *
 * The codec and its headphone buffer are mt6359_playback.hpp's, the plug detection mt6359_plug.hpp's.
 *
 * Sources of the hardware facts: mt6893_audio_afe.hpp, and for the amplifiers Linux's
 * sound/soc/codecs/aw87390.c (GPL-2.0-only), no code taken. */

#include "mt6359_playback.hpp"
#include "mt6893_audio_front.hpp"
#include "mt6893_audio_jack.hpp"
#include "mt6893_audio_proof.hpp"
#include "mt6893_i2c.hpp"

namespace malum::mt6893_audio {

inline constexpr uint8_t kAmplifierId = 0x76u;
inline constexpr uint32_t kRampSteps = 5u; /* of the gain field's top, 10 ms each */
/* The jack must have been empty for so many ticks before the speakers go on again: half a second. */
inline constexpr uint32_t kEmptyTicks = 50u;
/* A contact that comes and goes must not switch the amplifiers for ever: after so many changes, of which one is forgotten
 * every six seconds, they stay off until the next start. */
inline constexpr uint32_t kMostChanges = 10u, kForgetTicks = 600u;
/* The speakers and the headphones have volumes of their own, and the ring still holds up to 256 ms at the other one's. So after a change
 * nothing is heard for so many ticks. */
inline constexpr uint32_t kOtherTicks = 40u;
/* So many ticks in a row may the buffer's gain not go down from the speakers' to the headphones'. */
inline constexpr uint32_t kMostLate = 100u;
inline constexpr uint32_t kNoRegister = ~0u;
inline constexpr uint32_t kTells = 3u; /* reports about the codec when it is off */

template <class Hw> class Path {
  public:
    constexpr Path(Hw &hw, Front<Hw> &front) noexcept
        : hw_(hw), front_(front), chip_{hw}, codec_(chip_), jack_(hw) {}
    Path(const Path &) = delete;
    Path &operator=(const Path &) = delete;

    /* Once: everything off, whatever Linux left. No sound can come before start(). */
    bool open() noexcept {
        if (!hw_.amplifiers_ready())
            return fail("the speaker amplifiers are not confirmed off: malum_safety= is needed");
        if (!front_.wake(kPlay)) return fail("no playback");
        gain(0u);
        const bool quiet = codec_.take_over(false); /* its first write mutes the buffer */
        tell_what_is_on();
        const bool good = quiet && jack_.set_up();
        rest_afe();
        if (!good) return fail("the codec does not answer");
        if (uint16_t left = 0u; hw_.pmic_read(jack::kHeadsetSupply, left) && (left & 1u) != 0u)
            hw_.say("a headset's microphone has its supply on", jack::kHeadsetSupply, left);
        opened_ = true;
        return true;
    }

    /* The stream runs from `ring`, which must be silent, and sound may come: with the gain field at 0, tick() raises it.
     * About 40 ms if the codec was off. */
    bool start(uint64_t ring, uint32_t bytes) noexcept {
        if (!opened_ || running_) return false;
        if (!usable_ring(ring, bytes)) return fail("bad ring");
        failed_ = false;
        if (!hw_.amplifiers_off()) return fail("an amplifier is not confirmed off");
        if (!front_.wake(kPlay)) return fail("no playback");
        afe_on(ring, bytes);
        if (!codec_on_) {
            codec_on_ = true;
            front_.codec_used(kPlay, true);
            step_ = loud() ? kGainLoud : kGainInUse;
            if (!codec_is_off_ && !cut_codec()) return give_up("the codec does not go off");
            codec_is_off_ = false;
            if (!codec_.rise(step_, allowance(step_))) return give_up("the codec does not start");
        } else if (!loud() && !plug_gain(false)) {
            return give_up("the headphone buffer's gain does not go down");
        }
        if (!free_amplifiers()) return give_up("the speakers are still locked");
        front_.write(kAfeStreams, front_.read(kAfeStreams) | kDl1On);
        ring_ = ring;
        bytes_ = bytes;
        running_ = true;
        if (!front_.moves([this](uint32_t &now) noexcept { return position(now); }, last_))
            return give_up("the stream does not run");
        if (!checked()) return give_up("no sound: the speakers stay off");
        empty_ticks_ = changes_ = forget_ = other_ticks_ = late_ = 0u;
        unsteady_ = false;
        const jack::State state = jack_.begin();
        if (!speakers()) {
            if (hw_.jack_mode() == jack::Mode::Test) hw_.say("a test of the jack: the speakers stay off");
        } else if (state != jack::State::Empty) {
            hw_.say(state == jack::State::Plugged ? "headphones: the speakers stay off"
                                                  : "the jack is not clear: the speakers stay off");
            if (state == jack::State::Plugged && !plug_gain(true))
                return give_up("the headphone buffer's gain does not go up");
        } else if (!speakers_loud() || !amplifiers_on()) {
            return give_up("no sound: the speakers stay off");
        }
        return true;
    }

    /* Bytes from the start of the ring. False: not started yet, or nonsense. */
    bool position(uint32_t &at) noexcept {
        if (!running_) return false; /* the front end may have no clock */
        const uint32_t low = front_.read(kDl1Position), first = static_cast<uint32_t>(ring_);
        if (low - first >= bytes_) return false;
        at = low - first;
        return true;
    }

    /* Every 10 ms or so while it runs: raises the gain, and watches the stream and the jack. False: it has failed and is
     * off. */
    bool tick() noexcept {
        if (!running_) return false;
        uint32_t at = 0u;
        const bool good = position(at) && at != last_;
        last_ = at;
        still_ = good ? 0u : still_ + 1u;
        if (still_ >= 3u) return give_up("the stream stands still", kDl1Position, front_.read(kDl1Position));
        if (level_ > top()) gain(top()); /* the test has gone down, in silence */
        if (!follow_jack()) return false;
        if (const uint32_t now = front_.read(kGain); now != level_ << 16)
            return give_up("the gain field is not as written", kGain, now);
        return true;
    }

    /* Amplifiers and stream. The codec stays on for the next start until rest(). */
    void stop() noexcept {
        if (!running_) return;
        while (level_ != 0u) {
            gain(level_ > top() / kRampSteps ? level_ - top() / kRampSteps : 0u);
            hw_.wait_us(10000u);
        }
        cut_sound();
    }

    /* Everything off that is not needed for the next start. */
    void rest() noexcept {
        if (!front_.awake(kPlay) || running_) return;
        if (codec_on_) {
            codec_is_off_ = codec_.go_down(front_.codec_shared(kPlay));
            tell_what_is_on();
        }
        if (!codec_is_off_) {
            hw_.say("the codec did not go off in order");
            (void)cut_codec();
        }
        codec_on_ = false;
        buffer_is_off();
        front_.codec_used(kPlay, false);
        rest_afe();
    }

    /* For a halt: no DMA and no sound afterwards, without ramps and without the power chip. */
    void quick_stop() noexcept {
        if (!opened_ || !running_) return;
        cut_sound();
    }

    bool running() const noexcept { return running_; }
    bool codec_on() const noexcept { return codec_on_; }
    bool failed() const noexcept { return failed_; }
    /* Their registers "on", left in 7:0. Both on, or both off, as this believes? */
    bool amplifiers(uint32_t &now) noexcept {
        now = 0u;
        bool good = true;
        for (uint32_t i = 0u; i < 2u; ++i) {
            typename Hw::Amplifier chip(hw_, mt6893_i2c::kAmplifiers[i]);
            uint8_t on = 0xFFu;
            good = chip.read(mt6893_i2c::kAmplifierControl, on) && good;
            good = good && on == (speaking_ ? mt6893_i2c::kAmplifierOn : 0u);
            now |= static_cast<uint32_t>(on) << (8u * i);
        }
        return good;
    }
    /* For a test, while it runs: all their registers that can be read. */
    bool amplifier_state(AmplifierState &s) noexcept {
        if (!running_) return false;
        bool good = true;
        for (uint32_t i = 0u; i < 2u; ++i) {
            typename Hw::Amplifier chip(hw_, mt6893_i2c::kAmplifiers[i]);
            for (uint32_t k = 0u; k < kAmplifierRegisters; ++k)
                good = chip.read(amplifier_register(k), s.value[i][k]) && good;
        }
        return good;
    }
    /* For the driver of macOS, at a tick: the ring may still hold what was meant for the other output. The silence begins again. */
    void stay_quiet() noexcept {
        if (!running_ || !hw_.desktop()) return;
        gain(0u);
        other_ticks_ = kOtherTicks;
    }
    bool audible() noexcept { /* and at its full level */
        return running_ && level_ != 0u && level_ == top() &&
               (front_.read(kMonitorLeft) | front_.read(kMonitorRight)) != 0u;
    }
    bool speaking() const noexcept { return speaking_; } /* the speakers' amplifiers are on */
    uint32_t level() const noexcept { return level_; }
    jack::State plug() const noexcept { return jack_.state(); } /* as last seen */
    bool set_up_jack() noexcept { return opened_ && jack_.set_up_again(); }
    /* For a test, between two streams: the detection runs without one. */
    void look_at_jack() noexcept {
        if (opened_ && !running_) (void)jack_.follow();
    }

    /* Between two streams, for the volume. */
    jack::State glance() noexcept { return opened_ && !running_ ? jack_.glance() : jack::State::Unknown; }

    /* For a test, while it runs: every register of the path, each read alone. */
    bool snapshot(Snapshot &s) noexcept {
        if (!running_) return false;
        bool good = true;
        for (uint32_t i = 0u; i < many(kLinuxCodec); ++i)
            good = hw_.pmic_read(static_cast<uint16_t>(kLinuxCodec[i].reg), s.codec[i]) && good;
        for (uint32_t i = 0u; i < many(kCodecPins); ++i)
            good = hw_.pmic_read(kCodecPins[i], s.pins[i]) && good;
        for (uint32_t i = 0u; i < many(kLinuxFront); ++i)
            s.front[i] = front_.read(kLinuxFront[i].reg);
        for (uint32_t i = 0u; i < many(kWhere); ++i)
            s.where[i] = front_.read(kWhere[i]);
        return good;
    }
    /* For a test, while it runs: only what the front end has. */
    bool monitors(Reading &r) noexcept {
        if (!running_) return false;
        r = {};
        r.left = front_.read(kMonitorLeft);
        r.right = front_.read(kMonitorRight);
        r.out = front_.read(kMonitorOut);
        r.gain = front_.read(kGain) >> 16;
        return true;
    }
    /* For a test, while it runs: what passes. False: it does not run, or the codec does not answer. */
    bool reading(Reading &r) noexcept {
        if (!running_) return false;
        r = {front_.read(kMonitorLeft),
             front_.read(kMonitorRight),
             front_.read(kMonitorOut),
             front_.read(kGain) >> 16,
             0u,
             0u,
             0u,
             codec_checked()};
        return hw_.pmic_read(kCodecData, r.data) && hw_.pmic_read(kCodecFifo, r.fifo) &&
               hw_.pmic_read(kCodecLink, r.link);
    }

  private:
    /* What mt6359_playback.hpp needs. */
    struct Chip {
        /* A gain above -10 dB passes mt6893_pmic.hpp only under the mask of its two fields. The other bits are 0 since the first
         * write of the gain, which is a whole one. */
        bool change(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
            if (reg == kCodecGain && mask == 0xFFFFu && (value & 31u) < kGainInUse) mask = kCodecGainMask;
            return hw.pmic(reg, mask, value);
        }
        bool read(uint16_t reg, uint16_t &value) noexcept { return hw.pmic_read(reg, value); }
        void wait_us(uint32_t us) noexcept { hw.wait_us(us); }
        Hw &hw;
    };
    static_assert(!mt6359_playback::modulator_prelude, "mt6893_pmic.hpp does not let 0x0006 through");

    /* The permission that belongs to a gain. Each of its callers has made sure of what it stands for. */
    static constexpr mt6359_playback::Permission allowance(uint32_t step) noexcept {
        return step == kGainLoud       ? mt6359_playback::Permission::headphones
               : step == kGainSpeakers ? mt6359_playback::Permission::speakers
                                       : mt6359_playback::Permission::none;
    }
    /* Off at once, whatever it does. What recording uses stays. */
    bool cut_codec() noexcept {
        codec_is_off_ = codec_.cut(front_.codec_shared(kPlay));
        tell_what_is_on();
        return codec_is_off_;
    }
    /* What reads otherwise than off, the first few times. Only the gain and the buffer decide whether it counts. */
    void tell_what_is_on() noexcept {
        if (told_ == kTells) return;
        ++told_;
        const mt6359_playback::OffReport &report = codec_.off_report();
        for (uint32_t i = 0u; i < report.count; ++i)
            hw_.say(report.entry[i].weight == mt6359_playback::Weight::remark
                        ? "the codec is off, and a setting"
                        : "the codec is off, but a part that is on",
                    report.entry[i].finding.address, report.entry[i].finding.value);
    }
    /* The buffer to another gain, both sides, a dB at a time, with the gain field at 0. If a step fails the buffer is off
     * afterwards, and the next try begins there, from silence. */
    bool buffer_to(uint32_t to) noexcept {
        if (cut_) {
            if ((!codec_is_off_ && !cut_codec()) || !codec_.rise(kGainInUse, allowance(kGainInUse))) {
                (void)cut_codec();
                return false;
            }
            cut_ = codec_is_off_ = false;
            step_ = kGainInUse;
        }
        if (step_ == to) return true;
        if (codec_.move(to, allowance(to))) {
            step_ = to;
            return true;
        }
        cut_ = true;
        (void)cut_codec();
        return false;
    }

    /* The two gains behind the samples. The speakers hang on the same buffer, so the louder ones are only for headphones, and while the
     * amplifiers are locked. */
    bool loud() noexcept { return hw_.jack_mode() == jack::Mode::Headphones && hw_.loud(); }
    bool loud_plug() noexcept { return hw_.jack_mode() == jack::Mode::Follow && hw_.loud(); }
    uint32_t top() noexcept {
        if (step_ == kGainLoud) return kGainFieldLoud;
        if (step_ < kGainInUse && !speaking_) return 0u; /* the speakers' gain is not for headphones */
        return speaking_ && hw_.desktop() ? kGainFieldSpeakers : hw_.wall();
    }
    /* Mode::Follow: the buffer to the headphones' gain or back, in silence. Up only with the amplifiers off and locked, and they are free
     * again only when it reads as low as before. */
    bool plug_gain(bool up) noexcept {
        if (up ? !loud_plug() || step_ == kGainLoud : step_ == kGainInUse) return true;
        gain(0u);
        if (up) {
            held_ = true;
            if (!hw_.loud_plug(true)) return false;
        }
        const uint32_t to = up ? kGainLoud : kGainInUse;
        if (!buffer_to(to)) return false;
        return up || free_amplifiers();
    }
    /* The buffer to the speakers' gain, in silence and before their amplifiers go on. */
    bool speakers_loud() noexcept {
        if (!hw_.desktop() || step_ == kGainSpeakers) return true;
        gain(0u);
        return buffer_to(kGainSpeakers) && checked();
    }
    bool free_amplifiers() noexcept {
        if (held_ && hw_.loud_plug(false)) held_ = false;
        return !held_;
    }
    /* After the codec has gone off, in whatever way. */
    void buffer_is_off() noexcept {
        step_ = kGainInUse;
        cut_ = false;
        if (!free_amplifiers())
            hw_.say("the headphone buffer is not confirmed low: the speakers stay locked");
    }

    /* The only way to the gain. */
    void gain(uint32_t field) noexcept {
        level_ = field < top() ? field : top();
        front_.write(kGain, level_ << 16);
    }

    /* With the register that was wrong, and what it said, if it was one. */
    bool fail(const char *why, uint32_t reg = kNoRegister, uint32_t value = 0u) noexcept {
        if (reg == kNoRegister)
            hw_.say(why);
        else
            hw_.say(why, reg, value);
        failed_ = true;
        return false;
    }
    /* After an error, from any point of start() on. */
    bool give_up(const char *why, uint32_t reg = kNoRegister, uint32_t value = 0u) noexcept {
        cut_sound();
        (void)cut_codec();
        codec_on_ = false;
        buffer_is_off();
        front_.codec_used(kPlay, false);
        rest_afe();
        return fail(why, reg, value);
    }

    void cut_sound() noexcept {
        const bool off = hw_.amplifiers_off();
        speaking_ = false;
        gain(0u);
        if (!off) { /* the last thing between the DACs and them */
            hw_.say("an amplifier is not confirmed off: cutting the codec");
            (void)cut_codec(); /* its first write mutes the buffer, the second opens the inputs */
            codec_on_ = false;
        }
        front_.write(kAfeStreams, front_.read(kAfeStreams) & ~kDl1On);
        running_ = false;
        still_ = 0u;
    }

    bool speakers() noexcept {
        return hw_.jack_mode() == jack::Mode::Follow || hw_.jack_mode() == jack::Mode::Ignore;
    }
    bool may_speak() noexcept { return speakers() && !unsteady_; }

    /* The gain goes up to its limit, and through 0 when the sound changes between the speakers and the headphones. */
    bool follow_jack() noexcept {
        const jack::State state = jack_.follow();
        const bool is_empty = state == jack::State::Empty;
        if (hw_.jack_mode() == jack::Mode::Headphones && state != jack::State::Plugged) {
            if (level_ != 0u) gain(0u);
            return true;
        }
        if (++forget_ >= kForgetTicks) {
            forget_ = 0u;
            if (changes_ != 0u) --changes_;
        }
        empty_ticks_ = !is_empty ? 0u : empty_ticks_ < kEmptyTicks ? empty_ticks_ + 1u : kEmptyTicks;
        if (speaking_ && !is_empty) {
            if (!hw_.amplifiers_off()) return give_up("an amplifier does not go off for the headphones");
            speaking_ = false;
            gain(0u);
            other_ticks_ = hw_.desktop() ? kOtherTicks : 0u;
            hw_.say(state == jack::State::Plugged ? "headphones: the speakers are off"
                                                  : "the jack is not clear: the speakers are off");
            if (++changes_ > kMostChanges) {
                unsteady_ = true;
                hw_.say("the jack comes and goes: the speakers stay off until the next start");
            }
        } else if (!speaking_ && state == jack::State::Plugged && loud_plug() && step_ != kGainLoud) {
            if (!plug_gain(true)) return give_up("the headphone buffer's gain does not go up");
        } else if (!speaking_ && step_ == kGainSpeakers) {
            /* Until this has worked there is silence: one answer of the power chip that is lost must not end the stream. */
            if (!plug_gain(false) && ++late_ >= kMostLate)
                return give_up("the headphone buffer's gain does not go down");
            if (step_ == kGainInUse) late_ = 0u;
        } else if (!speaking_ && empty_ticks_ == kEmptyTicks && may_speak()) {
            const uint32_t less = top() / kRampSteps;
            if (level_ != 0u) {
                gain(level_ > less ? level_ - less : 0u);
                return true;
            }
            if (!plug_gain(false) || !checked() || !speakers_loud() || !amplifiers_on())
                return give_up("the speakers stay off");
            other_ticks_ = hw_.desktop() ? kOtherTicks : 0u;
            hw_.say("no headphones: the speakers are on");
            ++changes_;
        } else if (other_ticks_ != 0u) {
            --other_ticks_;
        } else if (level_ < top()) {
            gain(level_ + top() / kRampSteps);
        }
        return true;
    }

    /* Up to the ADDA, which sends zeros until DL1 runs, with the gain field at 0. */
    void afe_on(uint64_t ring, uint32_t bytes) noexcept {
        gain(0u);
        front_.write(kO3Sources, 1u << 5);
        front_.write(kO4Sources, 1u << 6);
        front_.write(kO3Sources2, 0u);
        front_.write(kO4Sources2, 0u);
        front_.gates(kGateDownlink, false);
        front_.pins(kDataPins, true);

        const uint64_t last = ring + bytes - 1u;
        front_.write(kDl1StartHigh, static_cast<uint32_t>(ring >> 32));
        front_.write(kDl1Start, static_cast<uint32_t>(ring));
        front_.write(kDl1EndHigh, static_cast<uint32_t>(last >> 32));
        front_.write(kDl1End, static_cast<uint32_t>(last));
        front_.change(Block::Afe, kDl1Format, kDl1FormatMask, kDl1FormatValue | hw_.word_mode());

        front_.write(kPredistortion1, 0u);
        front_.write(kPredistortion2, 0u);
        front_.write(kDownlink, kDownlinkValue);
        gain(0u);
        front_.change(Block::Afe, kModulator, kModulatorMask, kModulatorValue);
        front_.write(kModulatorRestart, 0x00190000u);
        front_.write(kModulatorRestart, 0x80190000u);
        front_.converter_on();
        front_.write(kDownlink, kDownlinkValue | 1u);
    }

    void rest_afe() noexcept {
        if (!front_.awake(kPlay)) return;
        front_.write(kDownlink, kDownlinkValue);
        hw_.wait_us(125u);
        front_.pins(kDataPins, false);
        front_.rest(kPlay, kGateDownlink);
    }

    /* Everything in front of the amplifiers is what it should be. */
    bool codec_checked(bool tell = false) noexcept {
        mt6359_playback::Finding wrong = {};
        /* Its end of the link, too: with a pin at another function it would play whatever arrives there. */
        const auto pins = [&](uint16_t reg, uint16_t mask, uint16_t value) noexcept {
            uint16_t now = 0u;
            const bool answered = hw_.pmic_read(reg, now);
            wrong = {};
            wrong.address = reg;
            wrong.value = now;
            wrong.answered = answered;
            return answered && (now & mask) == value;
        };
        if (codec_.index() == step_ && codec_.check(wrong) && pins(0x00D8u, 0x0FFFu, 0x0249u) &&
            pins(0x00DEu, 0x0007u, 0x0001u))
            return true;
        if (tell)
            hw_.say(wrong.answered ? "the codec is not as written" : "the codec does not answer",
                    wrong.address, wrong.value);
        return false;
    }
    bool checked() noexcept {
        if (!codec_checked(true)) return false;
        const uint32_t field = front_.read(kGain), link = front_.read(kDownlink);
        if (field != 0u) hw_.say("the AFE is not as written", kGain, field);
        if (link != (kDownlinkValue | 1u)) hw_.say("the AFE is not as written", kDownlink, link);
        return field == 0u && link == (kDownlinkValue | 1u);
    }

    /* Load the settings with the amplifier off. */
    bool load(uint8_t address, const uint8_t *tuning) noexcept {
        typename Hw::Amplifier chip(hw_, address);
        uint8_t now = 0u;
        /* What it said, never what it should have said: those are the maker's settings. */
        const auto wrong = [&](uint8_t reg, bool answers) noexcept {
            hw_.say(address == mt6893_i2c::kAmplifiers[0]
                        ? answers ? "the left amplifier" : "the left amplifier is silent"
                    : answers ? "the right amplifier"
                              : "the right amplifier is silent",
                    reg, now);
            return false;
        };
        if (bool answers = chip.read(0x00u, now); !answers || now != kAmplifierId)
            return wrong(0x00u, answers);
        if (!chip.write(mt6893_i2c::kAmplifierControl, 0u))
            return wrong(mt6893_i2c::kAmplifierControl, false);
        if (bool answers = chip.read(mt6893_i2c::kAmplifierControl, now); !answers || now != 0u)
            return wrong(mt6893_i2c::kAmplifierControl, answers);
        uint8_t wanted[0x0Bu] = {}; /* the first registers: limits of voltage, power and gain */
        uint32_t written = 1u << mt6893_i2c::kAmplifierControl;
        for (uint32_t i = 0u; i + 2u < mt6893_i2c::kTuningPairs; ++i) {
            const uint8_t reg = tuning[2u * i], value = tuning[2u * i + 1u];
            if (reg == mt6893_i2c::kAmplifierControl || !chip.write(reg, value)) return wrong(reg, false);
            if (reg >= sizeof(wanted)) continue;
            wanted[reg] = value;
            written |= 1u << reg;
        }
        for (uint8_t reg = 1u; reg < sizeof(wanted); ++reg) {
            if ((written >> reg & 1u) == 0u) continue;
            if (bool answers = chip.read(reg, now); !answers || now != wanted[reg])
                return wrong(reg, answers);
        }
        return true;
    }
    bool switch_on(uint8_t address, const uint8_t *tuning) noexcept {
        typename Hw::Amplifier chip(hw_, address);
        const uint8_t *last = tuning + 2u * (mt6893_i2c::kTuningPairs - 2u);
        uint8_t now = 0u;
        return last[0] == mt6893_i2c::kAmplifierControl && last[1] == mt6893_i2c::kAmplifierOn &&
               chip.write(last[0], last[1]) && chip.write(last[2], last[3]) && chip.read(last[0], now) &&
               now == mt6893_i2c::kAmplifierOn;
    }
    bool amplifiers_on() noexcept {
        if (!speakers()) return false;
        const uint8_t *tuning = hw_.tuning();
        if (!hw_.amplifiers_ready() || !tuning) {
            hw_.say(tuning ? "the amplifiers were never confirmed off" : "the image has no speaker settings");
            return false;
        }
        for (const uint8_t address : mt6893_i2c::kAmplifiers)
            if (!load(address, tuning)) {
                hw_.say("an amplifier did not take its settings");
                return false;
            }
        for (const uint8_t address : mt6893_i2c::kAmplifiers)
            if (!switch_on(address, tuning)) {
                hw_.say("an amplifier did not go on");
                return false;
            }
        speaking_ = true;
        return true;
    }

    Hw &hw_;
    Front<Hw> &front_;
    Chip chip_;
    mt6359_playback::Playback<Chip> codec_;
    jack::Watch<Hw> jack_;
    uint64_t ring_ = 0u;
    uint32_t bytes_ = 0u, level_ = 0u, last_ = 0u, still_ = 0u, empty_ticks_ = 0u, changes_ = 0u,
             forget_ = 0u, other_ticks_ = 0u, late_ = 0u, step_ = kGainInUse, told_ = 0u;
    bool held_ = false; /* the amplifiers, by plug_gain() */
    bool cut_ = false;  /* a step of the buffer's gain has failed: it is off, though the codec counts as on */
    bool codec_is_off_ = true; /* and has read so. No start before that */
    bool opened_ = false, speaking_ = false, running_ = false, codec_on_ = false, failed_ = false,
         unsteady_ = false;
};

} // namespace malum::mt6893_audio
