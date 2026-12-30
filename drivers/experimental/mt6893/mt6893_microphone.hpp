// SPDX-License-Identifier: MIT
//
// Recording from the built-in microphone: MT6359 (power chip) and MT6893 (audio
// block of the main processor), and the choice of the phases of the link between
// them. Freestanding C++20, no allocation, no exceptions.
//
// "S n" in a comment is a section of audio-microphone-SPEC.md, "M n" a limit of
// its section 1.
#pragma once

#include <stddef.h>
#include <stdint.h>

// ================================================================ the phases
namespace malum::mt6893_lanes {

inline constexpr int steps = 43; // 0 to 42
inline constexpr uint8_t no_answer = 0xFF;

// After how many cycles the pattern came, for each step. More than 15 counts as
// no answer.
struct Lane {
    uint8_t number[steps];
};

struct Choice {
    bool measured;
    uint8_t phase0, phase1;
    uint8_t number0, number1; // no_answer if there was none
    uint8_t room;             // the smaller one of the two
    uint16_t alignment;       // for 0xE28, bits 15:12 and 8
};

// What the meter saw with one setting of the receiver.
struct Picture {
    Lane lane0, lane1;
};

// S 8, answer 1: the default. The last step before the first change in every
// start so far, and nearly what the device has recorded with.
struct FixedPhases {
    uint8_t phase0, phase1;
};
inline constexpr FixedPhases fixed_phases = {0, 0};
static_assert(fixed_phases.phase0 < steps && fixed_phases.phase1 < steps);

namespace detail {

constexpr bool answered(uint8_t number) {
    return number <= 15;
}

// How many steps to the nearest one that is different or outside. 0 without an
// answer.
constexpr int room(const Lane &lane, int step) {
    if (!answered(lane.number[step])) return 0;
    for (int distance = 1;; ++distance) {
        const int left = step - distance, right = step + distance;
        if (left < 0 || right >= steps) return distance;
        if (lane.number[left] != lane.number[step] || lane.number[right] != lane.number[step])
            return distance;
    }
}

// Two different numbers. Holes alone are no change: they don't show where the
// edge passes.
constexpr bool changes(const Lane &lane) {
    uint8_t first = no_answer;
    for (uint8_t number : lane.number) {
        if (!answered(number)) continue;
        if (first == no_answer)
            first = number;
        else if (number != first)
            return true;
    }
    return false;
}

constexpr uint16_t alignment(uint8_t a, uint8_t b) {
    return static_cast<uint16_t>(a >= b ? (a - b) << 12 : ((b - a) << 12) | 0x0100);
}

struct Pair {
    int step0, step1, smaller, larger;
};

} // namespace detail

// S 5. Of several equally good pairs the one with more room on the other lane,
// then the lowest step of lane 0, then of lane 1.
constexpr Choice choose(const Lane &lane0, const Lane &lane1) noexcept {
    int room0[steps] = {}, room1[steps] = {};
    for (int i = 0; i < steps; ++i) {
        room0[i] = detail::room(lane0, i);
        room1[i] = detail::room(lane1, i);
    }
    detail::Pair equal = {0, 0, 0, 0}, any = {0, 0, 0, 0};
    for (int i = 0; i < steps; ++i) {
        for (int j = 0; j < steps; ++j) {
            const int smaller = room0[i] < room1[j] ? room0[i] : room1[j];
            const int larger = room0[i] < room1[j] ? room1[j] : room0[i];
            const auto better = [&](const detail::Pair &than) {
                return smaller > than.smaller || (smaller == than.smaller && larger > than.larger);
            };
            if (smaller == 0) continue;
            if (better(any)) any = {i, j, smaller, larger};
            if (lane0.number[i] == lane1.number[j] && better(equal)) equal = {i, j, smaller, larger};
        }
    }
    const detail::Pair best = equal.smaller < 3 && any.smaller > equal.smaller ? any : equal;
    if (!detail::changes(lane0) || !detail::changes(lane1) || best.smaller < 2)
        return {false, 0, 0, lane0.number[0], lane1.number[0], 0, 0};
    const uint8_t a = lane0.number[best.step0], b = lane1.number[best.step1];
    return {true, static_cast<uint8_t>(best.step0),   static_cast<uint8_t>(best.step1), a,
            b,    static_cast<uint8_t>(best.smaller), detail::alignment(a, b)};
}

// S 8, answer 1: the fixed phases, if both lanes answer there with the same number.
constexpr Choice take_fixed(const Picture &picture, FixedPhases fixed) noexcept {
    const uint8_t a = picture.lane0.number[fixed.phase0], b = picture.lane1.number[fixed.phase1];
    if (!detail::answered(a) || a != b)
        return {false, 0, 0, picture.lane0.number[0], picture.lane1.number[0], 0, 0};
    const int r0 = detail::room(picture.lane0, fixed.phase0), r1 = detail::room(picture.lane1, fixed.phase1);
    return {true, fixed.phase0, fixed.phase1, a, b, static_cast<uint8_t>(r0 < r1 ? r0 : r1), 0};
}

constexpr bool differ(const Picture &x, const Picture &y) noexcept {
    for (int i = 0; i < steps; ++i) {
        const auto other = [](uint8_t a, uint8_t b) {
            return detail::answered(a) != detail::answered(b) || (detail::answered(a) && a != b);
        };
        if (other(x.lane0.number[i], y.lane0.number[i]) || other(x.lane1.number[i], y.lane1.number[i]))
            return true;
    }
    return false;
}

// What to record with. `plain` was taken without, `inverted` with the inverted
// clock that recording uses. The choice looks only at the second one, and only if
// the two differ: else the meter doesn't see the inversion, and its picture says
// nothing about the clock that takes the samples. The fixed phases go by the
// first one, the only kind of picture that is known from the device.
constexpr Choice decide(const Picture &plain, const Picture &inverted, bool by_choice) noexcept {
    if (by_choice && differ(plain, inverted)) return choose(inverted.lane0, inverted.lane1);
    return take_fixed(plain, fixed_phases);
}

} // namespace malum::mt6893_lanes

// ================================================================= recording
namespace malum::mt6893_microphone {

namespace lanes = malum::mt6893_lanes;

// ---------------------------------------------------------------- constants

// S 2.1, 0x2524: the device has only run with it.
inline constexpr bool digital_microphone_setting = true;

inline constexpr uint32_t supply_us = 240;    // S 4, VAUD18
inline constexpr uint32_t clock_us = 250;     // S 4, clocks
inline constexpr uint32_t digital_us = 250;   // S 4, digital power
inline constexpr uint32_t charge_us = 100;    // S 4, fast charging
inline constexpr uint32_t sample_us = 125;    // S 4, gate of recording
inline constexpr uint32_t rest_look_us = 125; // S 4, channel at rest
inline constexpr uint32_t rest_limit_us = 2000;
inline constexpr uint32_t meter_look_us = 10; // S 5
inline constexpr uint32_t meter_limit_us = 1000;
inline constexpr uint32_t first_move_ms = 50; // S 6, `start`
inline constexpr uint32_t standing_ticks = 3; // S 6, `tick`

enum class What : uint8_t {
    chip_write_failed,   // address, value
    chip_no_answer,      // address
    chip_reads_wrong,    // address, value
    block_reads_wrong,   // offset, value
    block_not_given,     //
    ring_refused,        // -, low half of the address
    channel_not_at_rest, // offset of the position, its value
    channel_stands,      // the same
    position_outside,    // the same
    playback_runs,       // no measurement: M6
    link_no_answer,      // 0 or 1: the picture without or with the inverted clock
    link_not_measured,   // phases 0 and 0, clock not inverted
    link_measured,       // the two phases (15:8, 7:0), the smaller room
    not_all_off,         // something counts as still on, or a write failed
    reads_not_off,       // address, value: noted after switching off
};

// For the log: S 5, S 8 answer 1.
struct Lanes {
    lanes::Picture plain;    // 0xE00 = 0x00010000
    lanes::Picture inverted; // 0xE00 = 0x80010000, as recording uses it
    uint32_t stale_plain;    // steps before which the ready bits were still 1
    uint32_t stale_inverted;
    bool differ;          // then the meter sees the inversion
    lanes::Choice choice; // what the choice says of the second picture
    lanes::Choice used;   // what `start` takes
};

// -------------------------------------------------- what may be written: S 2
namespace detail {

struct Right {
    uint16_t address;
    uint32_t mask;
};

inline constexpr Right chip_rights[] = {
    {0x0088, 0xE000}, {0x008E, 0x0003}, {0x07A8, 0x2000}, {0x1C9A, 0x0001}, {0x230C, 0x0066},
    {0x2388, 0x0001}, {0x238E, 0x0003}, {0x2396, 0x00BD}, {0x23CA, 0xFFFF}, {0x23E0, 0xFFF7},
    {0x23E2, 0xFFFF}, {0x23E4, 0xFFFF}, {0x23E8, 0xFF00}, {0x23FA, 0x000F}, {0x2508, 0x77C7},
    {0x2512, 0x007F}, {0x2524, 0xFFFF}, {0x2526, 0xFFFF}, {0x2536, 0x0001}, {0x25A2, 0x0010},
};

constexpr bool chip_permitted(uint16_t address, uint16_t mask, uint16_t value) {
    if ((value & ~mask) != 0 || mask == 0) return false;
    if (address == 0x1C9A && value != 1) // VAUD18 is never switched off
        return false;
    if (address == 0x2508) { // M5, and never another input
        if ((mask & 0x0700) != 0 && ((mask & 0x0700) != 0x0700 || (value & 0x0700) != 0x0400)) return false;
        if ((mask & 0x00C0) != 0 && ((mask & 0x00C0) != 0x00C0 || (value & 0x00C0) != 0x0040)) return false;
    }
    if (address == 0x2524 && value != 0x0004) // nothing else has ever been written
        return false;
    if (address == 0x2526 && value != 0 && value != 0x0020 && value != 0x0021) return false;
    for (const Right &right : chip_rights)
        if (right.address == address) return (mask & ~right.mask) == 0;
    return false;
}

struct Expected {
    uint16_t address, mask, value;
};
// S 2.1, last paragraph.
inline constexpr Expected recording[] = {
    {0x2388, 0x0001, 0x0001}, {0x238E, 0x0003, 0x0001}, {0x2396, 0x00BD, 0x0000}, {0x23E8, 0xFF00, 0x3900},
    {0x2508, 0x77C7, 0x5443}, {0x2512, 0x007F, 0x0021}, {0x2526, 0xFFFF, 0x0021},
};
// S 8, answer 4: these have to read "off" after switching off (M1).
inline constexpr Expected must_off[] = {
    {0x238E, 0x0001, 0x0000},
    {0x2508, 0x1007, 0x0000},
    {0x2526, 0x0001, 0x0000},
};
// These count too, but only while playback doesn't use the chip.
inline constexpr Expected alone_off[] = {
    {0x230C, 0x0006, 0x0006},
    {0x2396, 0x00BD, 0x00BD},
};
// A difference here is noted and never counts.
inline constexpr Expected remarks[] = {
    {0x0088, 0xE000, 0x0000}, {0x008E, 0x0003, 0x0000}, {0x00DE, 0x0E00, 0x0000}, {0x00E4, 0x003F, 0x0000},
    {0x238E, 0x0002, 0x0000}, {0x2396, 0x0038, 0x0038}, {0x23E0, 0x0003, 0x0002}, {0x23E4, 0xFFFF, 0x0000},
    {0x23E8, 0xFF00, 0x3000}, {0x2508, 0x67C0, 0x4440}, {0x2512, 0x0061, 0x0000}, {0x2526, 0xFFFE, 0x0000},
};
inline constexpr Expected alone_remarks[] = {
    {0x07A8, 0x2000, 0x0000},
    {0x2388, 0x0001, 0x0000},
    {0x2536, 0x0001, 0x0000},
    {0x25A2, 0x0010, 0x0010},
};

} // namespace detail

// M4: only `make` gives one, and only for a ring that the channel may have.
class Ring {
  public:
    constexpr Ring() = default;
    static constexpr bool make(uint64_t address, uint64_t bytes, Ring &out) {
        constexpr uint64_t limit = uint64_t{1} << 34;
        if (address == 0 || bytes == 0 || address % 16 != 0 || bytes % 16 != 0) return false;
        if (address >= limit || bytes > limit - address) return false;
        const uint64_t last = address + bytes - 1;
        if ((address >> 32) != (last >> 32)) return false;
        out.first_ = address;
        out.last_ = last;
        return true;
    }
    constexpr uint32_t high() const { return static_cast<uint32_t>(first_ >> 32); }
    constexpr uint32_t first() const { return static_cast<uint32_t>(first_); }
    constexpr uint32_t last() const { return static_cast<uint32_t>(last_); }

  private:
    uint64_t first_ = 0, last_ = 0;
};

// ---------------------------------------------------------------- the class

// Machine offers what S 6 lists: change, read, block_read, block_write,
// meter_read, meter_write, borrow_block, return_block, gate, interface_on, lanes,
// playback_pins, playback_uses_chip, recording_uses_chip, wait_us, note.
// `lanes` opens the main processor's end; `playback_pins` opens both ends, also
// the power chip's.
//
// S 8, answer 3: the caller holds one lock around each whole operation of this
// object and of all others that use the same registers, because several of them
// (0x010 above all) are read, changed and written back. No lock is taken here.
template <class Machine> class Microphone {
  public:
    constexpr explicit Microphone(Machine &machine) : machine_(machine) {}
    Microphone(const Microphone &) = delete;
    Microphone &operator=(const Microphone &) = delete;

    // Phases for recording: the fixed ones (default) or the choice of S 5. Counts
    // from the next `prepare` on.
    void phases_by_choice(bool on) { by_choice_ = on; }

    bool prepare() {
        if (halted_) return false;
        stop();
        prepared_ = false;
        result_ = {};
        for (int i = 0; i < lanes::steps; ++i) {
            result_.plain.lane0.number[i] = result_.plain.lane1.number[i] = lanes::no_answer;
            result_.inverted.lane0.number[i] = result_.inverted.lane1.number[i] = lanes::no_answer;
        }
        settle_phases();
        if (!borrow()) return false;
        machine_.recording_uses_chip(true);
        // Whatever was going on before. The ring of somebody else first.
        bool good = channel_off();
        good &= block_answers();
        receiver_off();
        meter_control(4);
        good &= chip_off();
        if (good) {
            if (machine_.playback_uses_chip()) {
                machine_.note(What::playback_runs, 0, 0); // M6
            } else {
                measure();
                good = after_measuring();
            }
        }
        give_back();
        dirty_ = !good;
        prepared_ = good;
        return good;
    }

    bool start(uint64_t ring, uint64_t bytes) {
        if (!prepared_ || running_ || halted_) return false;
        if (!Ring::make(ring, bytes, ring_)) {
            machine_.note(What::ring_refused, 0, static_cast<uint32_t>(ring));
            return false;
        }
        if (!borrow()) return false;
        machine_.recording_uses_chip(true);
        // What a former failure has left on goes off first.
        if ((!dirty_ || chip_off()) && way_up()) {
            running_ = true;
            standing_ = 0;
            return true;
        }
        all_off();
        return false;
    }

    bool position(uint32_t &offset) {
        uint32_t low = 0;
        if (!running_ || !where(low)) return false;
        offset = low - ring_.first();
        return true;
    }

    bool tick() {
        if (!running_) return false;
        uint32_t low = 0;
        if (!where(low)) {
            machine_.note(What::position_outside, 0x384, low);
            all_off(); // at once: it may be writing there
            return false;
        }
        if (moved(low)) {
            standing_ = 0;
            return true;
        }
        if (++standing_ < standing_ticks) return true;
        machine_.note(What::channel_stands, 0x384, low);
        all_off();
        return false;
    }

    void stop() {
        if (halted_) return;
        // M1: if something did not go off the last time, try again.
        if (!borrowed_) {
            if (!dirty_ || !borrow()) return;
            machine_.recording_uses_chip(true);
        }
        all_off();
    }

    // Nothing here needs the power chip.
    void halt() {
        halted_ = true;
        running_ = false;
        if (borrowed_) channel_off();
    }

    const Lanes &lanes_result() const { return result_; }

  private:
    static constexpr uint32_t channel_bit = 0x80000000;
    static constexpr uint32_t filter_word = 0x00060400;
    static constexpr uint32_t format_mask = 0x0F000913;
    static constexpr uint32_t format_word = 0x0A000002;
    static constexpr uint32_t protocol = 0x00010000;
    static constexpr uint32_t inverted = 0x80000000;
    static constexpr uint32_t align_mask = 0x0000F100;

    // ---- power chip

    template <uint16_t address, uint16_t mask, uint16_t value> bool put() {
        static_assert(detail::chip_permitted(address, mask, value));
        return write(address, mask, value);
    }
    bool write(uint16_t address, uint16_t mask, uint16_t value) {
        if (machine_.change(address, mask, value)) return true;
        machine_.note(What::chip_write_failed, address, value);
        return false;
    }
    // Toward off: a second try, and never a reason to stop.
    template <uint16_t address, uint16_t mask, uint16_t value> void drop() {
        static_assert(detail::chip_permitted(address, mask, value));
        drop_any(address, mask, value);
    }
    void drop_any(uint16_t address, uint16_t mask, uint16_t value) {
        if (!machine_.change(address, mask, value) && !write(address, mask, value)) taken_ = false;
    }
    bool reads_as(const detail::Expected &row, bool tell) {
        uint16_t now = 0;
        if (!machine_.read(row.address, now)) {
            machine_.note(What::chip_no_answer, row.address, 0);
            return false;
        }
        if ((now & row.mask) == row.value) return true;
        if (tell) machine_.note(What::chip_reads_wrong, row.address, now);
        return false;
    }
    // After switching off. `tell`: into the log.
    template <size_t count> bool are_off(const detail::Expected (&rows)[count], bool tell) {
        bool good = true;
        for (const detail::Expected &row : rows) {
            uint16_t now = 0;
            const bool answered = machine_.read(row.address, now);
            if (answered && (now & row.mask) == row.value) continue;
            good = false;
            if (tell) machine_.note(answered ? What::reads_not_off : What::chip_no_answer, row.address, now);
        }
        return good;
    }
    template <size_t count> bool all(const detail::Expected (&rows)[count]) {
        for (const detail::Expected &row : rows)
            if (!reads_as(row, true)) return false;
        return true;
    }

    // Pins into the audio function (1 in each field of 3 bits). Wrong bits go
    // first, so that a pin passes through "plain".
    bool audio_pins(uint16_t look, uint16_t set, uint16_t clear, uint16_t fields, uint16_t wanted) {
        uint16_t now = 0;
        if (!machine_.read(look, now)) {
            machine_.note(What::chip_no_answer, look, 0);
            return false;
        }
        const uint16_t wrong = now & fields & static_cast<uint16_t>(~wanted);
        const uint16_t missing = static_cast<uint16_t>(~now & wanted);
        return (wrong == 0 || write(clear, 0xFFFF, wrong)) && (missing == 0 || write(set, 0xFFFF, missing));
    }

    // Supplies and clocks, shared with playback. `measuring` also lets playback's
    // two clocks run (S 2.1, 0x230C).
    bool supplies_on(bool measuring) {
        if (!put<0x1C9A, 0x0001, 0x0001>()) return false;
        machine_.wait_us(supply_us);
        if (!reads_as({0x1C9E, 0x0001, 0x0001}, true)) return false;
        // Crystal and bias before the 26 MHz input, that before the clocks.
        if (!(put<0x07A8, 0x2000, 0x2000>() && put<0x25A2, 0x0010, 0x0000>() &&
              put<0x2536, 0x0001, 0x0001>()))
            return false;
        if (!(measuring ? put<0x230C, 0x0066, 0x0000>() : put<0x230C, 0x0006, 0x0000>())) return false;
        machine_.wait_us(clock_us);
        return true;
    }
    // Only for recording: the measurement works without it (S 8, answer 2).
    bool digital_on() {
        if (!(put<0x2396, 0x00BD, 0x0000>() && put<0x2388, 0x0001, 0x0001>())) return false;
        machine_.wait_us(digital_us);
        return true;
    }
    bool link_pins_on() {
        return audio_pins(0x00DE, 0x00E0, 0x00E2, 0x0E00, 0x0200) &&
               audio_pins(0x00E4, 0x00E6, 0x00E8, 0x003F, 0x0009);
    }

    // Format and response before the FIFO.
    bool sender_on() {
        return put<0x23CA, 0xFFFF, 0x0210>() && put<0x23FA, 0x000F, 0x0000>() &&
               put<0x23E8, 0xFF00, 0x3800>() && put<0x23E8, 0xFF00, 0x3900>();
    }

    bool microphone_on() {
        // The clock of the coupling: settings while it is off and without power.
        if (!(put<0x23E2, 0xFFFF, 0x0100>() && put<0x23E0, 0x0003, 0x0002>() &&
              put<0x23E0, 0xFFF7, 0x2062>() && put<0x23E0, 0x0002, 0x0000>() &&
              put<0x23E0, 0x0001, 0x0001>()))
            return false;
        // The converter's clock: divider and source, reset, generator.
        if (!(put<0x2512, 0x007F, 0x0000>() && put<0x2512, 0x0001, 0x0001>() &&
              put<0x2512, 0x0060, 0x0020>()))
            return false;
        if constexpr (digital_microphone_setting) {
            if (!put<0x2524, 0xFFFF, 0x0004>()) return false;
        }
        // Input, gain and fast charging while all is off; voltage before "on".
        if (!(put<0x2508, 0x1007, 0x0000>() && put<0x2508, 0x77C7, 0x4444>() &&
              put<0x2526, 0xFFFF, 0x0020>() && put<0x2526, 0xFFFF, 0x0021>()))
            return false;
        // Coupling, preamplifier, converter: free among each other.
        if (!(put<0x2508, 0x0002, 0x0002>() && put<0x2508, 0x0001, 0x0001>() &&
              put<0x2508, 0x1000, 0x1000>()))
            return false;
        machine_.wait_us(charge_us);
        return put<0x2508, 0x0004, 0x0000>();
    }

    // Everything of the recording off, from any state. The shared parts stay if
    // playback uses them. What reads otherwise gets a second round of writes; after
    // that S 8, answer 4 says what counts.
    bool chip_off() {
        for (int round = 0;; ++round) {
            const bool last = round != 0;
            taken_ = true;
            write_off();
            const bool alone = !machine_.playback_uses_chip();
            bool counts = are_off(detail::must_off, last);
            bool rest = are_off(detail::remarks, last);
            if (alone) {
                counts &= are_off(detail::alone_off, last);
                rest &= are_off(detail::alone_remarks, last);
            }
            if ((taken_ && counts && rest) || last) return taken_ && counts;
        }
    }
    void write_off() {
        // M1 first: converter, preamplifier, coupling, then the supply.
        drop<0x2508, 0x1007, 0x0000>();
        drop<0x2526, 0xFFFF, 0x0020>();
        drop<0x2526, 0xFFFF, 0x0000>();
        drop<0x2508, 0x77C0, 0x4440>(); // only 24 dB and only our input, also at rest
        // 0x2524 stays as it is: nobody knows what another value would do.
        // Generators, then the power or reset behind them.
        drop<0x23E0, 0x0001, 0x0000>();
        drop<0x23E0, 0x0002, 0x0002>();
        drop<0x2512, 0x0060, 0x0000>();
        drop<0x2512, 0x0001, 0x0000>();
        // Sender: pattern bits and phases, FIFO, the rest of it; filter.
        drop<0x23E4, 0xFFFF, 0x0000>();
        drop<0x23E8, 0x0100, 0x0000>();
        drop<0x23E8, 0xFF00, 0x3000>();
        drop<0x238E, 0x0003, 0x0000>();
        machine_.wait_us(digital_us);
        drop<0x2396, 0x0038, 0x0038>();
        if (!machine_.playback_uses_chip()) {
            drop<0x2396, 0x0085, 0x0085>();
            drop<0x2388, 0x0001, 0x0000>();
            machine_.wait_us(digital_us);
            // The users of a clock before the clock, the crystal last.
            drop<0x230C, 0x0006, 0x0006>();
            drop<0x2536, 0x0001, 0x0000>();
            drop<0x25A2, 0x0010, 0x0010>();
            drop<0x07A8, 0x2000, 0x0000>();
        }
        // S 4, last row: plain inputs whenever nothing is recorded.
        drop<0x0088, 0xE000, 0x0000>();
        drop<0x008E, 0x0003, 0x0000>();
        drop_any(0x00E2, 0xFFFF, 0x0E00);
        drop_any(0x00E8, 0xFFFF, 0x003F);
    }

    // ---- audio block. Everything here runs only while it is borrowed.

    bool borrow() {
        if (!machine_.borrow_block()) {
            machine_.note(What::block_not_given, 0, 0);
            return false;
        }
        borrowed_ = true;
        return true;
    }
    void give_back() {
        machine_.lanes(false);
        borrowed_ = false;
        machine_.return_block();
        machine_.recording_uses_chip(false);
    }
    void block_change(uint32_t offset, uint32_t mask, uint32_t value) {
        machine_.block_write(offset, (machine_.block_read(offset) & ~mask) | value);
    }

    // Written and read back: does it answer at all?
    bool block_answers() {
        block_change(0x374, format_mask, format_word);
        const uint32_t now = machine_.block_read(0x374);
        if (now != 0xFFFFFFFF && (now & format_mask) == format_word) return true;
        machine_.note(What::block_reads_wrong, 0x374, now);
        return false;
    }

    // M4: off, and two equal looks at the position. False: it still reads "on".
    bool channel_off() {
        block_change(0x010, channel_bit, 0);
        const bool off = (machine_.block_read(0x010) & channel_bit) == 0;
        if (!off) machine_.note(What::block_reads_wrong, 0x010, 0);
        uint32_t before = machine_.block_read(0x384);
        for (uint32_t waited = 0; waited < rest_limit_us; waited += rest_look_us) {
            machine_.wait_us(rest_look_us);
            const uint32_t now = machine_.block_read(0x384);
            if (now == before) return off;
            before = now;
        }
        machine_.note(What::channel_not_at_rest, 0x384, before);
        return off;
    }

    // The channel goes on nowhere else, and only after the ring has been read
    // back from the block (M4).
    bool channel_on() {
        const struct {
            uint32_t offset, mask, value;
        } rows[] = {{0x374, format_mask, format_word},
                    {0x378, 3, ring_.high()},
                    {0x37C, 0xFFFFFFFF, ring_.first()},
                    {0x388, 3, ring_.high()},
                    {0x38C, 0xFFFFFFFF, ring_.last()}};
        for (const auto &row : rows) {
            const uint32_t now = machine_.block_read(row.offset);
            if ((now & row.mask) != row.value) {
                machine_.note(What::block_reads_wrong, row.offset, now);
                return false;
            }
        }
        block_change(0x010, channel_bit, channel_bit);
        return true;
    }

    // Samples end, one sample's time later the FIFO and the gate.
    void receiver_off() {
        machine_.block_write(0x114, filter_word);
        machine_.wait_us(sample_us);
        block_change(0xE40, 0x00FF, 0x0038);
        machine_.gate(false);
    }

    // The power chip's clock has to arrive already.
    void receiver_on(uint32_t receiver, uint32_t alignment) {
        // FIFO off while anything in front of it changes, then the FIFO last.
        block_change(0xE40, 0x00FF, 0x0038);
        machine_.block_write(0xE00, receiver);
        block_change(0xE28, align_mask, alignment);
        block_change(0xE40, 0x00FF, 0x0039);
    }

    void block_settings() {
        // Free, by address.
        block_change(0x120, 1, 0);
        machine_.block_write(0x290, 0x00000000);
        machine_.block_write(0x294, 0x00003FB8);
        machine_.block_write(0x298, 0x3FB80000);
        machine_.block_write(0x29C, 0x3FB80000);
        machine_.block_write(0x2A0, 0x0000C048);
        block_change(0x374, format_mask, format_word);
        block_change(0x378, 3, ring_.high());
        machine_.block_write(0x37C, ring_.first());
        block_change(0x388, 3, ring_.high());
        machine_.block_write(0x38C, ring_.last());
        machine_.block_write(0x470, 0x00000008);
        machine_.block_write(0x474, 0x00000008);
        block_change(0xE20, 1, 0);
        machine_.block_write(0x114, filter_word);
    }

    // ---- the ways

    bool way_up() {
        // The channel may only get a ring while it is off.
        if (!channel_off()) return false;
        machine_.gate(true);
        block_settings();
        if (!(supplies_on(false) && digital_on() && link_pins_on() && put<0x23E4, 0xFFFF, 0x0000>()))
            return false;
        // Phases without pattern bits, whatever the choice says.
        const lanes::Choice &c = result_.used;
        const uint16_t phases = static_cast<uint16_t>((c.phase1 & 0x7F) << 8 | (c.phase0 & 0x7F));
        if (phases != 0 && !write(0x23E4, 0xFFFF, phases)) return false;
        if (!(sender_on() && microphone_on() && put<0x238E, 0x0003, 0x0001>())) return false;
        machine_.lanes(true);
        receiver_on(c.measured ? protocol | inverted : protocol, c.alignment);
        machine_.interface_on();
        machine_.block_write(0x114, filter_word | 1);
        if (!channel_on() || !all(detail::recording)) return false;
        // S R1: the register may still hold something old, and the jump from there to
        // the ring is no movement. So what stands there right after switching on
        // doesn't count; then two different positions inside of the ring.
        const uint32_t begin = machine_.block_read(0x384);
        bool arrived = false;
        uint32_t first = 0;
        for (uint32_t ms = 0; ms < first_move_ms; ++ms) {
            machine_.wait_us(1000);
            uint32_t low = 0;
            if (!where(low)) continue;
            if (!arrived) {
                arrived = low != begin;
                first = low;
            } else if (low != first) {
                seen_ = low;
                return true;
            }
        }
        machine_.note(What::channel_stands, 0x384, begin);
        return false;
    }

    // From running, or from any place in between, to off (M1, M4).
    void all_off() {
        running_ = false;
        const bool still = channel_off();
        receiver_off();
        dirty_ = !chip_off() || !still;
        if (dirty_) machine_.note(What::not_all_off, 0, 0);
        give_back();
    }
    // Low half of the position; false if it is not inside of the ring.
    bool where(uint32_t &low) {
        const uint32_t high = machine_.block_read(0x380) & 3;
        low = machine_.block_read(0x384);
        return high == ring_.high() && low >= ring_.first() && low <= ring_.last();
    }

    // A ring that takes just one tick to fill shows the same place each time.
    // A second look a little later tells that from standing.
    bool moved(uint32_t low) {
        if (low == seen_) {
            machine_.wait_us(rest_look_us);
            low = machine_.block_read(0x384);
        }
        const bool different = low != seen_;
        seen_ = low;
        return different;
    }

    // ---- measuring the link: S 5

    // The upper half belongs to others.
    void meter_control(uint32_t value) {
        machine_.meter_write(0x32C, (machine_.meter_read(0x32C) & 0xFFFF0000) | value);
    }

    void measure() {
        uint16_t clocks = 0;
        if (!machine_.read(0x230C, clocks)) return;
        put_clocks_back_ = clocks & 0x0060;
        machine_.lanes(true);
        machine_.playback_pins(true);
        // S 8, answer 2: no digital power, no filter, and nothing of the microphone.
        if (supplies_on(true) && link_pins_on() && sender_on()) {
            result_.stale_plain = take_picture(result_.plain, protocol);
            result_.stale_inverted = take_picture(result_.inverted, protocol | inverted);
        }
        meter_control(4);
        drop<0x23E4, 0xFFFF, 0x0000>();
        block_change(0xE40, 0x00FF, 0x0038);
        machine_.block_write(0xE00, protocol);
        machine_.playback_pins(false);
        settle_phases();
        const lanes::Choice &c = result_.used;
        if (c.measured)
            machine_.note(What::link_measured, static_cast<uint32_t>(c.phase0 << 8 | c.phase1), c.room);
        else
            machine_.note(What::link_not_measured, 0, 0);
    }
    void settle_phases() {
        const lanes::Picture &plain = result_.plain, &other = result_.inverted;
        result_.differ = lanes::differ(plain, other);
        result_.choice = lanes::choose(other.lane0, other.lane1);
        result_.used = lanes::decide(plain, other, by_choice_);
    }

    // All steps with one setting of the receiver. Returns the stale ones.
    uint32_t take_picture(lanes::Picture &picture, uint32_t receiver) {
        receiver_on(receiver, 0);
        uint32_t stale = 0, answers = 0;
        for (uint8_t step = 0; step < lanes::steps; ++step) {
            stale += measure_step(step, picture);
            answers += picture.lane0.number[step] != lanes::no_answer &&
                       picture.lane1.number[step] != lanes::no_answer;
        }
        if (answers == 0) machine_.note(What::link_no_answer, receiver >> 31, 0);
        return stale;
    }

    // True if the ready bits were still 1 right before it began.
    bool measure_step(uint8_t step, lanes::Picture &picture) {
        constexpr uint32_t ready0 = 1u << 28, ready1 = 1u << 29;
        const uint16_t word = static_cast<uint16_t>(step << 8 | step | 0x8080);
        meter_control(4);
        if (!machine_.change(0x23E4, 0xFFFF, word) && !write(0x23E4, 0xFFFF, word))
            return false; // no answer for this step
        const bool stale = (machine_.meter_read(0x330) & (ready0 | ready1)) != 0;
        meter_control(5);
        uint32_t now = 0;
        for (uint32_t waited = 0; waited < meter_limit_us; waited += meter_look_us) {
            machine_.wait_us(meter_look_us);
            now = machine_.meter_read(0x330);
            if ((now & ready0) != 0 && (now & ready1) != 0) break;
        }
        if ((now & ready0) != 0) picture.lane0.number[step] = now & 0xF;
        if ((now & ready1) != 0) picture.lane1.number[step] = now >> 4 & 0xF;
        meter_control(4);
        return stale;
    }

    // Off again; playback's two clocks as they were found, which needs the
    // digital power to be off.
    bool after_measuring() {
        bool good = chip_off();
        taken_ = true;
        if ((put_clocks_back_ & 0x0020) != 0) drop<0x230C, 0x0020, 0x0020>();
        if ((put_clocks_back_ & 0x0040) != 0) drop<0x230C, 0x0040, 0x0040>();
        put_clocks_back_ = 0;
        good &= taken_;
        return good;
    }

    Machine &machine_;
    Lanes result_ = {};
    Ring ring_ = {};
    uint32_t seen_ = 0;
    uint32_t standing_ = 0;
    uint16_t put_clocks_back_ = 0;
    bool prepared_ = false;
    bool running_ = false;
    bool borrowed_ = false;
    bool halted_ = false;
    bool dirty_ = false;     // something may still be on
    bool taken_ = true;      // all writes toward off since it was set
    bool by_choice_ = false; // S R2
};

} // namespace malum::mt6893_microphone
