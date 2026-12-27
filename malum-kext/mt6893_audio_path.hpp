#pragma once
/* Playback on the MT6893, from the ring in memory to the two speaker amplifiers:
 *
 *   memory -> DL1 -> ADDA (gain field) -> MT6359 codec -> headphone buffer -+-> 3.5 mm jack
 *                                                                          +-> AW87390 0x58, 0x5A -> speakers
 *
 * The amplifiers do not watch the speakers, and the usual settings of this path make them rattle. So the order matters:
 * the amplifiers are the last thing that goes on, after everything before them has been read back, and the first that
 * goes off. Any error ends with them off, and they stay off until the next start.
 *
 * `Hw` is the kernel (mt6893_audio_hw.cpp) or the model in tests/mt6893_audio_path_test.cpp:
 *   uint32_t read(Block, uint32_t);  void write(Block, uint32_t, uint32_t);
 *   bool pmic(uint16_t reg, uint16_t mask, uint16_t value);  bool pmic_read(uint16_t reg, uint16_t &);
 *   bool amplifiers_ready();         the safety layer has switched them off and read that back
 *   bool amplifiers_off();           both, with read-back
 *   const uint8_t *tuning();         kTuningPairs pairs, or null
 *   class Hw::Amplifier(Hw &, address): bool read(reg, uint8_t &), write(reg, value); holds the bus while it lives
 *   uint32_t word_mode();            kDl1WordTop or kDl1Word32
 *   void wait_us(uint32_t);  void say(const char *) */

#include "mt6893_audio_afe.hpp"
#include "mt6893_audio_codec.hpp"
#include "mt6893_i2c.hpp"

namespace malum::mt6893_audio {

inline constexpr uint8_t kAmplifierId = 0x76u;
inline constexpr uint32_t kRampSteps = 5u; /* of kGainFieldMax, 10 ms each */

template <class Hw> class Path {
  public:
    constexpr explicit Path(Hw &hw) noexcept : hw_(hw) {}

    /* Once: everything off, whatever Linux left. No sound can come before start(). */
    bool open() noexcept {
        if (!hw_.amplifiers_ready())
            return fail("the speaker amplifiers are not confirmed off: malum_safety= is needed");
        if (!clocks() || !domain()) return false;
        gates(kGateAfe, false);
        if ((read(kAfeGates) & kGateAfe) != 0u) return fail("the AFE's clock does not run");
        gain(0u);
        silence_streams();
        if (!codec::cut(put()) || !codec::set_up(put()) || !set_codec_pins_off())
            return fail("the codec does not answer");
        opened_ = awake_ = true;
        rest_afe();
        return true;
    }

    /* The stream runs from `ring`, which must be silent, and sound may come: with the gain field at 0, tick() raises it.
     * About 40 ms if the codec was off. */
    bool start(uint64_t ring, uint32_t bytes) noexcept {
        if (!opened_ || running_) return false;
        if ((ring & 15u) != 0u || (bytes & 15u) != 0u || bytes == 0u || (ring + bytes) >> 34 != 0u ||
            ring >> 32 != (ring + bytes - 1u) >> 32)
            return fail("bad ring");
        failed_ = false;
        if (!hw_.amplifiers_off()) return fail("an amplifier is not confirmed off");
        if (!clocks() || !domain()) return false;
        afe_on(ring, bytes);
        if (!codec_on_) {
            codec_on_ = true;
            if (!codec::up(put())) return give_up("the codec does not start");
        }
        write(kAfeStreams, read(kAfeStreams) | kDl1On);
        ring_ = ring;
        bytes_ = bytes;
        running_ = true;
        if (!moves()) return give_up("the stream does not run");
        if (!checked() || !amplifiers_on()) return give_up("no sound: the speakers stay off");
        return true;
    }

    /* Bytes from the start of the ring. False: not started yet, or nonsense. */
    bool position(uint32_t &at) noexcept {
        const uint32_t low = read(kDl1Position), first = static_cast<uint32_t>(ring_);
        if (!running_ || low - first >= bytes_) return false;
        at = low - first;
        return true;
    }

    /* Every 10 ms or so while it runs: raises the gain, and watches the stream. False: it has failed and is off. */
    bool tick() noexcept {
        if (!running_) return false;
        uint32_t at = 0u;
        const bool good = position(at) && at != last_;
        last_ = at;
        still_ = good ? 0u : still_ + 1u;
        if (still_ >= 3u) return give_up("the stream stands still");
        if (level_ < kGainFieldMax) gain(level_ + kGainFieldMax / kRampSteps);
        if (read(kGain) != level_ << 16) return give_up("the gain field is not as written");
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
        if (!awake_ || running_) return;
        if (codec_on_ && !codec::down(put())) {
            hw_.say("the codec did not go off in order");
            (void)codec::cut(put());
        }
        codec_on_ = false;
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
    uint32_t level() const noexcept { return level_; }

  private:
    uint32_t read(uint32_t reg) noexcept { return hw_.read(Block::Afe, reg); }
    void write(uint32_t reg, uint32_t value) noexcept { hw_.write(Block::Afe, reg, value); }
    void change(Block block, uint32_t reg, uint32_t mask, uint32_t value) noexcept {
        hw_.write(block, reg, (hw_.read(block, reg) & ~mask) | value);
    }
    void gates(uint32_t bits, bool stop) noexcept { change(Block::Afe, kAfeGates, bits, stop ? bits : 0u); }

    auto put() noexcept {
        return [this](uint16_t reg, uint16_t mask, uint16_t value, uint32_t wait_us) noexcept {
            const bool good = hw_.pmic(reg, mask, value);
            if (wait_us != 0u) hw_.wait_us(wait_us);
            return good;
        };
    }
    bool set_codec_pins_off() noexcept {
        auto p = put();
        return p(0x00DCu, 0xFFFFu, 0x0FF8u, 0u) && p(0x0088u, 0x0E00u, 0u, 0u);
    }

    /* The only way to the gain. */
    void gain(uint32_t field) noexcept {
        level_ = field < kGainFieldMax ? field : kGainFieldMax;
        write(kGain, level_ << 16);
    }

    bool fail(const char *why) noexcept {
        hw_.say(why);
        failed_ = true;
        return false;
    }
    /* After an error, from any point of start() on. */
    bool give_up(const char *why) noexcept {
        cut_sound();
        (void)codec::cut(put());
        codec_on_ = false;
        rest_afe();
        return fail(why);
    }

    void cut_sound() noexcept {
        const bool off = hw_.amplifiers_off();
        gain(0u);
        if (!off) { /* the last thing between the DACs and them */
            hw_.say("an amplifier is not confirmed off: opening the codec's inputs");
            (void)hw_.pmic(kCodecCore, 0x0F00u, 0u);
        }
        silence_streams();
        running_ = false;
        still_ = 0u;
    }
    void silence_streams() noexcept {
        write(kAfeStreams, read(kAfeStreams) & kAfeOn);
        write(kIrqEnable, 0u);
        write(kIrqClear, ~0u);
    }

    static constexpr bool stopped(uint32_t state, uint32_t bits) noexcept { return (state & bits) != 0u; }

    void open_mux(const ClockMux &m) noexcept {
        hw_.write(Block::Topckgen, m.clear, m.mask | m.gate);
        hw_.write(Block::Topckgen, kMuxUpdate, m.update_bit);
    }
    bool clocks() noexcept {
        for (const ClockGate &g : kAudioGates)
            hw_.write(Block::Infra, g.run, g.bit);
        for (const ClockMux &m : kAudioMuxes)
            open_mux(m);
        hw_.wait_us(10u);
        for (const ClockGate &g : kAudioGates)
            if (stopped(hw_.read(Block::Infra, g.state), g.bit)) return fail("a clock does not run");
        for (const ClockMux &m : kAudioMuxes)
            if (stopped(hw_.read(Block::Topckgen, m.state), m.mask | m.gate))
                return fail("a clock is not on 26 MHz");
        return true;
    }

    /* Linux leaves the domain on. It is not switched on here: nobody has seen it off yet, and the steps for that are
     * better tried when it is known to be needed. */
    bool domain() noexcept {
        const bool on =
            (hw_.read(Block::Spm, kDomainState1) & hw_.read(Block::Spm, kDomainState2) & kDomainOn) != 0u &&
            !stopped(hw_.read(Block::Spm, kDomainControl), kDomainMemoryOff | kDomainMemoryState) &&
            !stopped(hw_.read(Block::Infra, kBusProtection), kAudioProtected);
        return on || fail("the power domain of the audio block is off");
    }

    void pins(const Pins &p, bool on) noexcept {
        if (on) {
            hw_.write(Block::Gpio, p.mode_reg + kPinClear, p.mode_mask & ~p.mode_value);
            change(Block::Pads, kPadSchmitt, 1u, 1u);
            change(Block::Pads, kPadDown, p.pad_bits, 0u);
            change(Block::Pads, kPadUp, p.pad_bits, 0u);
            hw_.write(Block::Gpio, p.mode_reg + kPinSet, p.mode_value);
            return;
        }
        hw_.write(Block::Gpio, p.mode_reg + kPinClear, p.mode_mask);
        hw_.write(Block::Gpio, kPinDirection + kPinClear, p.direction_bits);
        change(Block::Pads, kPadInput, p.pad_bits, p.pad_bits);
        change(Block::Pads, kPadUp, p.pad_bits, 0u);
        change(Block::Pads, kPadDown, p.pad_bits, p.pad_bits);
    }

    /* Up to the ADDA, which sends zeros until DL1 runs, with the gain field at 0. */
    void afe_on(uint64_t ring, uint32_t bytes) noexcept {
        awake_ = true;
        gates(kGateAfe, false);
        gain(0u);
        silence_streams();
        write(kAllConnections24, ~0u);
        write(kAllConnections24b, ~0u);
        change(Block::Afe, kConnectionMode, 2u, 0u);
        write(kO3Sources, 1u << 5);
        write(kO4Sources, 1u << 6);
        write(kO3Sources2, 0u);
        write(kO4Sources2, 0u);
        write(kAfeStreams, read(kAfeStreams) | kAfeOn);
        gates(kGateDownlink, false);
        pins(kClockPins, true);
        pins(kDataPins, true);

        const uint64_t last = ring + bytes - 1u;
        write(kDl1StartHigh, static_cast<uint32_t>(ring >> 32));
        write(kDl1Start, static_cast<uint32_t>(ring));
        write(kDl1EndHigh, static_cast<uint32_t>(last >> 32));
        write(kDl1End, static_cast<uint32_t>(last));
        change(Block::Afe, kDl1Format, kDl1FormatMask, kDl1FormatValue | hw_.word_mode());

        write(kPredistortion1, 0u);
        write(kPredistortion2, 0u);
        write(kDownlink, kDownlinkValue);
        gain(0u);
        change(Block::Afe, kModulator, kModulatorMask, kModulatorValue);
        write(kModulatorRestart, 0x00190000u);
        write(kModulatorRestart, 0x80190000u);
        change(Block::Afe, kAdda, 1u, 1u);
        write(kDownlink, kDownlinkValue | 1u);
    }

    void rest_afe() noexcept {
        if (!awake_) return;
        awake_ = false;
        write(kDownlink, kDownlinkValue);
        hw_.wait_us(125u);
        change(Block::Afe, kAdda, 1u, 0u);
        pins(kDataPins, false); /* the clock pins stay: the codec's other half hangs on them, too */
        write(kAfeStreams, 0u);
        for (uint32_t i = 0u; i < 50u && (read(kAfeState) & 1u) != 0u; ++i)
            hw_.wait_us(20u);
        write(kIrqClear, ~0u);
        gates(kGateDownlink | kGateAfe, true);
        hw_.write(Block::Topckgen, kAudioSel.set, kAudioSel.gate);
        hw_.write(Block::Topckgen, kMuxUpdate, kAudioSel.update_bit);
    }

    bool moves() noexcept {
        uint32_t first = 0u, now = 0u;
        bool seen = false;
        for (uint32_t i = 0u; i < 50u; ++i) {
            hw_.wait_us(1000u);
            if (!position(now)) continue;
            if (seen && now != first) {
                last_ = now;
                return true;
            }
            if (!seen) first = now;
            seen = true;
        }
        return false;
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
        if (read(kGain) != 0u || read(kDownlink) != (kDownlinkValue | 1u)) {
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
        return true;
    }

    Hw &hw_;
    uint64_t ring_ = 0u;
    uint32_t bytes_ = 0u, level_ = 0u, last_ = 0u, still_ = 0u;
    bool opened_ = false, awake_ = false, running_ = false, codec_on_ = false, failed_ = false;
};

} // namespace malum::mt6893_audio
