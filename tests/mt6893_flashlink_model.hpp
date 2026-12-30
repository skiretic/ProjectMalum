// SPDX-License-Identifier: MIT
//
// A model of the machine around mt6893_flashlink.hpp, made from the fact
// sheet's sections 1 to 4, without our other models. It is strict: whatever the sheet does not list, or lists as
// forbidden, is recorded as a breach. Time is simulated.

#pragma once

#include "mt6893_flashlink.hpp"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace model {

using malum::mt6893_flashlink::Area;

inline constexpr uint64_t kNever = ~0ull;

// PHY bits that the sheet names, per register.
struct PhyReg {
    uint32_t offset, forces, values;
};
inline constexpr PhyReg kPhy[4] = {
    {0x008C, 1u << 8 | 1u << 10, 1u << 9 | 1u << 11},
    {0xA09C, 1u << 18, 0},
    {0xA0AC, 1u << 0, 1u << 1},
    {0xB044, 1u << 17 | 1u << 19, 1u << 18 | 1u << 20},
};

enum class PhyReset { keeps, clears, scrambles };

// What an operation is called in the fault cases.
enum class Op { firmware, own_get, device_get, own_set, link, lists, reply, ask, still, count };

struct Setup {
    // Start state.
    bool controller_on = false;
    bool device_in_reset = true;
    uint32_t phy[4] = {0x500, 1u << 18, 1u << 0, 1u << 17 | 1u << 19 | 1u << 20};
    bool clock_on = false;
    uint32_t old_events = 1u << 2 | 1u << 4 | 1u << 10;
    // PHY and controller.
    PhyReset phy_reset = PhyReset::keeps;
    uint32_t scramble = 0;
    bool values_read_back = true; // while not forced
    bool gating_reads_back = true;
    bool reset_stops_clock = false;
    int stuck_force = -1; // register index
    uint32_t stuck_bit = 0;
    uint64_t off_us = 50, on_us = 1500, ready_us = 300, clock_us = 700, seen_us = 200;
    uint64_t start_us = 400'000, change_us = 2'000;
    bool event_missing = false; // change of power mode never ends
    // Ends.
    uint32_t own_gear = 4, device_gear = 4, lanes_out = 2, lanes_in = 2, version = 5;
    bool old_end_lacks_training = true;
    bool refuses_training_none = false;
    uint32_t agrees_up_to = 4;       // a higher sending gear: change fails
    uint32_t works_up_to = 4;        // a higher one: agreed on, no answers
    unsigned link_failures = 0;      // the first so many starts fail
    int firmware_refuses_level = -1; // device's reset line, 0 or 1
    // Injected faults: the n-th call of `op` (from 1) fails. Op::count = any op.
    Op fail_op = Op::count;
    unsigned fail_at = 0, fail_too = 0;
    bool fail_forever = false;
    bool fail_with_effect = false;
    // The n-th register read gives `bad_word` (breaches are then not ours).
    unsigned bad_read_at = 0;
    uint32_t bad_word = 0;
    // The thread is away for `away_us` at the n-th call of anything.
    unsigned away_at = 0;
    uint64_t away_us = 1'000'000;
    bool clock_stands_still = false; // now_us() only
};

class Model {
  public:
    explicit Model(const Setup &setup) : s(setup) {
        enabled = s.controller_on ? State::on : State::off;
        for (int i = 0; i < 4; ++i)
            phy_[i] = s.phy[i];
        level_ = s.device_in_reset ? 0 : 1;
        clock_reg_ = kClockOther | (s.clock_on ? 1u : 0u);
        clock_runs_at_ = s.clock_on ? 0 : kNever;
        events_ = s.old_events;
        link_up_ = s.controller_on;
        if (s.controller_on) interrupts_ = 0;
        for (unsigned i = 0; i < 64; ++i)
            blocks[i] = i * 2654435761u;
        original_ = blocks;
    }

    // --- What a test looks at -----------------------------------------------------
    Setup s;
    std::string breach;  // the first one
    unsigned resets = 0; // of the device
    unsigned enables = 0, link_starts = 0, changes = 0, speed_writes = 0;
    unsigned calls = 0, ops = 0, fired = 0;
    unsigned told_off_after = 0, told_on_before = 0, clock_calls = 0;
    std::map<uint32_t, unsigned> blocks;
    std::vector<std::string> lines;
    std::map<uint32_t, uint32_t> attributes;
    uint64_t now = 1000;

    bool is_off() {
        settle();
        return enabled == State::off;
    }
    bool blocks_unchanged() const { return blocks == original_; }
    bool ready_for_use() {
        settle();
        return enabled == State::on && link_up_ && lists_open_ && device_started_ && saw_started_ &&
               errors_read_ && interrupts_ == 0 && device_answers() && !changing();
    }
    void check(bool ok, const char *text) {
        if (!ok && breach.empty() && s.bad_read_at == 0) breach = text;
    }

    // --- The interface ----------------------------------------------------------------
    // Registers and firmware take no time here: only waits that the code asks
    // for may count as waits.
    uint32_t read(Area area, uint32_t offset) {
        step(0);
        uint32_t value = real_read(area, offset);
        if (++reads_ == s.bad_read_at) {
            ++fired;
            value = s.bad_word;
        }
        return value;
    }

    void write(Area area, uint32_t offset, uint32_t value) {
        step(0);
        switch (area) {
        case Area::controller:
            write_controller(offset, value);
            break;
        case Area::resets:
            write_reset(offset, value);
            break;
        case Area::phy:
            write_phy(offset, value);
            break;
        }
    }

    uint64_t firmware(uint32_t operation, uint64_t a, uint64_t b) {
        step(0);
        const bool fail = faulty(Op::firmware);
        if (operation == 2) {
            check(b == 0 && a <= 1, "firmware: unknown argument of 0x02");
            const bool refused = static_cast<int>(a) == s.firmware_refuses_level;
            if (a == 0) {
                ++resets;
                check(enabled == State::off, "device reset while the controller is enabled");
                check(interrupts_ == 0, "device reset with interrupts on");
                check(!lines.empty() && now - said_at_ >= 50'000, "device reset without a line and a pause");
                // Old requests of an enabled controller: the damage section 1 is about.
                if (enabled != State::off) blocks[0] ^= 1;
            }
            if (refused || (fail && !s.fail_with_effect)) {
                reset_ok_ = false;
                return kRefused;
            }
            if (a == 0) {
                level_ = 0;
                low_since_ = now;
                low_ok_ = true;
                reset_ok_ = false;
                device_started_ = false;
                asked_ = false;
                saw_started_ = false;
            } else {
                check(level_ == 0, "device's reset line raised without having been low");
                reset_ok_ = low_ok_ && now - low_since_ >= 10;
                check(now - low_since_ >= 10, "device's reset too short");
                level_ = 1;
                low_ok_ = false;
                high_since_ = now;
            }
            if (fail) {
                reset_ok_ = false;
                return kRefused;
            }
            return 0;
        }
        if (operation == 8) {
            check(a <= 1 && b <= 1, "firmware: unknown argument of 0x08");
            ++clock_calls;
            if (a == 1 && b == 0) {
                ++told_on_before;
                check((clock_reg_ & 1) == 0 || now < clock_runs_at_, "clock call though the clock runs");
            }
            if (a == 1 && b == 1) check(clock_runs(), "firmware told 'on, after' without a clock");
            if (a == 0 && b == 1) {
                ++told_off_after;
                check((clock_reg_ & 1) == 0, "told off, but clock wanted");
            }
            told_ = static_cast<int>(a * 2 + b);
            return fail ? kRefused : 0;
        }
        check(false, "firmware: unknown operation");
        return kRefused;
    }

    bool own_attribute(uint32_t number, uint32_t &value) {
        step(10);
        const bool fail = faulty(Op::own_get);
        link_command_possible();
        static constexpr uint32_t known[] = {0x155E, 0x1560, 0x1561, 0x1568, 0x1569, 0x156A, 0x1571,
                                             0x1580, 0x1581, 0x1583, 0x1584, 0x1587, 0x15A9, 0x15B0,
                                             0x15B1, 0x15B2, 0x15B3, 0x15B4, 0x15B5, 0x15D4, 0xD041,
                                             0xD042, 0xD043, 0xD0A6, 0xD0A8};
        bool found = false;
        for (uint32_t k : known)
            found |= k == number;
        check(found, "read of an unknown attribute");
        if (fail) {
            value = 0xDEAD;
            return false;
        }
        value = attributes[number];
        return true;
    }

    bool device_attribute(uint32_t number, uint32_t &value) {
        step(10);
        const bool fail = faulty(Op::device_get);
        link_command_possible();
        check(link_up_, "device's attribute read without a link");
        check(number == 0x1587, "device's side: only 0x1587");
        if (fail) {
            value = 0xDEAD;
            return false;
        }
        value = s.device_gear;
        return true;
    }

    bool set_own_attribute(uint32_t number, uint32_t value) {
        step(10);
        const bool fail = faulty(Op::own_set);
        link_command_possible();
        check(allowed(number, value), "attribute or value not allowed");
        const bool of_the_start = number == 0x155E || number == 0xD0A8 || number == 0xD0A6;
        if (!of_the_start) ++speed_writes;
        if (number == 0xD0A6) check((value | 0x40) == (kSavingOther | 0x40), "0xD0A6: other bits changed");
        if (number == 0x15D4) {
            training_asked_ = value; // counts as asked even if it is refused
            const bool old = (s.version & 0xF) < 5;
            if (old) check(value == 3, "full training asked of an old end");
            if ((old && s.old_end_lacks_training) || (value == 3 && s.refuses_training_none)) return false;
        }
        if (fail && !s.fail_with_effect) return false;
        attributes[number] = value;
        was_set_[number] = true;
        if (number == 0x1571) change_speed();
        return !fail;
    }

    bool start_link() {
        step(500);
        const bool fail = faulty(Op::link);
        link_command_possible();
        ++link_starts;
        check(attributes[0x155E] == 0, "link started with line control wanted");
        check(attributes[0xD0A8] == 0, "link started with the protocol part in low power");
        check((attributes[0xD0A6] & 0x40) == 0, "link started with deep stall");
        check(!link_up_, "link started twice");
        if (link_starts <= s.link_failures || (fail && !s.fail_with_effect)) return false;
        link_up_ = !fail;
        seen_at_ = now + s.seen_us;
        errors_ = 0x80000001;
        errors_read_ = false;
        return !fail;
    }

    bool open_lists() {
        step(300);
        const bool fail = faulty(Op::lists);
        check(link_up_ && now >= seen_at_, "request without a device on the link");
        check(errors_read_, "errors not read once after the link's start");
        check(!lists_open_, "lists opened twice");
        if (fail && !s.fail_with_effect) return false;
        lists_open_ = true;
        return !fail && device_answers();
    }

    bool device_replies() {
        step(100);
        const bool fail = faulty(Op::reply);
        request_possible();
        return !fail && device_answers();
    }

    bool ask_device_to_start() {
        step(100);
        const bool fail = faulty(Op::ask);
        request_possible();
        if (fail && !s.fail_with_effect) return false;
        asked_ = true;
        started_at_ = s.start_us == kNever ? kNever : now + s.start_us;
        return !fail && device_answers();
    }

    bool device_still_starting(bool &yes) {
        step(100);
        const bool fail = faulty(Op::still);
        request_possible();
        check(asked_, "start flag read before it was set");
        // A wrong "no" next to "no valid answer": must not be believed.
        if (fail || !device_answers()) {
            yes = false;
            return false;
        }
        yes = now < started_at_;
        if (!yes) device_started_ = saw_started_ = true;
        return true;
    }

    uint64_t now_us() {
        step(0);
        return s.clock_stands_still ? 5 : now;
    }
    void spin_us(uint32_t n) {
        step(n);
        check(n <= 1000, "spins for long");
    }
    void sleep_ms(uint32_t n) { step(uint64_t{n} * 1000); }
    void say(const char *text, uint64_t a, uint64_t b) {
        step(1);
        said_at_ = now;
        lines.push_back(std::string(text) + " | " + std::to_string(a) + " " + std::to_string(b));
    }

  private:
    enum class State { off, starting, on, stopping };
    static constexpr uint64_t kRefused = static_cast<uint64_t>(-2);
    static constexpr uint32_t kGatingOther = 0x00530009, kClockOther = 0x7700, kSavingOther = 0x219;

    static bool allowed(uint32_t number, uint32_t value) {
        switch (number) {
        case 0x155E:
        case 0xD0A8:
            return value == 0;
        case 0x1560:
        case 0x1580:
            return value == 1 || value == 2;
        case 0x1568:
        case 0x1583:
            return value >= 1 && value <= 4;
        case 0x1569:
        case 0x1584:
            return value == 1;
        case 0x156A:
            return value == 2;
        case 0x1571:
            return value == 0x11;
        case 0x15B0:
        case 0x15B3:
        case 0xD041:
            return value == 8191;
        case 0x15B1:
        case 0x15B4:
        case 0xD042:
            return value == 65535;
        case 0x15B2:
        case 0x15B5:
        case 0xD043:
            return value == 32767;
        case 0x15D4:
            return value == 1 || value == 3;
        case 0xD0A6:
            return true;
        default:
            return false;
        }
    }

    void step(uint64_t us) {
        if (++calls > 3'000'000) {
            std::printf("FAILED: endless loop (%s)\n", breach.c_str());
            std::fflush(stdout);
            std::_Exit(1);
        }
        now += us;
        if (calls == s.away_at) {
            ++fired;
            now += s.away_us;
        }
        settle();
    }

    void settle() {
        if (enabled == State::starting && now >= on_at_) enabled = State::on;
        if (enabled == State::stopping && now >= off_at_) {
            enabled = State::off;
            link_up_ = lists_open_ = false;
        }
        if (change_ends_at_ != kNever && now >= change_ends_at_) {
            change_ends_at_ = kNever;
            events_ |= 1u << 4;
            outcome_ = change_good_ ? 1 : 4;
        }
    }

    bool faulty(Op op) {
        ++ops;
        const unsigned n = s.fail_op == Op::count ? ops : ++per_op_[static_cast<int>(op)];
        if (s.fail_op != Op::count && s.fail_op != op) return false;
        if (s.fail_at == 0) return false;
        if (n == s.fail_at || (s.fail_forever && n > s.fail_at)) {
            ++fired;
            return true;
        }
        if (n == s.fail_too) {
            fired += 1000;
            return true;
        }
        return false;
    }

    bool clock_runs() const { return (clock_reg_ & 1) != 0 && now >= clock_runs_at_; }
    bool changing() const { return change_ends_at_ != kNever; }
    bool device_answers() const { return level_ == 1 && link_up_ && (changes_ok_ || !fast_); }

    void link_command_possible() {
        check(enabled == State::on && now >= ready_at_, "link command without a ready controller");
        check(enable_looked_at_, "link command before 'enabled' was seen");
        check(!changing(), "link command while the speed changes");
    }
    void request_possible() {
        check(enabled == State::on && link_up_ && lists_open_, "request without link or lists");
        check(!changing(), "request while the speed changes");
        check(!fast_ || event_seen_, "new speed used before event 4 was seen");
        check(!fast_ || outcome_seen_, "new speed used without a look at the result");
    }

    // --- Registers ------------------------------------------------------------------------
    uint32_t real_read(Area area, uint32_t offset) {
        if (area == Area::resets) {
            check(false, "read of the reset block");
            return 0;
        }
        if (area == Area::phy) {
            check(!in_reset(9), "PHY read in reset");
            for (int i = 0; i < 4; ++i) {
                if (kPhy[i].offset != offset) continue;
                uint32_t v = phy_[i];
                // A value bit counts, and is sure to read back, only while forced.
                for (uint32_t f = 1; f != 0; f <<= 1)
                    if ((kPhy[i].forces & f) && !(v & f) && !s.values_read_back)
                        v &= ~((f << 1) & kPhy[i].values);
                phy_checked_[i] = (v & kPhy[i].forces) == 0;
                return v;
            }
            check(false, "read of an unknown PHY register");
            return 0;
        }
        check(!in_reset(15), "controller read in reset");
        switch (offset) {
        case 0x18:
            return idle_;
        case 0x20:
            if (events_ & 1u << 4) event_seen_ = true;
            return events_;
        case 0x24:
            return interrupts_;
        case 0x30:
            if (event_seen_ && outcome_ == 1) outcome_seen_ = true;
            return (link_up_ && now >= seen_at_ ? 1u : 0u) |
                   (enabled == State::on && now >= ready_at_ ? 8u : 0u) | outcome_ << 8;
        case 0x34:
            check(now - enabled_since_ >= 100 || enabled_since_ == 0, "0x34 read too soon after enabling");
            if (enabled == State::on) enable_looked_at_ = true;
            return enabled == State::on || enabled == State::stopping ? 1 : 0;
        case 0x38: {
            const uint32_t v = errors_;
            errors_ = 0;
            if (link_up_) errors_read_ = true;
            return v;
        }
        case 0x140:
            return s.gating_reads_back ? gating_ : gating_ & ~0x80u;
        case 0x144:
            return clock_reg_ | (clock_runs() ? 2u : 0u);
        }
        check(false, "read of an unknown controller register");
        return 0;
    }

    void write_controller(uint32_t offset, uint32_t value) {
        check(!in_reset(15), "controller written in reset");
        switch (offset) {
        case 0x18:
            check(value == 0, "idle sleep switched on");
            idle_ = value;
            return;
        case 0x20:
            check((value & ~0x414u) == 0, "unknown event cleared");
            events_ &= ~value;
            return;
        case 0x24:
            check(value == 0, "interrupts switched on");
            interrupts_ = value;
            return;
        case 0x34:
            check(value <= 1, "unknown bit in 0x34");
            if (value & 1)
                enable();
            else
                disable();
            return;
        case 0x140:
            check((value & 0x80) != 0, "clock gating bit not set");
            check((value & ~0x80u) == kGatingOther, "0x140: other bits changed");
            gating_ = value;
            gating_written_ = true;
            return;
        case 0x144:
            check((value & ~3u) == kClockOther, "0x144: other bits changed");
            if ((value ^ clock_reg_) & 1) {
                check(told_ == ((value & 1) ? 2 : 0), "clock changed without telling the firmware 'before'");
                clock_runs_at_ = (value & 1) && s.clock_us != kNever ? now + s.clock_us : kNever;
            }
            clock_reg_ = value & ~2u;
            return;
        }
        check(false, "write to an unknown or read-only controller register");
    }

    void write_reset(uint32_t offset, uint32_t value) {
        struct Line {
            uint32_t offset, bit;
        };
        static constexpr Line lines_[] = {{0x130, 15}, {0x150, 21}, {0x140, 7}, {0x140, 9}};
        for (unsigned i = 0; i < 4; ++i) {
            const Line &l = lines_[i];
            if (value != 1u << l.bit) continue;
            if (offset == l.offset) {
                check(enabled == State::off, "block reset while the controller is enabled");
                check(interrupts_ == 0, "block reset with interrupts on");
                if (enabled != State::off) blocks[1] ^= 1;
                held_ |= 1u << i;
                if (held_ == 0xF) together_since_ = now;
                return;
            }
            if (offset == l.offset + 4) {
                if (held_ == 0xF) blocks_reset_ = now - together_since_ >= 100;
                check((held_ >> i & 1) != 0, "block taken out of a reset it wasn't in");
                held_ &= ~(1u << i);
                if (l.bit == 15) after_controller_reset();
                if (l.bit == 9) after_phy_reset();
                return;
            }
        }
        check(false, "reset block: unknown register or bit");
    }

    bool in_reset(uint32_t bit) const { return bit == 15 ? (held_ & 1) != 0 : (held_ & 8) != 0; }

    void after_controller_reset() {
        gating_ = kGatingOther;
        gating_written_ = false;
        idle_ = 0x1234; // must be made 0 by the code
        interrupts_ = 0;
        if (s.reset_stops_clock) {
            clock_reg_ = kClockOther;
            clock_runs_at_ = kNever;
        }
    }

    void after_phy_reset() {
        for (int i = 0; i < 4; ++i) {
            if (s.phy_reset == PhyReset::clears) phy_[i] = i == 0 ? 0x800 : 0;
            if (s.phy_reset == PhyReset::scrambles) phy_[i] = (s.scramble >> (i * 5)) * 0x00041041u;
            if (i == s.stuck_force) phy_[i] |= s.stuck_bit;
            phy_checked_[i] = false;
        }
    }

    // A signal as software drives it: -1 = the hardware decides.
    static int driven(uint32_t word, uint32_t force) {
        if (!(word & 1u << force)) return -1;
        return (word >> (force + 1)) & 1;
    }

    void write_phy(uint32_t offset, uint32_t value) {
        check(!in_reset(9), "PHY written in reset");
        for (int i = 0; i < 4; ++i) {
            if (kPhy[i].offset != offset) continue;
            const uint32_t old = phy_[i];
            check(((old ^ value) & ~(kPhy[i].forces | kPhy[i].values)) == 0, "PHY: other bits changed");
            if (i == 0) check_switched(old, value, 8, 10);
            if (i == 3) check_switched(old, value, 19, 17);
            if (i == 1 && (old & ~value & 1u << 18)) {
                check(driven(phy_[2], 0) == 1 && now - squelch_since_ >= 1,
                      "receiver's lines back before the squelch detector was on for 1 us");
            }
            if (i == 2) {
                if (driven(old, 0) == 1) check(driven(value, 0) != 0, "squelch detector switched off");
                if (driven(old, 0) != -1 && driven(value, 0) == -1)
                    check(driven(old, 0) == 1, "squelch force ended while 'off'");
                if (driven(old, 0) != 1 && driven(value, 0) == 1) squelch_since_ = now;
                if (driven(value, 0) != 1) check(!(phy_[1] & 1u << 18), "squelch let go with floating lines");
            }
            phy_[i] = value;
            if (i == s.stuck_force) phy_[i] |= s.stuck_bit;
            return;
        }
        check(false, "write to an unknown PHY register");
    }

    void check_switched(uint32_t old, uint32_t value, uint32_t iso, uint32_t power) {
        const int iso_was = driven(old, iso), iso_is = driven(value, iso);
        const int power_was = driven(old, power), power_is = driven(value, power);
        if (iso_was != -1 && iso_is == -1) check(iso_was == 0, "isolation's force ended while cut off");
        if (power_was != -1 && power_is == -1) {
            check(power_was == 1, "power's force ended while off");
            check(iso_is == -1, "power let go while the isolation is held open");
        }
        if (iso_was == 1 && iso_is != 1) check(power_was == 1 && power_is == 1, "connected without power");
        if (iso_was == -1 && iso_is == 0) check(power_was == 1, "connected without power");
        check(power_is != 0 || power_was == 0, "power switched off");
        check(iso_is != 1 || iso_was == 1, "isolation switched on");
    }

    // --- Controller ----------------------------------------------------------------------------
    void enable() {
        check(enabled == State::off, "enabled while not off");
        if (enabled != State::off) return;
        ++enables;
        check(interrupts_ == 0, "enabled with interrupts on");
        check(reset_ok_ && level_ == 1 && now - high_since_ >= 10'000, "enabled without a full device reset");
        check(held_ == 0 && blocks_reset_, "enabled without all four resets together");
        for (int i = 0; i < 4; ++i) {
            check((phy_[i] & kPhy[i].forces) == 0, "enabled with a forced PHY signal");
            check(phy_checked_[i], "enabled without a check of the PHY's forces");
        }
        check(clock_runs() && now - clock_runs_at_ >= 32, "enabled without 32 us of reference clock");
        check(told_ == -1 || told_ == 3, "enabled while the firmware waits for 'on, after'");
        check(gating_written_, "enabled without the clock gating bit");
        check(idle_ == 0, "enabled with idle sleep");
        enabled = State::starting;
        reset_ok_ = blocks_reset_ = false; // the next enabling needs new ones
        enabled_since_ = now;
        on_at_ = s.on_us == kNever ? kNever : now + s.on_us;
        ready_at_ = s.on_us == kNever ? kNever : on_at_ + s.ready_us;
        enable_looked_at_ = false;
        link_up_ = lists_open_ = fast_ = changes_ok_ = false;
        change_ends_at_ = kNever;
        outcome_ = 1;           // an old "done"
        events_ = s.old_events; // and old events
        event_seen_ = outcome_seen_ = false;
        was_set_.clear();
        training_asked_ = 0;
        attributes = {
            {0x155E, 1},          {0xD0A8, 1},          {0xD0A6, kSavingOther | 0x40}, {0x1561, s.lanes_out},
            {0x1581, s.lanes_in}, {0x1587, s.own_gear}, {0x15A9, 0x30 | s.version}};
    }

    void disable() {
        if (enabled == State::off || enabled == State::stopping) return;
        if (enabled == State::starting) {
            enabled = State::off;
            return;
        }
        enabled = State::stopping;
        off_at_ = s.off_us == kNever ? kNever : now + s.off_us;
        change_ends_at_ = kNever;
    }

    void change_speed() {
        ++changes;
        check(link_up_, "change of speed without a link");
        check(!(events_ & 1u << 4), "change of speed with an old event 4");
        for (uint32_t n : {0x1560, 0x1580, 0x1568, 0x1583, 0x1569, 0x1584, 0x156A, 0x15B0, 0x15B1, 0x15B2,
                           0x15B3, 0x15B4, 0x15B5, 0xD041, 0xD042, 0xD043})
            check(was_set_[n], "change of speed with something not set");
        check(attributes[0x1560] == s.lanes_out && attributes[0x1580] == s.lanes_in, "wrong lanes");
        const uint32_t gear = attributes[0x1568];
        check(gear <= s.device_gear, "sending gear above the device's");
        check(attributes[0x1583] <= s.own_gear, "receiving gear above our own");
        const bool full = gear == 4 && (s.version & 0xF) >= 5;
        check(training_asked_ == (full ? 1u : 3u), "wrong training");
        fast_ = true;
        change_good_ = gear <= s.agrees_up_to;
        changes_ok_ = gear <= s.works_up_to && change_good_;
        event_seen_ = outcome_seen_ = false;
        change_ends_at_ = s.event_missing ? kNever : now + s.change_us;
    }

    std::map<uint32_t, unsigned> original_;
    State enabled = State::off;
    uint64_t on_at_ = 0, off_at_ = 0, ready_at_ = 0, enabled_since_ = 0;
    bool enable_looked_at_ = true;
    uint32_t interrupts_ = 0x55, idle_ = 0x99, events_ = 0, errors_ = 0, outcome_ = 0;
    uint32_t gating_ = kGatingOther, clock_reg_ = 0;
    bool gating_written_ = false;
    uint64_t clock_runs_at_ = kNever;
    int told_ = -1;     // direction * 2 + after; -1 = nothing yet
    uint32_t held_ = 0; // resets, bit = line's index
    uint64_t together_since_ = 0;
    bool blocks_reset_ = false;
    uint32_t phy_[4] = {};
    bool phy_checked_[4] = {};
    uint64_t squelch_since_ = kNever;
    int level_ = 0;
    uint64_t low_since_ = 0, high_since_ = 0, said_at_ = 0;
    bool low_ok_ = false, reset_ok_ = false;
    bool link_up_ = false, lists_open_ = false, asked_ = false;
    bool device_started_ = false, saw_started_ = false, errors_read_ = false;
    uint64_t seen_at_ = 0, started_at_ = 0, change_ends_at_ = kNever;
    bool fast_ = false, change_good_ = false, changes_ok_ = false;
    bool event_seen_ = false, outcome_seen_ = false;
    uint32_t training_asked_ = 0;
    std::map<uint32_t, bool> was_set_;
    unsigned reads_ = 0;
    unsigned per_op_[static_cast<int>(Op::count)] = {};
};

} // namespace model
