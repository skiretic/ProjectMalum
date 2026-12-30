// SPDX-License-Identifier: MIT
#pragma once
/* The power chip's plug detection as the handheld showed it on 2026-12-27, for malum_audio_sim=1 and the host tests. The low
 * byte of its state register was 0xFF until the first plug, 0x2001 with it in, 0x2003 with it out again: bits 1 and 0 follow the
 * contact, and bits 7 and 6 keep the first change until somebody acknowledges it. AsSeen does what the second run showed: after
 * that the register says 0xFF, the new change waits in 0x26AC, and nothing moves, whatever is plugged in, until the
 * detection is set up again. The others are guesses that the driver has to be safe with, too. Blind: no set-up after the first
 * one helps, and the waiting change is the only sign of it. */

#include <stdint.h>

namespace malum::mt6893_audio::jack {

class SimChip {
  public:
    enum class Kind : uint8_t { AcknowledgeIsEnough, NeedsSetUp, Stuck, AsSeen, Blind };
    static constexpr uint32_t kKinds = 5u;

    constexpr explicit SimChip(bool in = false, Kind kind = Kind::AsSeen) noexcept
        : kind_(kind), in_(in), kept_(in), used_(in) {}

    void plug(bool in) noexcept {
        in_ = in;
        look();
    }
    bool plugged() const noexcept { return in_; }

    /* After every write of a register: its whole new value. */
    void written(uint16_t reg, uint16_t value) noexcept {
        if (reg == 0x26ACu) {
            const bool asks = (value & 0x0400u) != 0u;
            if (as_seen()) {
                if (asks) waits_ = false;
                /* The end of it: the answer is a new one, and "empty" is the last for now. */
                if (asks_ && !asks && on_ && kept_ != in_) {
                    kept_ = in_;
                    waits_ = true;
                    blind_ = !in_;
                }
            } else if (asks) {
                acknowledged_ = kind_ != Kind::Stuck;
                if (kind_ == Kind::AcknowledgeIsEnough) waits_ = false;
            }
            asks_ = asks;
        } else if (reg == 0x268Au) {
            const bool on = (value & 0x0040u) != 0u;
            if (on && !on_ && as_seen()) {
                blind_ = waits_ = kind_ == Kind::Blind && used_;
                kept_ = false;
            } else if (on && !on_ && acknowledged_) {
                waits_ = false;
            }
            on_ = on;
        }
        look();
    }
    /* `stored`: what was written there last. */
    uint16_t read(uint16_t reg, uint16_t stored) const noexcept {
        if (reg == 0x26BCu)
            return static_cast<uint16_t>((used_ ? 0x2000u : 0u) | (kept_ ? 0u : 0x00FCu) |
                                         (in_ && !blind_ ? 1u : 3u));
        if (reg == 0x26ACu) return static_cast<uint16_t>((stored & ~4u) | (waits_ && !asks_ ? 4u : 0u));
        if (reg == 0x2334u) return waits_ ? 0x0040u : 0u;
        return stored;
    }

  private:
    void look() noexcept {
        if (!on_ || waits_ || asks_ || blind_ || kept_ == in_) return;
        kept_ = in_;
        waits_ = used_ = true;
        acknowledged_ = false;
    }

    bool as_seen() const noexcept { return kind_ == Kind::AsSeen || kind_ == Kind::Blind; }

    Kind kind_;
    bool in_, kept_, used_;
    bool on_ = true, waits_ = false, asks_ = false, acknowledged_ = false, blind_ = false;
};

} // namespace malum::mt6893_audio::jack
