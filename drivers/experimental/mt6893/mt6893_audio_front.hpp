// SPDX-License-Identifier: MIT
#pragma once
/* What playback and recording share on the MT6893: the audio front end's clocks, power island and pins, its general part and
 * the way to the codec. Each direction says when it needs them; they go off when neither does.
 *
 * `Hw` is the kernel (mt6893_audio_hw.cpp) or a model in the host tests; mt6893_audio_path.hpp lists what it must have.
 *
 * The power island of the front end is mt6893_audio_island.hpp's. Its three clocks run from the first wake() on, and nothing in this kext
 * stops them: rest() stops only the one for the audio functions, which the island does not need. */

#include "mt6893_audio_afe.hpp"
#include "mt6893_audio_island.hpp"

namespace malum::mt6893_audio {

inline constexpr uint32_t kPlay = 1u, kRecord = 2u; /* users */

/* The DMA takes 34-bit addresses in steps of 16 bytes, and the upper half of a position must not change in the ring. */
inline constexpr bool usable_ring(uint64_t ring, uint32_t bytes) noexcept {
    return (ring & 15u) == 0u && (bytes & 15u) == 0u && bytes != 0u && (ring + bytes) >> 34 == 0u &&
           ring >> 32 == (ring + bytes - 1u) >> 32;
}

template <class Hw> class Front {
  public:
    constexpr explicit Front(Hw &hw) noexcept : hw_(hw) {}

    uint32_t read(uint32_t reg) noexcept { return hw_.read(Block::Afe, reg); }
    void write(uint32_t reg, uint32_t value) noexcept { hw_.write(Block::Afe, reg, value); }
    void change(Block block, uint32_t reg, uint32_t mask, uint32_t value) noexcept {
        hw_.write(block, reg, (hw_.read(block, reg) & ~mask) | value);
    }
    void gates(uint32_t bits, bool stop) noexcept { change(Block::Afe, kAfeGates, bits, stop ? bits : 0u); }

    /* Clocks, power island and the general part. False, with the reason logged: nothing of the AFE has been touched. */
    bool wake(uint32_t user) noexcept {
        if (!clocks() || !island())
            return false; /* in this order: it switches nothing on without its clocks */
        gates(kGateAfe, false);
        if ((read(kAfeGates) & kGateAfe) != 0u) {
            hw_.say("the AFE's clock does not run");
            return false;
        }
        const bool first = users_ == 0u;
        users_ |= user;
        if (!first) return true;
        write(kGain, 0u); /* whatever Linux has left */
        write(kAfeStreams, 0u);
        write(kIrqEnable, 0u);
        write(kIrqClear, ~0u);
        write(kAllConnections24, ~0u);
        write(kAllConnections24b, ~0u);
        change(Block::Afe, kConnectionMode, 2u, 0u);
        write(kAfeStreams, kAfeOn);
        pins(kClockPins, true); /* they stay on */
        return true;
    }
    bool awake(uint32_t user) const noexcept { return (users_ & user) != 0u; }
    void converter_on() noexcept { change(Block::Afe, kAdda, 1u, 1u); }
    /* `gate_bits` are the user's own clocks. */
    void rest(uint32_t user, uint32_t gate_bits) noexcept {
        if (!awake(user)) return;
        users_ &= ~user;
        if (users_ != 0u) {
            gates(gate_bits, true);
            return;
        }
        change(Block::Afe, kAdda, 1u, 0u);
        write(kAfeStreams, 0u);
        for (uint32_t i = 0u; i < 50u && (read(kAfeState) & 1u) != 0u; ++i)
            hw_.wait_us(20u);
        write(kIrqClear, ~0u);
        gates(gate_bits | kGateAfe, true);
        hw_.write(Block::Topckgen, kAudioSel.set, kAudioSel.gate);
        hw_.write(Block::Topckgen, kMuxUpdate, kAudioSel.update_bit);
    }

    /* The codec's clocks and supplies are needed as long as one direction uses it. */
    void codec_used(uint32_t user, bool used) noexcept { codec_ = used ? codec_ | user : codec_ & ~user; }
    bool codec_shared(uint32_t user) const noexcept { return (codec_ & ~user) != 0u; }

    /* Waits until the position moves. `position` as in Path. */
    template <class Position> bool moves(Position position, uint32_t &last) noexcept {
        uint32_t first = 0u, now = 0u;
        bool seen = false;
        for (uint32_t i = 0u; i < 50u; ++i) {
            hw_.wait_us(1000u);
            if (!position(now)) continue;
            if (seen && now != first) {
                last = now;
                return true;
            }
            if (!seen) first = now;
            seen = true;
        }
        return false;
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
        change(Block::Pads, kPadDown, p.pad_bits, p.pull_bits);
    }

  private:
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
            if (stopped(hw_.read(Block::Infra, g.state), g.bit)) return no("a clock does not run");
        for (const ClockMux &m : kAudioMuxes)
            if (stopped(hw_.read(Block::Topckgen, m.state), m.mask | m.gate))
                return no("a clock is not on 26 MHz");
        return true;
    }

    /* Linux leaves it on, and then nothing is written. The first bootloader leaves it off. Looked at each time. If it does not come, the
     * block stays cut off from the bus, nothing touches it, and there is no sound. */
    bool island() noexcept {
        struct {
            using Area = mt6893_audio_island::Area;
            static constexpr Block of(Area area) noexcept {
                return area == Area::power ? Block::Spm : area == Area::bus ? Block::Infra : Block::Topckgen;
            }
            uint32_t read(Area area, uint32_t reg) noexcept { return hw.read(of(area), reg); }
            void write(Area area, uint32_t reg, uint32_t value) noexcept {
                if (area != Area::clocks) hw.write(of(area), reg, value);
            }
            uint64_t now_us() noexcept { return hw.now_us(); }
            void wait_us(uint32_t us) noexcept { hw.wait_us(us); }
            Hw &hw;
        } chip{hw_};
        const mt6893_audio_island::Result r = mt6893_audio_island::switch_on(chip);
        if (!r.was_on) hw_.say("the power island was off", mt6893_audio_island::detail::control, r.found);
        if (r.fine) {
            if (!r.was_on)
                hw_.say("the power island is on, microseconds for its memory",
                        mt6893_audio_island::detail::control, r.sram_us);
            return true;
        }
        using Failure = mt6893_audio_island::Failure;
        hw_.say(r.failure == Failure::clock          ? "the power island: a clock does not run"
                : r.failure == Failure::power_switch ? "the power island does not come up"
                : r.failure == Failure::sram         ? "the power island's memory does not come up"
                : r.failure == Failure::bus          ? "the power island stays cut off from the bus"
                                                     : "the power island does not keep its settings",
                r.offset, r.value);
        return false;
    }

    bool no(const char *why) noexcept {
        hw_.say(why);
        return false;
    }

    Hw &hw_;
    uint32_t users_ = 0u, codec_ = 0u;
};

} // namespace malum::mt6893_audio
