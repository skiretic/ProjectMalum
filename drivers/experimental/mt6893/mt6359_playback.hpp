// SPDX-License-Identifier: MIT
//
// MT6359 audio codec, playback side: headphone output, which also feeds the
// amplifiers of the speakers. Freestanding C++20, no allocation, no exceptions.
//
// "S n" in a comment is a section of audio-playback-SPEC.md, "L n" a limit of
// its section 1. The gain index counts backwards: 31 is off, 0 would be the
// loudest. The type Level cannot hold anything louder than 9, and it is the only
// way to the gain register, so L1 and L6 hold whatever the rest of the code does.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6359_playback {

// ---------------------------------------------------------------- constants

// S 3.2, row "input". True: the inputs are connected at index 30, before the
// ramp. Chosen because L9 then holds without its exception, and an offset of the
// converters comes through at -22 dB and not at the target. False: after the
// ramp, which is what the device has run with.
inline constexpr bool inputs_before_ramp = true;

// S 7, answer 3: whether a bit that still reads "on" after switching off makes the
// result false. Not before the first run without sound has shown what the chip
// reads while it is off. Until then it is only reported, see `off_report`.
inline constexpr bool on_bits_count = false;

// S 3.4: another system writes 0x0006 to the modulator first. Off by default.
inline constexpr bool modulator_prelude = false;

// S 3.5: bits 13:12 of 0x2588, 1 = no protection against short circuits.
// They are part of every value that is written there.
inline constexpr uint16_t no_short_protection = 0x3000;

inline constexpr uint32_t gain_step_us = 600;      // L7
inline constexpr uint32_t stage_step_us = 600;     // S 3.2, strength and fading
inline constexpr uint32_t pull_down_step_us = 100; // S 3.1
inline constexpr uint32_t supply_us = 240;         // S 3.1, VAUD18
inline constexpr uint32_t clock_us = 250;          // S 3.1, clocks
inline constexpr uint32_t digital_us = 250;        // S 3.1 and 3.2, digital power
inline constexpr uint32_t ground_us = 250;         // S 3.1, reference ground
inline constexpr uint32_t regulator_us = 100;      // S 3.1, negative regulator
inline constexpr uint32_t converter_us = 100;      // S 3.2, converters

// ------------------------------------------------------------------- public

enum class Permission : uint8_t { none, speakers, headphones };

// The first register that `check` did not find as it should be.
struct Finding {
    uint16_t address;
    uint16_t value;    // what it reads, 0 without an answer
    uint16_t expected; // under the mask of the bits that matter
    uint16_t mask;
    bool answered;
};

// What read otherwise than "off" after switching off, for the caller's log.
enum class Weight : uint8_t {
    must,   // gain or buffer: the result is false
    on_bit, // something still reads "on": counts only with `on_bits_count`
    remark, // never counts
};
struct OffReport {
    static constexpr size_t most = 32;
    struct Entry {
        Weight weight;
        Finding finding;
    };
    Entry entry[most];
    size_t count;
};

// ----------------------------------------------------------------- the gain

class Level {
  public:
    static constexpr uint8_t off_index = 31;
    static constexpr uint8_t rest_index = 30;
    static constexpr uint8_t loudest_ever = 9; // L1, L4

    static constexpr Level off() { return Level(off_index); }
    static constexpr Level rest() { return Level(rest_index); }

    // L2 to L4. Anything that is not a known permission counts as none.
    static constexpr uint32_t loudest(Permission permission) {
        switch (permission) {
        case Permission::speakers:
            return 11;
        case Permission::headphones:
            return 9;
        case Permission::none:
            break;
        }
        return 18;
    }
    static constexpr bool allowed(uint32_t index, Permission permission) {
        return index >= loudest(permission) && index <= off_index;
    }
    // "Off" for everything that is not allowed.
    static constexpr Level target(uint32_t index, Permission permission) {
        return allowed(index, permission) ? Level(static_cast<uint8_t>(index)) : off();
    }

    // L7: one index nearer to the goal, never more.
    constexpr Level toward(Level goal) const {
        if (goal.index_ < index_) return Level(static_cast<uint8_t>(index_ - 1));
        if (goal.index_ > index_) return Level(static_cast<uint8_t>(index_ + 1));
        return *this;
    }
    constexpr bool louder_than(Level other) const { return index_ < other.index_; }
    constexpr bool operator==(const Level &other) const { return index_ == other.index_; }
    constexpr uint8_t index() const { return index_; }

    // L6: both sides in one word, always the same.
    constexpr uint16_t word() const { return static_cast<uint16_t>(index_ | (index_ << 7)); }

  private:
    constexpr explicit Level(uint8_t index)
        : index_(index < loudest_ever || index > off_index ? off_index : index) {}
    uint8_t index_;
};

static_assert(Level::off().word() == 0x0F9F);

// -------------------------------------------------- what may be written: S 2

namespace detail {

struct Right {
    uint16_t address;
    uint16_t mask;
};

// Constant writes only. The gain (0x260C) is missing on purpose: see Level.
inline constexpr Right rights[] = {
    {0x0032, 0x3FF0}, {0x003C, 0xFFFF}, {0x003E, 0xFFFF}, {0x0040, 0x00FF}, {0x0088, 0x0E00},
    {0x07A8, 0x2000}, {0x1C9A, 0x0001}, {0x230C, 0x0066}, {0x2388, 0x0001}, {0x238A, 0x0001},
    {0x2394, 0x0003}, {0x2396, 0x00C5}, {0x239A, 0xFFFF}, {0x239E, 0xFFFF}, {0x24DE, 0xFFFF},
    {0x2536, 0x0003}, {0x2588, 0xFFFF}, {0x258A, 0xFFFF}, {0x258C, 0xFFFF}, {0x2590, 0xFFFF},
    {0x259A, 0xFFFF}, {0x259C, 0xFFFF}, {0x259E, 0x0380}, {0x25A0, 0x01C3}, {0x25A2, 0x0011},
    {0x25A4, 0x0015}, {0x2608, 0xFFFF},
};

constexpr bool permitted(uint16_t address, uint16_t mask, uint16_t value) {
    if ((value & ~mask) != 0 || mask == 0) return false;
    if (address == 0x2394 && value != 0) // L10: no test tone
        return false;
    if (address == 0x1C9A && value != 1) // VAUD18 is never switched off
        return false;
    if (address == 0x2588 && (value & 0xF000) != no_short_protection) // S 3.5
        return false;
    for (const Right &right : rights)
        if (right.address == address) return (mask & ~right.mask) == 0;
    return false;
}

struct Expected {
    uint16_t address;
    uint16_t mask;
    uint16_t value;
};

// S 2.5, by address. The gain is compared apart, since it depends on the index.
inline constexpr Expected playing[] = {
    {0x07A8, 0x2000, 0x2000}, {0x1C9E, 0x0001, 0x0001}, {0x230C, 0x0066, 0x0000},
    {0x2388, 0x0001, 0x0001}, {0x238A, 0x0001, 0x0001}, {0x2394, 0x0003, 0x0000},
    {0x2396, 0x00C5, 0x0000}, {0x239A, 0xFFFF, 0xCBA1}, {0x239E, 0xFFFF, 0x000B},
    {0x24DE, 0xFFFF, 0xC801}, {0x2536, 0x0003, 0x0001}, {0x2588, 0xFFFF, no_short_protection | 0x0AFF},
    {0x258A, 0xFFFF, 0x7703}, {0x258C, 0xFFFF, 0x8133}, {0x2590, 0xFFFF, 0x0000},
    {0x259A, 0xFFFF, 0xF200}, {0x259C, 0xFFFF, 0x0087}, {0x259E, 0x0380, 0x0080},
    {0x25A0, 0x01C3, 0x0000}, {0x25A2, 0x0011, 0x0001}, {0x25A4, 0x0015, 0x0015},
    {0x2608, 0xFFFF, 0x0000},
};

// S 7, answer 3. These two have to hold, and the pull-down may be released on
// them alone.
inline constexpr Expected must_off[] = {
    {0x2588, 0x0FFF, 0x0000},
    {0x260C, 0x0F9F, Level::off().word()},
};

// "On" bits that must not read "on".
inline constexpr Expected on_bits[] = {
    {0x230C, 0x0060, 0x0060}, {0x238A, 0x0001, 0x0000}, {0x2396, 0x0040, 0x0040}, {0x239A, 0x0001, 0x0000},
    {0x239E, 0x000B, 0x0000}, {0x24DE, 0x0001, 0x0000}, {0x258A, 0x00FF, 0x0000}, {0x25A4, 0x0015, 0x0000},
};

// The same for the shared parts, only if recording doesn't run.
inline constexpr Expected shared_off[] = {
    {0x07A8, 0x2000, 0x0000}, {0x230C, 0x0006, 0x0006}, {0x2388, 0x0001, 0x0000},
    {0x2396, 0x0085, 0x0085}, {0x2536, 0x0001, 0x0000}, {0x25A2, 0x0010, 0x0010},
};

// Everything else that we have written. Never counts.
inline constexpr Expected remarks[] = {
    {0x00D8, 0x0FF8, 0x0000}, {0x2394, 0x0003, 0x0000}, {0x258C, 0x0100, 0x0000}, {0x259A, 0xFFFF, 0x0000},
    {0x259C, 0xFFFF, 0x0000}, {0x25A0, 0x0100, 0x0100}, {0x25A2, 0x0001, 0x0000},
};

template <size_t count> constexpr size_t length(const Expected (&)[count]) {
    return count;
}
static_assert(length(must_off) + length(on_bits) + length(shared_off) + length(remarks) <= OffReport::most);

} // namespace detail

// ---------------------------------------------------------------- the class

// Chip offers:
//   bool change(uint16_t address, uint16_t mask, uint16_t value)
//   bool read(uint16_t address, uint16_t &value)
//   void wait_us(uint32_t)
//
// S 7, answer 4: the caller holds one lock around each whole operation of this
// object and of all others that use the same registers. No lock is taken here.
template <class Chip> class Playback {
  public:
    constexpr explicit Playback(Chip &chip) : chip_(chip) {}
    Playback(const Playback &) = delete;
    Playback &operator=(const Playback &) = delete;

    // From any state at all to "off", and what has to be set only once.
    // `others`: recording already runs (only if this is not the first call).
    bool take_over(bool others = false) {
        bool good = cut(others); // L8: its first write is index 31
        state_ = State::unknown;
        // Pins and settings: free, by address. All of it happens while the
        // output has no power.
        good &= put<0x0032, 0x3FF0, 0x3FF0>();
        good &= put<0x003C, 0xFFFF, 0x8888>();
        good &= put<0x003E, 0xFFFF, 0x8888>();
        good &= put<0x0040, 0x00FF, 0x0088>();
        good &= put<0x0088, 0x0E00, 0x0000>();
        good &= audio_pins(clock_pin); // S 2.1: clock and sync stay in the audio function
        good &= put<0x2536, 0x0002, 0x0000>();
        good &= put<0x2608, 0xFFFF, 0x0000>();
        if (good) state_ = State::off;
        return good;
    }

    // From off to playing at `index`. If it fails it has cut, but the shared parts
    // stay on, since it isn't told whether recording needs them. So after each
    // false, also after a refusal, the caller calls `cut(others)` with the true
    // answer; never `cut(false)` while recording runs (S 7, answer 1).
    bool rise(uint32_t index, Permission permission) {
        if (state_ != State::off || !Level::allowed(index, permission))
            return false; // L5: nothing has been touched
        state_ = State::unknown;
        if (!way_up(Level::target(index, permission))) {
            cut(true); // L11
            return false;
        }
        state_ = State::playing;
        return true;
    }

    // From playing to another index. If it fails it has cut, with the shared parts
    // left on: the caller then calls `cut(others)` with the true answer, never
    // `cut(false)` while recording runs. After a refusal it need not: the sound
    // goes on as it was. `index()` tells the two apart, it is 31 after a failure.
    bool move(uint32_t index, Permission permission) {
        if (state_ != State::playing || !Level::allowed(index, permission)) return false; // L5
        state_ = State::unknown;
        if (!glide(Level::target(index, permission))) {
            cut(true); // L11
            return false;
        }
        state_ = State::playing;
        return true;
    }

    bool go_down(bool others) {
        if (state_ == State::off) return true;
        if (state_ == State::playing) {
            state_ = State::unknown;
            if (way_down() && rest_off(others, true, false)) {
                state_ = State::off;
                return true;
            }
        }
        cut(others); // L12: it tries everything that is still to do
        return false;
    }

    // Off at once. True: gain and buffer read "off", and the chip has taken all the
    // other writes. What reads otherwise is in `off_report`.
    bool cut(bool others) {
        state_ = State::unknown;
        // S 4: gain, inputs, power, in this order and without a wait.
        write_level(Level::off());
        uint16_t now = 0;
        if (!chip_.read(0x2588, now)) now = 0;
        send(0x2588, 0xFFFF, static_cast<uint16_t>(no_short_protection | (now & 0x00FF)));
        buffer<0x0000>();
        // One more try, only ever toward silence, if one of them did not arrive.
        if (!silent()) {
            write_level(Level::off());
            buffer<0x0000>();
        }
        // S 3.2: stages and loops only after core and bias.
        const bool stages_off = stages(0, 0);
        const bool loops_off = loops(0, 0);
        chip_.wait_us(pull_down_step_us); // a step may just have been made
        pull_down(7, true);
        if (!rest_off(others, stages_off && loops_off, true)) return false;
        state_ = State::off;
        return true;
    }

    // Compares everything of S 2.5 with what plays at the present index.
    bool check(Finding &finding) {
        for (const detail::Expected &row : detail::playing)
            if (!compare(row, finding)) return false;
        return compare({0x260C, 0xFFFF, level_.word()}, finding);
    }

    uint32_t index() const { return level_.index(); }

    // About the last time that something was switched off.
    const OffReport &off_report() const { return report_; }

  private:
    enum class State : uint8_t { unknown, off, playing };

    // Parts of 0x2588, S 2.4.
    static constexpr uint16_t converters = 0x000F;
    static constexpr uint16_t core = 0x0030;
    static constexpr uint16_t bias = 0x00C0;
    static constexpr uint16_t inputs = 0x0A00;
    // Parts of 0x258A.
    static constexpr uint16_t main_stage = 0x0003;
    static constexpr uint16_t helper = 0x000C;
    static constexpr uint16_t feedback = 0x0030;
    static constexpr uint16_t joined = 0x00C0;
    // Parts of 0x259A.
    static constexpr uint16_t main_loop = 0x0200;
    static constexpr uint16_t helper_loop = 0x0C00;
    // Fields of 0x00D8.
    static constexpr uint16_t clock_pin = 0x0007;
    static constexpr uint16_t data_pins = 0x0FF8;

    // ---- writing

    bool send(uint16_t address, uint16_t mask, uint16_t value) { return chip_.change(address, mask, value); }

    // A constant write. One that S 2 does not allow doesn't compile.
    template <uint16_t address, uint16_t mask, uint16_t value> bool put() {
        static_assert(detail::permitted(address, mask, value));
        return send(address, mask, value);
    }

    template <uint16_t parts> bool buffer() { return put<0x2588, 0xFFFF, no_short_protection | parts>(); }

    // Both sides always together (S 3.3).
    bool stages(unsigned strength, uint16_t parts) {
        return send(0x258A, 0xFFFF, static_cast<uint16_t>((strength & 7) * 0x1100u | parts));
    }

    bool loops(unsigned fade, uint16_t which) {
        return send(0x259A, 0xFFFF, static_cast<uint16_t>((fade & 15) << 12 | which));
    }

    // The only place that writes the gain.
    bool write_level(Level level) {
        level_ = level;
        return send(0x260C, 0xFFFF, level.word());
    }

    bool reads_as(uint16_t address, uint16_t mask, uint16_t value) {
        uint16_t now = 0;
        return chip_.read(address, now) && (now & mask) == value;
    }

    bool compare(const detail::Expected &row, Finding &finding) {
        uint16_t now = 0;
        const bool answered = chip_.read(row.address, now);
        if (answered && (now & row.mask) == row.value) return true;
        finding = {row.address, answered ? now : uint16_t{0}, row.value, row.mask, answered};
        return false;
    }

    // Adds what reads otherwise to the report. True if there was nothing.
    template <size_t count> bool look_over(const detail::Expected (&rows)[count], Weight weight) {
        bool good = true;
        for (const detail::Expected &row : rows) {
            Finding finding{};
            if (compare(row, finding)) continue;
            good = false;
            if (report_.count < OffReport::most) report_.entry[report_.count++] = {weight, finding};
        }
        return good;
    }

    bool silent() {
        for (const detail::Expected &row : detail::must_off)
            if (!reads_as(row.address, row.mask, row.value)) return false;
        return true;
    }

    // L7: from where the chip is to the goal, one index at a time. The register
    // is read before each step and at the end, so that a write that got lost
    // cannot turn the next one into a step of two. L13: the wait follows the write.
    bool glide(Level goal) {
        for (;;) {
            if (!reads_as(0x260C, 0xFFFF, level_.word())) return false;
            if (level_ == goal) return true;
            if (!write_level(level_.toward(goal))) return false;
            chip_.wait_us(gain_step_us);
        }
    }

    // S 3.1: through all values, one at a time. The steps go by what was written
    // last, because it isn't known what the register reads while all is off; it is
    // read only if that is not known either. A difference doesn't stop the steps
    // (S 7, answer 3), but if the old value still stands, the write may have got
    // lost and is made again: so the next one is no step of two.
    // `insist`: go on after a write that failed (for switching off).
    bool pull_down(uint8_t goal, bool insist) {
        uint16_t word = 0;
        if (pull_ > 7) {
            if (chip_.read(0x258C, word)) {
                pull_ = pull_of(word);
            } else if (goal == 7) { // straight to the quiet end
                pull_ = 7;
                return send(0x258C, 0x7000, 0x7000);
            } else {
                return false;
            }
        }
        bool good = true;
        while (pull_ != goal) {
            const uint8_t before = pull_;
            const uint8_t next = static_cast<uint8_t>(before < goal ? before + 1 : before - 1);
            const uint16_t value = static_cast<uint16_t>(next << 12);
            pull_ = next;
            bool taken = send(0x258C, 0x7000, value);
            if (!taken && !insist) {
                pull_ = pull_unknown;
                return false;
            }
            chip_.wait_us(pull_down_step_us);
            const bool answered = chip_.read(0x258C, word);
            if (!answered && !insist) return false;
            if (!taken || (answered && pull_of(word) == before)) {
                taken = send(0x258C, 0x7000, value);
                chip_.wait_us(pull_down_step_us);
            }
            good &= taken;
        }
        if (!good) pull_ = pull_unknown; // the next one has to read it
        return good;
    }
    static constexpr uint8_t pull_of(uint16_t word) { return static_cast<uint8_t>(word >> 12 & 7); }

    // The clock pin, or clock and data pins, and the sync pin, into the audio
    // function (1). Wrong bits go first, so that a pin passes through "plain"
    // and not through a third function. Bit 0 is never cleared (S 2.1).
    bool audio_pins(uint16_t fields) {
        uint16_t now = 0;
        if (!chip_.read(0x00D8, now)) return false;
        const uint16_t wrong = now & fields & 0x0DB6;
        const uint16_t missing = static_cast<uint16_t>(~now & fields & 0x0249);
        if (wrong != 0 && !send(0x00DC, 0xFFFF, wrong)) return false;
        if (missing != 0 && !send(0x00DA, 0xFFFF, missing)) return false;
        if (!chip_.read(0x00DE, now)) return false;
        if ((now & 0x0006) != 0 && !send(0x00E2, 0xFFFF, now & 0x0006)) return false;
        return (now & 0x0001) != 0 || send(0x00E0, 0xFFFF, 0x0001);
    }

    bool plain_data_pins() { return send(0x00DC, 0xFFFF, data_pins); }

    // ---- the ways

    bool way_up(Level target) {
        // L8 once more: whatever has happened since we switched off.
        if (!write_level(Level::off())) return false;
        chip_.wait_us(gain_step_us);
        if (!silent() || (on_bits_count && !reads_as(0x258A, 0x00FF, 0)))
            return false; // somebody else has switched the output on
        // S 3.1: VAUD18 first, everything runs on it; then crystal and global
        // bias, from which the rest derives.
        if (!(put<0x2608, 0xFFFF, 0x0000>() && put<0x1C9A, 0x0001, 0x0001>())) return false;
        chip_.wait_us(supply_us);
        if (!reads_as(0x1C9E, 0x0001, 0x0001)) return false;
        if (!(put<0x07A8, 0x2000, 0x2000>() && put<0x25A2, 0x0010, 0x0000>())) return false;
        // S 3.1: the pull-down at full strength before anything else analog.
        if (!pull_down(7, false)) return false;
        // Stability and the low resistance of the reference ground. The whole
        // word keeps the pull-down at 7.
        if (!put<0x258C, 0xFFFF, 0xF133>()) return false;
        // Pins against clocks: free (S 3.3). Clocks: the input, then its users.
        if (!(audio_pins(clock_pin | data_pins) && put<0x2536, 0x0003, 0x0001>() &&
              put<0x230C, 0x0066, 0x0000>()))
            return false;
        static_assert(ground_us <= clock_us); // one wait for both rows
        chip_.wait_us(clock_us);
        if (!(put<0x2396, 0x00C5, 0x0000>() && put<0x2388, 0x0001, 0x0001>())) return false;
        chip_.wait_us(digital_us);
        // Source before its user; scrambler, clock and reset before the FIFO.
        if (!(put<0x2394, 0x0003, 0x0000>() && put<0x239A, 0xFFFF, 0xCBA1>())) return false;
        if constexpr (modulator_prelude) {
            if (!put<0x239E, 0xFFFF, 0x0006>()) return false;
        }
        if (!(put<0x239E, 0xFFFF, 0x0002>() && put<0x239E, 0xFFFF, 0x0003>() &&
              put<0x239E, 0xFFFF, 0x000B>() && put<0x238A, 0x0001, 0x0001>()))
            return false;
        // Settings of the analog part: free among each other, by address.
        if (!(put<0x2590, 0xFFFF, 0x0000>() && put<0x259C, 0xFFFF, 0x0087>() &&
              put<0x259E, 0x0380, 0x0080>() && put<0x25A0, 0x00C3, 0x0000>()))
            return false;
        // S 3.1: 31 to 30 while there is no power.
        if (!glide(Level::rest())) return false;
        // Bias source; the pump's settings before the pump, the pump before the
        // negative regulator; remote sensing before the converters' regulator.
        // Between the two regulators the order is free: the negative one comes last,
        // because its 100 us have to pass next.
        if (!(put<0x25A0, 0x0100, 0x0000>() && put<0x24DE, 0xFFFF, 0xC800>() &&
              put<0x24DE, 0xFFFF, 0xC801>() && put<0x25A4, 0x0004, 0x0004>() &&
              put<0x25A4, 0x0001, 0x0001>() && put<0x25A4, 0x0010, 0x0010>()))
            return false;
        chip_.wait_us(regulator_us);
        // S 3.2: the helper holds the output before bias and core come.
        if (!(loops(0, helper_loop) && stages(0, helper | feedback) && buffer<bias>() &&
              buffer<bias | core>()))
            return false;
        // The main stage: its loop, the connection, then itself at strength 0.
        if (!(loops(0, helper_loop | main_loop) && stages(0, helper | feedback | joined) &&
              stages(0, helper | feedback | joined | main_stage)))
            return false;
        chip_.wait_us(stage_step_us);
        for (unsigned strength = 1; strength <= 7; ++strength) {
            if (!stages(strength, helper | feedback | joined | main_stage)) return false;
            chip_.wait_us(stage_step_us);
        }
        for (unsigned fade = 1; fade <= 15; ++fade) {
            if (!loops(fade, helper_loop | main_loop)) return false;
            chip_.wait_us(stage_step_us);
        }
        // Feedback open; the helper's loop goes while the stages are still
        // joined; the helper goes; then they are separated.
        if (!(stages(7, helper | joined | main_stage) && loops(15, main_loop) &&
              stages(7, joined | main_stage) && stages(7, main_stage)))
            return false;
        // Converters: clock out of reset, power, 100 us.
        if (!(put<0x25A2, 0x0001, 0x0001>() && buffer<bias | core | converters>())) return false;
        chip_.wait_us(converter_us);
        // The inputs are connected alone, never together with the converters.
        if (!reads_as(0x2588, 0xFFFF, no_short_protection | bias | core | converters)) return false;
        if constexpr (inputs_before_ramp) {
            if (!(buffer<bias | core | converters | inputs>() && glide(target))) return false;
        } else {
            if (!(glide(target) && buffer<bias | core | converters | inputs>())) return false;
        }
        return pull_down(0, false); // S 3.2: last of all
    }

    // The way up, mirrored, to an output buffer without power.
    bool way_down() {
        // While it plays 0x258C reads as written, so somebody else's change shows.
        if (!reads_as(0x260C, 0xFFFF, level_.word()) || !reads_as(0x258C, 0x7000, 0) || !pull_down(7, false))
            return false;
        // At 31 it stays at 31: going to 30 would make it louder.
        if (level_.louder_than(Level::rest()) && !glide(Level::rest())) return false;
        // Inputs open before the converters go.
        if (!(buffer<bias | core | converters>() && buffer<bias | core>())) return false;
        // The helper takes the output back: loop, stage with its connection,
        // feedback, and that faded in.
        if (!(loops(15, helper_loop | main_loop) && stages(7, helper | joined | main_stage) &&
              stages(7, helper | feedback | joined | main_stage)))
            return false;
        chip_.wait_us(stage_step_us);
        for (unsigned fade = 15; fade-- > 0;) {
            if (!loops(fade, helper_loop | main_loop)) return false;
            chip_.wait_us(stage_step_us);
        }
        for (unsigned strength = 7; strength-- > 0;) {
            if (!stages(strength, helper | feedback | joined | main_stage)) return false;
            chip_.wait_us(stage_step_us);
        }
        // Main stage, its loop while the stages are joined, core, bias, helper.
        return stages(0, helper | feedback | joined) && loops(0, helper_loop) && buffer<bias>() &&
               buffer<0x0000>() && stages(0, 0) && loops(0, 0) && glide(Level::off());
    }

    // Everything behind the buffer, then the pull-down. `so_far`: the chip has taken
    // the writes before. `insist`: a write that failed is no reason to end here.
    // What reads otherwise than "off" gets a second round of writes; whether it
    // counts after that: S 7, answer 3.
    bool rest_off(bool others, bool so_far, bool insist) {
        bool taken = so_far, on_bits_off = false;
        for (int round = 0; round < 2; ++round) {
            if (round != 0) { // toward silence only
                taken = write_level(Level::off());
                taken &= buffer<0x0000>();
                taken &= stages(0, 0);
                taken &= loops(0, 0);
            }
            taken &= write_rest_off(others);
            if (!taken && !insist) return false;
            report_.count = 0;
            const bool musts = look_over(detail::must_off, Weight::must);
            on_bits_off = look_over(detail::on_bits, Weight::on_bit);
            if (!others) on_bits_off &= look_over(detail::shared_off, Weight::on_bit);
            const bool rest = look_over(detail::remarks, Weight::remark);
            if (taken && musts && on_bits_off && rest) break;
        }
        // The pull-down stays if the output might still have power.
        if (!silent()) return false;
        const bool released = pull_down(0, true);
        return released && taken && (on_bits_off || !on_bits_count);
    }

    // Nothing keeps a later write from being tried (L12). True: all were taken.
    bool write_rest_off(bool others) {
        bool good = true;
        // S 3.2: the negative regulator before the pump, the rest free.
        good &= put<0x25A4, 0x0010, 0x0000>();
        good &= put<0x24DE, 0xFFFF, 0xC800>();
        good &= put<0x25A4, 0x0005, 0x0000>();
        good &= put<0x25A2, 0x0001, 0x0000>();
        good &= put<0x25A0, 0x0100, 0x0100>();
        good &= put<0x259C, 0xFFFF, 0x0000>();
        good &= put<0x258C, 0x0100, 0x0000>(); // while the pull-down is at 7
        // Filter, modulator, scrambler, 250 us, power, 250 us, clocks. Modulator
        // before scrambler, because S 3.1 wants the scrambler on whenever the FIFO
        // is enabled; the filter in front of both is free.
        good &= put<0x238A, 0x0001, 0x0000>();
        good &= put<0x239E, 0xFFFF, 0x0000>();
        good &= put<0x239A, 0xFFFF, 0xCBA0>();
        good &= put<0x2394, 0x0003, 0x0000>();
        chip_.wait_us(digital_us);
        if (others) {
            good &= put<0x2396, 0x0040, 0x0040>();
        } else {
            good &= put<0x2396, 0x00C5, 0x00C5>();
            good &= put<0x2388, 0x0001, 0x0000>();
        }
        chip_.wait_us(digital_us);
        if (others) {
            good &= put<0x230C, 0x0060, 0x0060>();
        } else {
            // The users of a clock before the clock, the crystal last.
            good &= put<0x230C, 0x0066, 0x0066>();
            good &= put<0x2536, 0x0001, 0x0000>();
            good &= put<0x25A2, 0x0010, 0x0010>();
            good &= put<0x07A8, 0x2000, 0x0000>();
        }
        good &= plain_data_pins(); // S 2.1: not driven when the chip starts anew
        return good;
    }

    static constexpr uint8_t pull_unknown = 8;

    Chip &chip_;
    Level level_ = Level::off();
    State state_ = State::unknown;
    uint8_t pull_ = pull_unknown; // pull-down, as written last
    OffReport report_ = {};
};

} // namespace malum::mt6359_playback
