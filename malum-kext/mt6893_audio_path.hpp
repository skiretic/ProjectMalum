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
 *   void say(const char *, uint32_t reg, uint32_t value);
 *   void wait_us(uint32_t);  void say(const char *) */

#include "mt6893_audio_front.hpp"
#include "mt6893_audio_jack.hpp"
#include "mt6893_i2c.hpp"

namespace malum::mt6893_audio {

inline constexpr uint8_t kAmplifierId = 0x76u;
inline constexpr uint32_t kRampSteps = 5u; /* of kGainFieldMax, 10 ms each */
/* The jack must have been empty for so many ticks before the speakers go on again: half a second. */
inline constexpr uint32_t kEmptyTicks = 50u;
/* A contact that comes and goes must not switch the amplifiers for ever: after so many changes, of which one is forgotten
 * every six seconds, they stay off until the next start. */
inline constexpr uint32_t kMostChanges = 10u, kForgetTicks = 600u;
/* A test of the detection logs so many changes of any bit per start, then only those that mean something. */
inline constexpr uint32_t kRawChanges = 50u;

template <class Hw> class Path {
  public:
    constexpr Path(Hw &hw, Front<Hw> &front) noexcept : hw_(hw), front_(front) {}

    /* Once: everything off, whatever Linux left. No sound can come before start(). */
    bool open() noexcept {
        if (!hw_.amplifiers_ready())
            return fail("the speaker amplifiers are not confirmed off: malum_safety= is needed");
        if (!front_.wake(kPlay)) return fail("no playback");
        gain(0u);
        auto put = front_.put();
        const bool good = codec::cut(put) && codec::set_up(put) && set_codec_pins_off() &&
                          (hw_.jack_mode() == jack::Mode::Ignore || codec::all(put, jack::kSetUp));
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
            if (!codec::up(front_.put())) return give_up("the codec does not start");
        }
        front_.write(kAfeStreams, front_.read(kAfeStreams) | kDl1On);
        ring_ = ring;
        bytes_ = bytes;
        running_ = true;
        if (!front_.moves([this](uint32_t &now) noexcept { return position(now); }, last_))
            return give_up("the stream does not run");
        if (!checked()) return give_up("no sound: the speakers stay off");
        empty_ticks_ = changes_ = forget_ = jack_lines_ = 0u;
        unsteady_ = false;
        jack_ready_ = jack_set_up();
        const jack::State state = settled();
        if (hw_.jack_mode() == jack::Mode::Test) {
            hw_.say("a test of the jack: the speakers stay off");
        } else if (state != jack::State::Empty) {
            hw_.say(state == jack::State::Plugged ? "headphones: the speakers stay off"
                                                  : "the jack is not clear: the speakers stay off");
        } else if (!amplifiers_on()) {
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
        if (still_ >= 3u) return give_up("the stream stands still");
        if (!follow_jack()) return false;
        if (front_.read(kGain) != level_ << 16) return give_up("the gain field is not as written");
        return true;
    }

    /* Amplifiers and stream. The codec stays on for the next start until rest(). */
    void stop() noexcept {
        if (!running_) return;
        while (level_ != 0u) {
            gain(level_ > kGainFieldMax / kRampSteps ? level_ - kGainFieldMax / kRampSteps : 0u);
            hw_.wait_us(10000u);
        }
        cut_sound();
    }

    /* Everything off that is not needed for the next start. */
    void rest() noexcept {
        if (!front_.awake(kPlay) || running_) return;
        const bool keep = front_.codec_shared(kPlay);
        if (codec_on_ && !codec::down(front_.put(), keep)) {
            hw_.say("the codec did not go off in order");
            (void)codec::cut(front_.put(), keep);
        }
        codec_on_ = false;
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
    bool speaking() const noexcept { return speaking_; } /* the speakers' amplifiers are on */
    uint32_t level() const noexcept { return level_; }
    jack::State plug() const noexcept { return plug_; } /* as last seen */

  private:
    bool set_codec_pins_off() noexcept {
        auto p = front_.put();
        return p(0x00DCu, 0xFFFFu, 0x0FF8u, 0u) && p(0x0088u, 0x0E00u, 0u, 0u);
    }

    /* The only way to the gain. */
    void gain(uint32_t field) noexcept {
        level_ = field < kGainFieldMax ? field : kGainFieldMax;
        front_.write(kGain, level_ << 16);
    }

    bool fail(const char *why) noexcept {
        hw_.say(why);
        failed_ = true;
        return false;
    }
    /* After an error, from any point of start() on. */
    bool give_up(const char *why) noexcept {
        cut_sound();
        (void)codec::cut(front_.put(), front_.codec_shared(kPlay));
        codec_on_ = false;
        front_.codec_used(kPlay, false);
        rest_afe();
        return fail(why);
    }

    void cut_sound() noexcept {
        const bool off = hw_.amplifiers_off();
        speaking_ = false;
        gain(0u);
        if (!off) { /* the last thing between the DACs and them */
            hw_.say("an amplifier is not confirmed off: opening the codec's inputs");
            (void)hw_.pmic(kCodecCore, 0x0F00u, 0u);
        }
        front_.write(kAfeStreams, front_.read(kAfeStreams) & ~kDl1On);
        running_ = false;
        still_ = 0u;
    }

    bool jack_set_up() noexcept {
        if (hw_.jack_mode() == jack::Mode::Ignore) return true;
        for (const CodecWrite &w : jack::kReady) {
            uint16_t now = 0u;
            if (hw_.pmic_read(w.reg, now) && (now & w.mask) == w.value) continue;
            hw_.say("the plug detection is not as written", w.reg, now);
            return false;
        }
        return true;
    }
    /* Anything but a clear "empty" keeps the speakers off. */
    jack::State look() noexcept { return plug_ = see(); }
    jack::State see() noexcept {
        if (hw_.jack_mode() == jack::Mode::Ignore) return jack::State::Empty;
        uint16_t value = 0u;
        if (!hw_.pmic_read(jack::kStateRegister, value)) return jack::State::Unknown;
        if (hw_.jack_mode() == jack::Mode::Test) log_change(value);
        return jack_ready_ ? jack::state_of(value) : jack::State::Unknown;
    }
    void log_change(uint16_t value) noexcept {
        const uint32_t bits = static_cast<uint32_t>(value ^ jack_value_);
        const bool raw = jack_lines_ < kRawChanges;
        if (jack_seen_ && (raw ? bits == 0u : (bits & jack::kStateBits) == 0u)) return;
        jack_seen_ = true;
        jack_value_ = value;
        hw_.say("the jack", jack::kStateRegister, value);
        if (raw && ++jack_lines_ == kRawChanges) hw_.say("the jack: from now on only bits 7 and 6");
    }
    jack::State settled() noexcept {
        for (uint32_t i = 0u; i < 5u; ++i) {
            if (const jack::State state = look(); state != jack::State::Empty) return state;
            hw_.wait_us(1000u);
        }
        return jack::State::Empty;
    }
    bool may_speak() noexcept { return hw_.jack_mode() != jack::Mode::Test && !unsteady_; }

    /* The gain goes up to its limit, and through 0 when the sound changes between the speakers and the headphones. */
    bool follow_jack() noexcept {
        const jack::State state = look();
        const bool is_empty = state == jack::State::Empty;
        if (++forget_ >= kForgetTicks) {
            forget_ = 0u;
            if (changes_ != 0u) --changes_;
        }
        empty_ticks_ = !is_empty ? 0u : empty_ticks_ < kEmptyTicks ? empty_ticks_ + 1u : kEmptyTicks;
        if (speaking_ && !is_empty) {
            if (!hw_.amplifiers_off()) return give_up("an amplifier does not go off for the headphones");
            speaking_ = false;
            gain(0u);
            hw_.say(state == jack::State::Plugged ? "headphones: the speakers are off"
                                                  : "the jack is not clear: the speakers are off");
            if (++changes_ > kMostChanges) {
                unsteady_ = true;
                hw_.say("the jack comes and goes: the speakers stay off until the next start");
            }
        } else if (!speaking_ && empty_ticks_ == kEmptyTicks && may_speak()) {
            constexpr uint32_t kStep = kGainFieldMax / kRampSteps;
            if (level_ != 0u) {
                gain(level_ > kStep ? level_ - kStep : 0u);
                return true;
            }
            if (!checked() || !amplifiers_on()) return give_up("the speakers stay off");
            hw_.say("no headphones: the speakers are on");
            ++changes_;
        } else if (level_ < kGainFieldMax) {
            gain(level_ + kGainFieldMax / kRampSteps);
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
    bool checked() noexcept {
        for (const CodecWrite &w : kCodecRunning) {
            uint16_t now = 0u;
            if (!hw_.pmic_read(w.reg, now) || (now & w.mask) != w.value) {
                hw_.say("the codec is not as written");
                return false;
            }
        }
        if (front_.read(kGain) != 0u || front_.read(kDownlink) != (kDownlinkValue | 1u)) {
            hw_.say("the AFE is not as written");
            return false;
        }
        return true;
    }

    /* Load the settings with the amplifier off. */
    bool load(uint8_t address, const uint8_t *tuning) noexcept {
        typename Hw::Amplifier chip(hw_, address);
        uint8_t now = 0u;
        if (!chip.read(0x00u, now) || now != kAmplifierId) return false;
        if (!chip.write(mt6893_i2c::kAmplifierControl, 0u) ||
            !chip.read(mt6893_i2c::kAmplifierControl, now) || now != 0u)
            return false;
        uint8_t wanted[0x0Bu] = {}; /* the first registers: limits of voltage, power and gain */
        uint32_t written = 1u << mt6893_i2c::kAmplifierControl;
        for (uint32_t i = 0u; i + 2u < mt6893_i2c::kTuningPairs; ++i) {
            const uint8_t reg = tuning[2u * i], value = tuning[2u * i + 1u];
            if (reg == mt6893_i2c::kAmplifierControl || !chip.write(reg, value)) return false;
            if (reg >= sizeof(wanted)) continue;
            wanted[reg] = value;
            written |= 1u << reg;
        }
        for (uint8_t reg = 1u; reg < sizeof(wanted); ++reg)
            if ((written >> reg & 1u) != 0u && (!chip.read(reg, now) || now != wanted[reg])) return false;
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
    uint64_t ring_ = 0u;
    uint32_t bytes_ = 0u, level_ = 0u, last_ = 0u, still_ = 0u, empty_ticks_ = 0u, changes_ = 0u,
             forget_ = 0u, jack_lines_ = 0u;
    uint16_t jack_value_ = 0u;
    jack::State plug_ = jack::State::Unknown;
    bool opened_ = false, speaking_ = false, running_ = false, codec_on_ = false, failed_ = false,
         jack_ready_ = false, jack_seen_ = false, unsteady_ = false;
};

} // namespace malum::mt6893_audio
