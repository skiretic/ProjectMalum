// SPDX-License-Identifier: MIT
#pragma once
/* Recording on the MT6893, from the built-in microphone to the ring in memory:
 *
 *   microphone -> MT6359 preamp, converter, uplink filter -> two lanes -> ADDA -> VUL12 -> memory
 *
 * mt6893_microphone.hpp has all of that. This gives it what it shares with playback (mt6893_audio_front.hpp), and the log its
 * messages. The microphone and its supply are on only between start() and stop(). `Hw` is what mt6893_audio_path.hpp says. */

#include "mt6893_audio_front.hpp"
#include "mt6893_microphone.hpp"

namespace malum::mt6893_audio {

template <class Hw> class Recording {
  public:
    constexpr Recording(Hw &hw, Front<Hw> &front) noexcept : machine_(hw, front), microphone_(machine_) {}
    Recording(const Recording &) = delete;
    Recording &operator=(const Recording &) = delete;

    /* Before open(): record with the phases that its measurement suggests, not with the fixed ones. */
    void phases_by_choice(bool on) noexcept { microphone_.phases_by_choice(on); }

    /* Once, after Path::open() and before anything plays: measures the link, and leaves everything off. */
    bool open() noexcept {
        opened_ = microphone_.prepare();
        failed_ = !opened_;
        return opened_;
    }

    /* The stream runs into `ring`, 8 bytes a frame: the microphone on both channels. About 5 ms. */
    bool start(uint64_t ring, uint32_t bytes) noexcept {
        if (!opened_ || running_) return false;
        running_ = microphone_.start(ring, bytes);
        failed_ = !running_;
        return running_;
    }

    /* Bytes from the start of the ring that have arrived in memory. */
    bool position(uint32_t &at) noexcept { return microphone_.position(at); }

    /* Every 10 ms or so while it runs. False: it has failed and is off. */
    bool tick() noexcept {
        if (!running_) return false;
        running_ = microphone_.tick();
        failed_ = !running_;
        return running_;
    }

    /* Also if it does not run: then whatever did not go off the last time gets another try. */
    void stop() noexcept {
        running_ = false;
        microphone_.stop();
    }

    /* For a halt: no DMA afterwards, without the power chip. */
    void quick_stop() noexcept {
        running_ = false;
        microphone_.halt();
    }

    bool running() const noexcept { return running_; }
    bool failed() const noexcept { return failed_; }
    const mt6893_microphone::Lanes &link() const noexcept { return microphone_.lanes_result(); }

  private:
    struct Machine {
        constexpr Machine(Hw &hw, Front<Hw> &front) noexcept : hw(hw), front(front) {}

        bool change(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
            return hw.pmic(reg, mask, value);
        }
        bool read(uint16_t reg, uint16_t &value) noexcept { return hw.pmic_read(reg, value); }
        uint32_t block_read(uint32_t reg) noexcept { return front.read(reg); }
        void block_write(uint32_t reg, uint32_t value) noexcept { front.write(reg, value); }
        /* Only its own two registers: the rest of that block are the machine's clocks. */
        uint32_t meter_read(uint32_t reg) noexcept {
            return reg == kPhaseMeter || reg == kPhaseCounts ? hw.read(Block::Topckgen, reg) : 0u;
        }
        void meter_write(uint32_t reg, uint32_t value) noexcept {
            const uint32_t what = value & 0xFFFFu;
            if (reg == kPhaseMeter &&
                (what == kPhaseMeterSetup || what == (kPhaseMeterSetup | kPhaseMeterRun)))
                hw.write(Block::Topckgen, reg, value);
        }
        bool borrow_block() noexcept { return front.wake(kRecord); }
        void return_block() noexcept { front.rest(kRecord, kGateUplink); }
        void gate(bool open) noexcept { front.gates(kGateUplink, !open); }
        void interface_on() noexcept { front.converter_on(); }
        void lanes(bool open) noexcept { front.pins(kMicrophonePins, open); }
        /* Both ends: at the power chip clock, sync and the three data pins. An end that does not open shows as a lane without an
         * answer. */
        void playback_pins(bool open) noexcept {
            if (open) {
                (void)hw.pmic(0x00DCu, 0xFFFFu, 0x0FFEu);
                (void)hw.pmic(0x00DAu, 0xFFFFu, 0x0249u);
                (void)hw.pmic(0x00E2u, 0xFFFFu, 0x0006u);
                (void)hw.pmic(0x00E0u, 0xFFFFu, 0x0001u);
                front.pins(kDataPins, true);
                return;
            }
            front.pins(kDataPins, false);
            if (!hw.pmic(0x00DCu, 0xFFFFu, 0x0FF8u)) (void)hw.pmic(0x00DCu, 0xFFFFu, 0x0FF8u);
        }
        bool playback_uses_chip() noexcept { return front.codec_shared(kRecord); }
        void recording_uses_chip(bool used) noexcept { front.codec_used(kRecord, used); }
        void wait_us(uint32_t us) noexcept { hw.wait_us(us); }
        void note(mt6893_microphone::What what, uint32_t reg, uint32_t value) noexcept {
            using What = mt6893_microphone::What;
            const char *text = nullptr;
            switch (what) {
            case What::chip_write_failed:
                text = "the microphone: a write to the power chip failed";
                break;
            case What::chip_no_answer:
                text = "the microphone: the power chip does not answer";
                break;
            case What::chip_reads_wrong:
                text = "the microphone is not as written";
                break;
            case What::block_reads_wrong:
                text = "the microphone's stream is not as written";
                break;
            case What::block_not_given:
                return hw.say("no recording");
            case What::ring_refused:
                return hw.say("bad ring");
            case What::channel_not_at_rest:
                text = "the microphone's stream does not come to rest";
                break;
            case What::channel_stands:
                text = "the microphone's stream stands still";
                break;
            case What::position_outside:
                text = "the microphone's stream is outside of its ring";
                break;
            case What::playback_runs:
                return hw.say("the link is not measured while something plays");
            case What::link_no_answer:
                return hw.say(reg == 0u ? "the link's meter gives no answer"
                                        : "the link's meter gives no answer with the inverted clock");
            case What::link_not_measured:
                return hw.say("the link's phases are not measured, going on with 0");
            case What::link_measured: /* mt6893_audio_hw.cpp logs the pictures */
                return;
            case What::not_all_off:
                text = "the microphone did not go off in order";
                break;
            case What::reads_not_off: /* noted, never a failure: enough for a look at a new device */
                if (remarks == kRemarks) return;
                ++remarks;
                text = "the microphone is off, but";
                break;
            }
            hw.say(text, reg, value);
        }

        static constexpr uint32_t kRemarks = 24u;
        Hw &hw;
        Front<Hw> &front;
        uint32_t remarks = 0u;
    };

    Machine machine_;
    mt6893_microphone::Microphone<Machine> microphone_;
    bool opened_ = false, running_ = false, failed_ = false;
};

} // namespace malum::mt6893_audio
