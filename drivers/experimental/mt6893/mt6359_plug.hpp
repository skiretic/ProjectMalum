// SPDX-License-Identifier: MIT
//
// MT6359, plug detection of the headphone jack. Freestanding C++20, no
// allocation, no exceptions.
//
// "S n" in a comment is a section of audio-jack-SPEC.md, "J n" a limit of its
// section 1. Whatever is in doubt is "not clear": that keeps the speakers silent
// and the headphones quiet.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6359_plug {

enum class Result : uint8_t { not_clear, empty, plugged };

// For the caller's log.
enum class What : uint8_t {
    set_up_again,      // address 0x26BC, its last value: why the repair was needed
    no_answer,         // register that could not be read
    reads_differently, // register and value; the answer does not count
    other_setting,     // the same for a setting that does not count (S 2.3)
    write_failed,      // register, value that was meant
    change_stays,      // the acknowledgement had no effect
    given_up,          // J6
    waits_for_plug,    // "empty", after something else or at a start
};

struct Raw {
    uint16_t answer;  // last value of 0x26BC
    uint32_t repairs; // since the last clear answer
};

// ---------------------------------------------------------------- constants

// S 2.1, second table: settings of the detection of the plug's kind. The device
// has only run with them. False leaves out those that are probably not needed.
inline constexpr bool kind_settings = true;

inline constexpr uint32_t tick_us = 10000;
inline constexpr uint32_t settle_us = 300000;      // J3
inline constexpr uint32_t machine_reset_us = 2000; // S 3, time
inline constexpr uint32_t machine_released_us = 1000;
inline constexpr uint32_t acknowledge_us = 1000; // S 2.2, at most
inline constexpr uint32_t look_us = 1000;        // S 4, between looks at a start
inline constexpr uint32_t looks_for_empty = 5;   // also needed in play: J4

// In ticks. A set-up ends inside a tick, so the first one afterwards comes less
// than 10 ms later: one more than 300 ms / 10 ms.
inline constexpr uint32_t settle_ticks = settle_us / tick_us + 1;
inline constexpr uint32_t unusable_ticks = 5;      // 50 ms
inline constexpr uint32_t second_after_ticks = 20; // 200 ms
inline constexpr uint32_t later_after_ticks = 100; // 1 s
inline constexpr uint32_t most_repairs = 6;        // J6

// ----------------------------------------------------------------- decision

// S 2.3. `answer` is 0x26BC, `confirm` 0x26AC.
constexpr Result decide(uint16_t answer, uint16_t confirm, bool reads_back) {
    if (!reads_back || answer == 0xFFFF) return Result::not_clear;
    const unsigned contact = answer & 3u;
    const unsigned kept = (answer >> 6) & 3u;
    if ((answer & 0x00FF) == 0x00FF && (confirm & 0x0004) == 0) return Result::empty;
    if (kept == 0 && contact != 3) return Result::plugged; // also while a change waits
    return Result::not_clear;
}

namespace detail {

struct Setting {
    uint16_t address, mask, value;
};

// S 2.1, by address: their order isn't known to matter. 0x2528 bit 0 and the
// acknowledge bits are not here, and `sound` below keeps them out.
inline constexpr Setting settings[] = {
    {0x24E2, 0x0001, 0x0001}, {0x2528, 0x3074, 0x3004}, {0x252C, 0x188F, 0x008F}, {0x252E, 0xFFFF, 0x0000},
    {0x2530, 0x0004, 0x0004}, {0x2532, 0x0103, 0x0103}, {0x268C, 0xFFFF, 0x0067}, {0x2694, 0xFFFF, 0x0041},
    {0x26A4, 0xF0FF, 0x5035}, {0x26A6, 0xFFFF, 0x000E}, {0x26AC, 0x7000, 0x1000}, {0x26AE, 0xFFFF, 0x0027},
    {0x26B0, 0xFFFF, 0x0100},
};

inline constexpr Setting kind_only[] = {
    {0x268E, 0xFFFF, 0x04FF}, {0x2690, 0xFFFF, 0x04FF}, {0x2692, 0xFFFF, 0x81F0}, {0x2698, 0xFFFF, 0x0800},
    {0x269A, 0xFFFF, 0x0800}, {0x269E, 0xFFFF, 0x0020}, {0x26A0, 0xFFFF, 0x0044},
};

// J5: nothing in the tables can reach the supply of a headset's microphone.
template <size_t count> constexpr bool sound(const Setting (&table)[count]) {
    for (const Setting &row : table) {
        if ((row.value & ~row.mask) != 0) return false;
        if (row.address == 0x2528 && (row.mask & 1) != 0) return false;
        if (row.address == 0x26AC && row.mask != 0x7000) return false;
        if (row.address < 0x24E2 || row.address > 0x26B0 || row.address == 0x268A || row.address == 0x260C)
            return false;
    }
    return true;
}
static_assert(sound(settings) && sound(kind_only));

// S 2.3, "reads back": these count. 0x26AC is looked at with every answer, the
// others in turn.
inline constexpr Setting counting[] = {
    {0x268A, 0x1443, 0x0040}, {0x268C, 0xFFFF, 0x0067}, {0x2528, 0x3074, 0x3004},
    {0x252C, 0x188F, 0x008F}, {0x2532, 0x0103, 0x0103},
};
inline constexpr size_t counting_rows = sizeof(counting) / sizeof(counting[0]);
inline constexpr Setting confirm_row = {0x26AC, 0x7500, 0x1000};

constexpr bool counts(uint16_t address) {
    for (const Setting &row : counting)
        if (row.address == address) return true;
    return address == confirm_row.address;
}

} // namespace detail

// ---------------------------------------------------------------- the class

// Chip offers:
//   bool change(uint16_t address, uint16_t mask, uint16_t value)
//   bool read(uint16_t address, uint16_t &value)
//   void wait_us(uint32_t)
//   bool stopping()
//   void note(What what, uint16_t address, uint16_t value)
//
// S 7, answer 3: the caller holds one lock around each whole operation of this
// object and of all others that use the same registers. No lock is taken here.
template <class Chip> class Plug {
  public:
    constexpr explicit Plug(Chip &chip) : chip_(chip) {}
    Plug(const Plug &) = delete;
    Plug &operator=(const Plug &) = delete;

    // Once, from any state. Waits until answers count, so that the first start
    // for headphones only can use them.
    bool arrange() {
        last_ = Result::not_clear;
        forget();
        if (!set_up()) return false;
        settled_ = settle();
        return true;
    }

    Result at_start(bool speakers_possible) {
        started_ = true;
        last_ = Result::not_clear;
        if (!speakers_possible && settled_ && read_everything(false) && look(false) == Result::plugged) {
            forget();
            return last_ = Result::plugged;
        }
        // Always a new set-up: an empty jack can be the picture of a blind chip.
        forget();
        if (!set_up() || !settle()) return last_;
        settled_ = true;
        if (!read_everything(false)) return last_;
        for (uint32_t i = 0; i < looks_for_empty; ++i) {
            if (i != 0) chip_.wait_us(look_us);
            const Result now = look(true);
            if (now != Result::empty) return last_ = now;
        }
        chip_.note(What::waits_for_plug, 0x26BC, answer_);
        empty_looks_ = looks_for_empty;
        return last_ = Result::empty;
    }

    Result tick() {
        last_ = Result::not_clear; // J1, also if something below returns early
        if (!started_ || given_up_) return last_;
        if (settle_left_ != 0) {
            // J3. Counted in ticks, nothing is waited for or looked at.
            if (--settle_left_ != 0) return last_;
            settled_ = true;
        }
        if (settled_) {
            const Result now = look(true);
            if (now != Result::not_clear) {
                unusable_ = 0;
                // J4: a plug is believed at once, "empty" after anything else
                // only at the fifth look in a row.
                if (now == Result::plugged) {
                    empty_looks_ = 0;
                } else if (empty_looks_ < looks_for_empty) {
                    if (++empty_looks_ < looks_for_empty) return last_;
                    chip_.note(What::waits_for_plug, 0x26BC, answer_);
                }
                repairs_ = 0;
                pause_left_ = 0;
                return last_ = now;
            }
        }
        empty_looks_ = 0;
        if (pause_left_ != 0) --pause_left_;
        if (unusable_ < unusable_ticks) {
            ++unusable_;
            return last_;
        }
        if (pause_left_ == 0 && !chip_.stopping()) repair();
        return last_;
    }

    Result glance() {
        last_ = Result::not_clear;
        // All of the set-up and not one register of it, since nothing looks at the
        // others in between: an idle chip also reads 0x00FF (S 7, answer 2).
        if (started_ && settled_ && !given_up_ && read_everything(false)) last_ = look(false);
        return last_;
    }

    Result last() const { return last_; }
    Raw raw() const { return {answer_, repairs_}; }

  private:
    static constexpr uint16_t on_bit = 0x0040;
    static constexpr uint16_t machine_reset = 0x0002;
    static constexpr uint16_t block_reset = 0x0002;
    static constexpr uint16_t acknowledge = 0x0500;
    static constexpr uint16_t waiting = 0x0005;

    void forget() {
        given_up_ = false;
        repairs_ = 0;
        unusable_ = 0;
        pause_left_ = 0;
        settle_left_ = 0;
        empty_looks_ = 0;
    }

    // ---- reading

    bool matches(const detail::Setting &row, uint16_t value) const { return (value & row.mask) == row.value; }

    // Notes go out once per run of unusable answers, not a hundred times a second.
    void tell(What what, uint16_t address, uint16_t value) {
        if (unusable_ == 0) chip_.note(what, address, value);
    }

    bool reads_back(const detail::Setting &row) {
        uint16_t value = 0;
        if (!chip_.read(row.address, value)) {
            tell(What::no_answer, row.address, 0);
            return false;
        }
        if (matches(row, value)) return true;
        tell(What::reads_differently, row.address, value);
        return false;
    }

    // Everything that counts; with `others` also the rest, which is only noted.
    bool read_everything(bool others) {
        bool good = true;
        for (const detail::Setting &row : detail::counting)
            good &= reads_back(row);
        good &= reads_back(detail::confirm_row);
        if (others) {
            note_others(detail::settings);
            if constexpr (kind_settings) note_others(detail::kind_only);
        }
        return good;
    }
    template <size_t count> void note_others(const detail::Setting (&table)[count]) {
        for (const detail::Setting &row : table) {
            uint16_t value = 0;
            if (!detail::counts(row.address) && chip_.read(row.address, value) && !matches(row, value))
                chip_.note(What::other_setting, row.address, value);
        }
    }

    // One look: at most three reads. The answer comes before the waiting change:
    // a plug that arrives in between shows in the second.
    Result look(bool one_setting) {
        uint16_t answer = 0;
        if (!chip_.read(0x26BC, answer)) {
            tell(What::no_answer, 0x26BC, 0);
            return Result::not_clear;
        }
        answer_ = answer;
        // 0 has never been seen; like 0xFFFF it is what a broken read looks like,
        // and as "plugged" it would let headphones be loud (J2).
        if (answer == 0x0000 || answer == 0xFFFF) {
            tell(What::no_answer, 0x26BC, answer);
            return Result::not_clear;
        }
        uint16_t confirm = 0;
        if (!chip_.read(0x26AC, confirm)) {
            tell(What::no_answer, 0x26AC, 0);
            return Result::not_clear;
        }
        bool good = matches(detail::confirm_row, confirm);
        if (!good) tell(What::reads_differently, 0x26AC, confirm);
        if (one_setting) {
            // One that is wrong is looked at again until it is right.
            if (reads_back(detail::counting[turn_]))
                turn_ = (turn_ + 1) % detail::counting_rows;
            else
                good = false;
        }
        return decide(answer, confirm, good);
    }

    // ---- writing

    // S 3: a write can be refused for a moment, so each one gets a second try.
    // The machine's stop ends a set-up before its next write.
    bool put(uint16_t address, uint16_t mask, uint16_t value) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (chip_.stopping()) return false;
            if (chip_.change(address, mask, value)) return true;
        }
        chip_.note(What::write_failed, address, value);
        return false;
    }

    // A bit that has to be 0 before anything else may happen: written until it
    // reads so. It doesn't ask `stopping`, and has more tries than `put`.
    bool take_back(uint16_t address, uint16_t bits) {
        for (int attempt = 0; attempt < 8; ++attempt) {
            chip_.change(address, bits, 0);
            uint16_t value = 0;
            if (chip_.read(address, value) && (value & bits) == 0) return true;
        }
        chip_.note(What::write_failed, address, 0);
        return false;
    }

    template <size_t count> bool put_all(const detail::Setting (&table)[count]) {
        for (const detail::Setting &row : table) {
            if (!put(row.address, row.mask, row.value)) return false;
            // One that got lost is written again. If it still reads as something
            // else, that only counts for the list in S 2.3.
            uint16_t value = 0;
            if (chip_.read(row.address, value) && !matches(row, value) &&
                !put(row.address, row.mask, row.value))
                return false;
        }
        return true;
    }

    // S 3. On success it is on and reads back; its answers do not count yet.
    bool set_up() {
        settled_ = false; // J3: nothing from before counts
        turn_ = 0;
        // Off before all else; bits 0, 10 and 12 stay 0 from here on.
        if (!put(0x268A, 0x1441, 0x0000)) return false;
        uint16_t value = 0;
        if (!chip_.read(0x268A, value) || (value & on_bit) != 0)
            return false; // no setting may change while it is on
        // Block reset before the settings: it may clear them.
        if (!put(0x2320, block_reset, block_reset) || !put(0x2320, block_reset, 0x0000)) return false;
        // S 7, answer 2: what else reads oddly while it is off is no failure. But a
        // write that got lost is made again; here and below.
        if (chip_.read(0x2320, value) && (value & block_reset) != 0) take_back(0x2320, block_reset);
        // Reset of the state machine: free against the block's; its own times.
        if (!put(0x268A, machine_reset, machine_reset)) return false;
        if (chip_.read(0x268A, value) && (value & machine_reset) == 0 &&
            !put(0x268A, machine_reset, machine_reset)) // it got lost
            return false;
        chip_.wait_us(machine_reset_us);
        if (!put(0x268A, machine_reset, 0x0000)) return false;
        if (chip_.read(0x268A, value) && (value & machine_reset) != 0)
            take_back(0x268A, machine_reset); // counts only once it is on
        chip_.wait_us(machine_released_us);
        if (!put_all(detail::settings)) return false;
        if constexpr (kind_settings) {
            if (!put_all(detail::kind_only)) return false;
        }
        // Acknowledge while it is off, then the latched interrupts.
        if (!take_change() || !put(0x2334, 0xFFFF, 0x0060)) return false;
        // Whatever says "done" but isn't must show before it goes on.
        if (!chip_.read(0x26AC, value) || (value & (acknowledge | waiting)) != 0) return false;
        if (!put(0x268A, on_bit, on_bit)) return false;
        return read_everything(true);
    }

    bool take_change() {
        if (chip_.stopping()) return false;
        // A failure here is found below: either way the bits are taken back.
        if (!chip_.change(0x26AC, acknowledge, acknowledge) && !chip_.stopping())
            chip_.change(0x26AC, acknowledge, acknowledge);
        bool gone = false;
        uint16_t value = 0;
        for (uint32_t waited = 0;; waited += acknowledge_us / 10) {
            gone = chip_.read(0x26AC, value) && (value & waiting) == 0;
            if (gone || waited >= acknowledge_us) break;
            chip_.wait_us(acknowledge_us / 10);
        }
        const bool back = take_back(0x26AC, acknowledge);
        if (!gone) chip_.note(What::change_stays, 0x26AC, value);
        return gone && back;
    }

    // Only for `arrange` and `at_start`. False: the machine stops.
    bool settle() {
        for (uint32_t waited = 0; waited < settle_us; waited += tick_us) {
            if (chip_.stopping()) return false;
            chip_.wait_us(tick_us);
        }
        return !chip_.stopping();
    }

    void repair() {
        if (repairs_ >= most_repairs) {
            given_up_ = true;
            chip_.note(What::given_up, 0x26BC, answer_);
            return;
        }
        chip_.note(What::set_up_again, 0x26BC, answer_);
        ++repairs_;
        unusable_ = 0;
        // A set-up that failed keeps the same times; its answers never count.
        const bool good = set_up();
        settle_left_ = good ? settle_ticks : 0;
        pause_left_ = settle_ticks_for(good) + (repairs_ == 1 ? second_after_ticks : later_after_ticks);
    }
    // With a good set-up the pause only starts to run after the settling.
    static constexpr uint32_t settle_ticks_for(bool good) { return good ? 0 : settle_ticks; }

    Chip &chip_;
    size_t turn_ = 0;
    uint32_t repairs_ = 0;
    uint32_t unusable_ = 0;
    uint32_t settle_left_ = 0;
    uint32_t pause_left_ = 0;
    uint32_t empty_looks_ = 0; // in a row
    uint16_t answer_ = 0;
    Result last_ = Result::not_clear;
    bool started_ = false; // there has been a start
    bool settled_ = false; // answers count
    bool given_up_ = false;
};

} // namespace malum::mt6359_plug
