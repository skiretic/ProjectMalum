// SPDX-License-Identifier: MIT
//
// The cases of the fact sheet, and some more. The model ends the program at the
// first thing that is forbidden. "tests <group>" runs one group.
#include "mt6893_radio_power_model.hpp"

#include "mt6893_radio_power.hpp"

#include <functional>
#include <optional>

using namespace malum::mt6893_radio_power;
using P = Power<Model>;
constexpr Radio BT = Radio::Bluetooth, WF = Radio::Wifi;

static_assert(!std::is_copy_constructible_v<Awake<Model>> && !std::is_copy_assignable_v<Awake<Model>>);
static_assert(!std::is_convertible_v<Awake<Model>, int>);
static_assert(kVoteHost == 4 && kVoteBluetooth == 5 && kVoteWifi == 6);
static_assert(kBusWatchAddress == 0x1800F000 && kBusWatchValue == 0x32C8001C);
static_assert(kNotesAddress == 0x18050000 && kNotesBytes == 0x4000);

struct Rig {
    Model m;
    P p{m};
    explicit Rig(u32 seed = 1) : m(seed) { m.begin(); }
    bool on(Radio r) { m.begin(); return p.switch_on(r); }
    bool off(Radio r) { m.begin(); return p.switch_off(r); }
    void expect(bool bt, bool wifi) {
        NEED(p.has(BT) == bt && p.has(WF) == wifi && p.on() == (bt || wifi), "has() or on() is wrong");
        if (bt || wifi) m.check_on(bt, wifi);
        else m.check_off();
    }
    void both() { NEED(on(BT) && on(WF), "start of both"); }
};

#define OK(c) NEED(c, "%s:%d: %s", __FILE_NAME__, __LINE__, #c)

// ------------------------------------------------------------------- basics

static void rounds() {
    for (u32 seed : {1u, 2u, 3u}) {
        Rig r(seed);
        r.m.firmware_locks = seed != 1;
        r.m.firmware_votes = seed == 3;
        for (int i = 0; i < 20; ++i)
            for (int way = 0; way < 6; ++way) {
                const Radio one = way & 1 ? BT : WF, two = way & 1 ? WF : BT;
                OK(r.on(one));
                OK(r.m.logged("common part started in"));
                OK(r.m.took_us() < 130'000);
                r.expect(one == BT, one == WF);
                OK(r.on(one));  // already on
                if (way >= 2) {
                    OK(r.on(two));
                    r.expect(true, true);
                    if (way >= 4) {
                        OK(r.off(two));
                        r.expect(one == BT, one == WF);
                        OK(r.off(one));
                    } else {
                        OK(r.off(one));
                        r.expect(two == BT, two == WF);
                        OK(r.off(two));
                    }
                } else {
                    OK(r.off(one));
                }
                r.expect(false, false);
                OK(r.m.logged("supplies after going off: A 0, B 0, C 0, D 0"));
                OK(r.off(one));  // already off
            }
    }
    // The sign for the way for answers comes, too: no line about it.
    Rig r;
    r.m.answers_sign_comes = true;
    OK(r.on(WF) && r.off(WF) && !r.m.logged("did not"));
    r.expect(false, false);
    OK(r.on(WF));
    r.m.answers_sign_comes = false;
    OK(r.off(WF) && r.m.logged("answers did not show"));
}

static void inherited() {
    for (Radio radio : {BT, WF}) {
        Rig r;
        r.m.left_on();
        const u64 before = r.m.sub_accesses;
        OK(r.p.force_off());
        OK(r.m.sub_accesses == before);
        r.expect(false, false);
        OK(r.on(radio));
        OK(r.m.logged("voltage of supply B changed, code 0505 to 0400"));
        OK(r.m.logged("voltage of supply C changed, code 0e00 to 0d00"));
        OK(r.m.logged("voltage of supply D changed, code 0e00 to 0d00") == (radio == WF));
        r.expect(radio == BT, radio == WF);
        // Later the voltages are right and aren't written.
        OK(r.on(radio == BT ? WF : BT) && r.p.force_off() && r.on(WF) && !r.m.logged("voltage"));
        r.expect(false, true);
        OK(r.p.force_off() && !r.p.on());
        r.expect(false, false);
    }
    for (bool force : {false, true}) {  // everything off, but pin 180 a high output
        Rig r;
        r.m.leave_pin_180_high();
        if (force) {
            OK(r.p.force_off());
            r.expect(false, false);
        }
        OK(r.on(BT) && r.off(BT));
        r.expect(false, false);
    }
    {   // Without force_off() before it: the start itself switches off first.
        Rig r;
        r.m.left_on();
        OK(r.on(WF));
        r.expect(false, true);
    }
    {   // switch_off() of a radio that never was on touches nothing.
        Rig r;
        r.m.left_on();
        OK(r.off(WF) && !r.m.pmic_writes && !r.m.outside_writes);
    }
    {   // force_off() with a radio on, and with a bus that closed by itself.
        Rig r;
        r.both();
        OK(r.p.wake(WF) && r.p.bus_clocks(true));
        r.m.dead_bus = true;
        const u64 before = r.m.sub_accesses;
        u32 v;
        OK(!r.p.wake(BT) && !r.p.chip_read(0x02C, v) && !r.p.clock_vote(5, true) && !r.p.bus_clocks(false));
        r.p.release(WF);
        OK(r.p.force_off() && r.m.sub_accesses == before);
        r.m.dead_bus = false;
        r.expect(false, false);
        OK(r.on(WF));
        r.expect(false, true);
    }
    {   // The bus closes while both run; one goes, then the other.
        Rig r;
        r.both();
        r.m.dead_bus = true;
        const u64 before = r.m.sub_accesses;
        OK(!r.off(WF) && !r.m.permitted(3));
        OK(r.off(BT) && r.m.sub_accesses == before);
        r.expect(false, false);
    }
}

static void voltages() {
    for (int i = 1; i < 4; ++i) {
        Rig r;
        r.m.drifting = i;
        r.m.set_volt(i, i == 1 ? 0x0500 : 0x0E00);
        OK(!r.on(WF) && r.m.logged("failed at: voltage of"));
        r.expect(false, false);
        r.m.drifting = -1;
        OK(r.on(WF));
        r.expect(false, true);
        // D for a second radio.
        if (i == 3) {
            OK(r.off(WF) && r.on(BT));
            r.m.drifting = 3;
            r.m.set_volt(3, 0x0F00);
            OK(!r.on(WF));
            r.expect(true, false);
            r.m.drifting = -1;
            OK(r.on(WF));
            r.expect(true, true);
        }
    }
    for (u16 code = 0; code < 0x10; ++code) {  // every other code of C and D
        Rig r;
        r.m.set_volt(2, u16(code << 8));
        r.m.set_volt(3, u16(code << 8));
        r.m.set_volt(1, u16(code << 8 | (15 - code)));
        OK(r.on(WF));
        r.expect(false, true);
    }
    {
        Rig r;
        r.m.set_low_power(2);
        r.m.set_low_power(3);
        OK(r.on(WF));
        r.expect(false, true);
    }
}

static void refusals() {
    for (u16 code : {u16(0x2C), u16(0x35)}) {
        Rig r;
        r.m.set_vs2(code);
        OK(r.on(BT) && r.off(BT));
    }
    const std::function<void(Model&)> bad[] = {
        [](Model& m) { m.set_vs2(0x2B); }, [](Model& m) { m.set_vs2(0x36); },
        [](Model& m) { m.software_holds(2); }, [](Model& m) { m.software_holds(3); },
        [](Model& m) { m.supplies_dont_follow(); }, [](Model& m) { m.reads_dead = true; }};
    for (const auto& f : bad)
        for (bool before : {false, true}) {
            Rig r;
            if (before) OK(r.on(WF) && r.off(WF));
            f(r.m);
            const int w = r.m.pmic_writes;
            const u64 o = r.m.outside_writes;
            OK(!r.on(WF) && r.m.logged("refused"));
            OK(r.m.pmic_writes == w && r.m.outside_writes == o);
        }
}

// ------------------------------------------------------- a busy power chip

static void busy_power_chip() {
    // How many writes does a start take, and the start of a second radio?
    int alone, second;
    {
        Rig r;
        OK(r.on(WF)); alone = r.m.pmic_writes;
    }
    {
        Rig r;
        OK(r.on(BT)); second = -r.m.pmic_writes;
        OK(r.on(WF)); second += r.m.pmic_writes;
    }
    for (int n = 1; n <= alone + 10; ++n)
        for (int count : {1, 2})
            for (int kind = 0; kind < 3; ++kind) {
                Rig r;
                r.m.lose_from = n;
                r.m.lose_count = count;
                r.m.lost_takes_effect = kind == 1;
                // Silently lost: only what can be read back can be noticed.
                r.m.silent_loss = kind == 2;
                OK(r.on(WF));
                r.expect(false, true);
                OK(r.off(WF));
                r.expect(false, false);
            }
    for (int n = 1; n <= alone; ++n)
        for (bool late : {false, true}) {
            Rig r;
            r.m.lose_from = n;
            r.m.lose_count = 1'000'000;
            r.m.lost_takes_effect = late;
            OK(!r.on(WF) && (r.m.logged("failed at") || r.m.logged("refused")) && !r.p.on());
            r.m.pin_180_at_rest();  // whatever the supplies do
            // What is still on is said. (A write with a late effect did work.)
            if (!late) {
                if (r.m.supply(0)) OK(r.m.logged("supply A stayed on"));
                if (r.m.supply(1)) OK(r.m.logged("supply B stayed on"));
                if (r.m.permitted(2)) OK(r.m.logged("supply C is still permitted"));
                if (r.m.permitted(3)) OK(r.m.logged("supply D is still permitted"));
            }
            OK(!r.on(WF) && r.m.logged("refused: something stays on"));
            OK(!r.off(WF));
            // It takes writes again: the next start switches off first.
            r.m.lose_from = 0;
            OK(r.on(BT));
            r.expect(true, false);
        }
    for (int n = 1; n <= second; ++n) {
        Rig r;
        OK(r.on(BT));
        r.m.lose_from = r.m.pmic_writes + n;
        r.m.lose_count = 1'000'000;
        OK(!r.on(WF) && r.p.has(BT) && !r.p.has(WF));
        r.m.check_settings(true, false);
        OK(!r.on(WF));
        r.m.lose_from = 0;
        OK(r.off(WF));  // tries once more what stayed
        r.expect(true, false);
        OK(r.on(WF));
        r.expect(true, true);
    }
    {   // D stayed permitted, and then somebody raised its voltage: it is taken
        // away before the voltage is corrected.
        Rig r;
        r.both();
        r.m.lose_from = 1;
        r.m.lose_count = 1'000'000;
        OK(!r.off(WF) && r.m.permitted(3));
        r.m.lose_from = 0;
        r.m.set_volt(3, 0x0E00);
        OK(r.on(WF) && r.m.logged("voltage of supply D changed"));
        r.expect(true, true);
    }
    // Going off with a dead power chip, one of two and the last one.
    Rig r;
    r.both();
    r.m.lose_from = 1;
    r.m.lose_count = 1'000'000;
    OK(!r.off(WF) && r.m.logged("supply D is still permitted") && !r.p.has(WF));
    r.m.check_settings(true, false);
    OK(!r.off(WF));
    OK(!r.off(BT) && r.m.logged("supply A stayed on") && r.m.logged("supply B stayed on") && !r.p.on());
    OK(!r.p.force_off());
    r.m.lose_from = 0;
    OK(r.off(BT));
    r.expect(false, false);
    // One that doesn't answer when it is asked whether it is off.
    for (int i : {0, 1}) {
        OK(r.on(BT));
        r.m.state_silent = i;
        for (int reads : {1, 2}) {
            r.m.silent_reads = reads;
            OK(r.off(BT) && r.on(BT));
        }
        r.m.silent_reads = 1'000'000;
        OK(!r.off(BT) && r.m.logged("its state can't be read") && r.m.took_us() < 200'000);
        OK(!r.on(BT) && r.m.logged("refused"));
        r.m.state_silent = -1;
        OK(r.on(BT) && r.off(BT));
    }
    // A supply that says that it is still on.
    for (int i : {0, 1}) {
        OK(r.on(BT));
        r.m.state_stuck = i;
        OK(!r.off(BT) && r.m.logged("its state still reads 1"));
        OK(!r.on(BT) && r.m.logged("refused"));
        r.m.state_stuck = -1;
        OK(r.on(BT) && r.off(BT));
    }
}

// ------------------------------------------------------------- endless waits

static void endless_waits() {
    for (int h = 1; h < int(Hang::Count); ++h) {
        const Hang hang = Hang(h);
        const bool going_off = hang == Hang::Close13 || hang == Hang::Close14 || hang == Hang::Off1 || hang == Hang::Off2;
        const bool sign = hang == Hang::Off1 || hang == Hang::Off2;
        for (Radio radio : {BT, WF}) {
            // The link can hang at any transfer of a start.
            u32 transfers = 1;
            if (hang == Hang::Link) {
                Rig r;
                OK(r.on(radio));
                transfers = r.m.transfers();
                OK(transfers > 25);
            }
            for (u32 after = 0; after < transfers; ++after) {
                Rig r;
                OK(r.on(radio) && r.off(radio));  // it has run before
                r.m.hang = hang;
                r.m.link_hangs_after = after;
                NEED(r.on(radio) == going_off, "hang %d after %u", h, after);
                OK(r.m.took_us() < 1'000'000);
                r.m.no_lock_held();
                if (going_off) {
                    OK(r.off(radio) == !sign);
                    OK(r.m.took_us() < 400'000);
                    if (sign) {
                        OK(!r.on(radio) && r.m.logged("refused: something stays on"));
                        OK(!r.p.force_off());
                    }
                } else {
                    OK(r.m.logged("failed at") && !r.p.on());
                    r.expect(false, false);
                }
                r.m.hang = Hang::None;
                OK(r.on(radio));
                r.expect(radio == BT, radio == WF);
            }
        }
    }
    {   // A clock that stands still ends nothing, and lets nothing start.
        Rig r;
        r.m.clock_stands = true;
        OK(r.p.force_off());
        OK(!r.on(WF) && r.m.logged("clock stands still"));
        OK(!r.p.on() && !r.m.supply(0));
        r.m.clock_stands = false;
        OK(r.on(WF));
        r.m.clock_stands = true;
        r.m.hang = Hang::Asleep;
        OK(!r.p.wake(WF));
        r.m.hang = Hang::None;
        OK(r.off(WF));
        r.expect(false, false);
    }
}

static void second_radio_fails() {
    for (Radio first : {BT, WF}) {
        const Radio second = first == BT ? WF : BT;
        for (Hang hang : {Hang::Asleep, Hang::Link, Hang::ChipClock, Hang::Number})
            for (u32 after : {0u, 1u, 2u, 3u, 4u, 5u}) {
                if (after && hang != Hang::Link) continue;
                Rig r;
                OK(r.on(first));
                r.m.link_hangs_after = r.m.transfers() + after;
                r.m.hang = hang;
                const bool ok = r.on(second);
                if (hang == Hang::Link && after >= 5) {  // more transfers than it needs
                    OK(ok);
                    continue;
                }
                OK(!ok && r.m.logged("second radio failed at") && r.p.has(first) && !r.p.has(second));
                r.m.no_lock_held();
                OK(!r.m.wake_bit(false) && !r.m.wake_bit(true));
                OK(first == WF || !r.m.permitted(3));
                OK(!(r.m.votes() & 1u << 4));
                r.m.hang = Hang::None;
                OK(r.p.wake(first));  // finishes what had to be left
                r.p.release(first);
                r.expect(first == BT, first == WF);
                OK(r.on(second));
                r.expect(true, true);
            }
        // The firmware keeps a lock from any point on.
        for (u32 lock : {11u, 19u})
            for (int turns = 0; turns < 6; ++turns) {
                Rig r;
                OK(r.on(first));
                r.m.steal_after[lock] = turns;
                if (r.on(second)) continue;
                r.m.no_lock_held();
                OK(r.p.has(first) && !r.p.has(second) && r.m.radios() == (first == BT ? 1u : 8u));
                OK(first == WF || !r.m.permitted(3));
                OK(!r.m.wake_bit(false) && !r.m.wake_bit(true));
                r.m.firmware_gives_all();
                OK(r.p.wake(first));
                OK(!(r.m.votes() & 1u << 4) && !r.m.chip_clock());
                r.p.release(first);
                r.expect(first == BT, first == WF);
            }
    }
}

// -------------------------------------------------------------- other chips

static void other_chips() {
    {
        Rig r;
        r.m.number = 0x20010102;
        OK(!r.on(WF) && r.m.logged("number of the subsystem") && r.m.chip_writes == 0);
        r.expect(false, false);
    }
    for (u32 n : {0x66358A10u, 0u, ~0u}) {
        Rig r;
        r.m.chip_number = n;
        OK(!r.on(WF) && r.m.logged("number of the radio chip") && r.m.chip_writes == 0);
        r.expect(false, false);
    }
    for (u32 seed = 1; seed <= 8; ++seed)
        for (int k = 0; k < 8; ++k) {
            Rig r(seed);
            r.m.fuses_valid = !(k & 4);
            r.m.set_fuse_flags(k & 1, k & 2);
            OK(r.on(WF));
            r.expect(false, true);  // compares the trim and the notes, too
        }
}

// ------------------------------------------------------------------- locks

static void locks() {
    for (u32 lock : {11u, 19u, 20u}) {
        {   // Kept for 0.5 ms at any use of it.
            Rig r;
            OK(r.on(BT));
            r.m.firmware_keeps(lock, 500);
            OK(r.on(WF));
            r.expect(true, true);
            OK(r.p.wake(WF));
            u32 v = 0;
            r.m.firmware_keeps(lock, 500);
            OK(r.p.chip_read(0x02C, v) && v == 0x66358A11);
            r.m.firmware_keeps(lock, 500);
            OK(r.p.bus_clocks(true) && r.p.clock_vote(5, true));
            r.m.firmware_keeps(lock, 500);
            OK(r.p.bus_clocks(false) && r.p.clock_vote(5, false));
        }
        for (int turns = 0; turns < 40; ++turns) {  // for ever, from any turn on
            Rig r;
            r.m.steal_after[lock] = turns;
            if (r.on(WF)) {
                OK(lock != 11 || turns > 10);
                continue;
            }
            OK(r.m.logged("failed at") && r.m.took_us() < 300'000);
            r.expect(false, false);
        }
    }
    Rig r;
    OK(r.on(WF) && r.p.wake(WF));
    u32 v;
    r.m.firmware_keeps(11, Model::kForever);
    OK(!r.p.chip_read(0x02C, v));
    r.m.firmware_keeps(19, Model::kForever);
    OK(!r.p.clock_vote(6, true));
    r.m.no_lock_held();
    r.m.firmware_gives_all();
    r.m.hang = Hang::Link;
    r.m.link_hangs_after = 0;
    OK(!r.p.chip_read(0x02C, v));
    r.m.no_lock_held();
    r.m.hang = Hang::None;
    OK(r.p.chip_read(0x02C, v));
    // Numbers that would run into the command.
    OK(!r.p.chip_read(0x1000, v) && !r.p.chip_read(~0u, v));
}

// Both PLLs are off when the last user is gone, and an error isn't lost.
static void plls() {
    Rig r;
    u32 v = 0;
    OK(!r.p.bus_clocks(true) && r.p.bus_clocks(false));
    OK(!r.p.clock_vote(4, true) && !r.p.chip_read(0x02C, v));
    OK(r.on(WF));
    OK(!r.p.bus_clocks(true));  // no wake request
    OK(!r.p.clock_vote(4, true) && !r.p.chip_read(0x02C, v));
    OK(r.p.wake(WF));
    OK(r.p.bus_clocks(true) && r.m.plls_on() && r.m.second_pll_for_us() >= 50);
    OK(r.p.bus_clocks(true) && r.p.bus_clocks(false) && r.m.plls_on());
    OK(r.p.bus_clocks(false) && r.m.plls_off());
    OK(r.p.bus_clocks(false) && r.m.plls_off());
    // The lock can't be had: not on, and not counted.
    r.m.firmware_keeps(20, Model::kForever);
    OK(!r.p.bus_clocks(true) && r.m.plls_off());
    OK(r.p.bus_clocks(false));  // nobody left to switch off for, so no lock needed
    r.m.firmware_gives_all();
    // The lock can't be had for the last one: said each time, until it works.
    OK(r.p.bus_clocks(true) && r.p.bus_clocks(true));
    r.m.firmware_keeps(20, Model::kForever);
    r.m.begin();
    OK(r.p.bus_clocks(false));  // one user is left; no lock needed
    for (int i = 0; i < 3; ++i) {
        OK(!r.p.bus_clocks(false) && r.m.plls_on() && r.m.logged("PLLs stay on"));
        r.m.no_lock_held();
    }
    r.m.firmware_gives_all();
    OK(r.p.bus_clocks(false) && r.m.plls_off());
    // It still counts, so a new user in between doesn't lose the PLLs to the
    // second attempt of the old one.
    OK(r.p.bus_clocks(true));
    r.m.firmware_keeps(20, Model::kForever);
    OK(!r.p.bus_clocks(false));
    r.m.firmware_gives_all();
    OK(r.p.bus_clocks(true));
    OK(r.p.bus_clocks(false) && r.m.plls_on());
    OK(r.p.bus_clocks(false) && r.m.plls_off());
    // Without a wake request the last use can't end, and isn't forgotten.
    OK(r.p.bus_clocks(true));
    r.p.release(WF);
    OK(!r.p.bus_clocks(false));
    OK(r.p.wake(WF) && r.p.bus_clocks(false) && r.m.plls_off());
    // Nothing of it survives a power cycle.
    OK(r.p.bus_clocks(true) && r.off(WF) && r.on(WF) && r.p.wake(WF));
    OK(r.p.bus_clocks(true) && r.m.plls_on() && r.p.bus_clocks(false) && r.m.plls_off());
}

static void votes() {
    Rig r;
    OK(r.on(WF) && r.p.wake(WF));
    OK(!r.p.clock_vote(3, true) && !r.p.clock_vote(7, true) && !r.p.clock_vote(~0u, true));
    for (u32 b : {4u, 5u, 6u}) OK(r.p.clock_vote(b, true) && r.m.chip_clock());
    OK(r.m.votes() == 0x70);
    OK(r.on(BT) && r.m.votes() == 0x70);  // the caller's vote 4 survives ours
    for (u32 b : {4u, 5u, 6u}) {
        OK(r.m.chip_clock());
        OK(r.p.clock_vote(b, false));
    }
    OK(r.m.votes() == 0 && !r.m.chip_clock());
    r.m.hang = Hang::ChipClock;
    OK(!r.p.clock_vote(6, true) && r.m.votes() == 0 && !r.m.chip_clock());
    r.m.hang = Hang::None;
    // The vote can't be taken back at once: a later call does it.
    r.m.hang = Hang::ChipClock;
    r.m.steal_after[19] = 1;
    OK(!r.p.clock_vote(6, true) && r.m.votes() == 0x40);
    r.m.hang = Hang::None;
    r.m.firmware_gives_all();
    OK(r.p.wake(WF) && r.m.votes() == 0);
}

// ------------------------------------------------------------ wake requests

static void wake_requests() {
    for (u32 seed = 1; seed <= 6; ++seed) {
        Rig r(seed);
        std::mt19937 rng(seed);
        r.m.firmware_locks = seed & 1;
        OK(!r.p.wake(WF) && !r.p.wake(BT));
        u32 want[2] = {0, 0};
        r.both();
        for (int i = 0; i < 1000; ++i) {
            const u32 k = rng() % 2;
            const Radio radio = k ? WF : BT;
            r.m.begin();
            switch (rng() % 8) {
            case 0: case 1: case 2:
                OK(r.p.wake(radio) == r.p.has(radio));
                want[k] += r.p.has(radio);
                break;
            case 3: case 4: case 5:
                r.p.release(radio);
                if (want[k]) --want[k];
                break;
            case 6: {
                Awake<Model> awake(r.p, radio);
                OK(bool(awake) == r.p.has(radio));
                if (awake) OK(r.m.wake_bit(k));
                break;
            }
            default:
                if (rng() % 8) break;
                if (r.p.has(radio)) { OK(r.off(radio)); want[k] = 0; }
                else OK(r.on(radio));
            }
            if (r.p.on()) OK(r.m.wake_bit(false) == (want[0] > 0) && r.m.wake_bit(true) == (want[1] > 0));
        }
    }
    {   // An Awake that outlives its radio gives nothing back for a later one.
        Rig r;
        OK(r.on(WF));
        std::optional<Awake<Model>> old;
        old.emplace(r.p, WF);
        OK(bool(*old) && r.off(WF) && r.on(WF));
        Awake<Model> now(r.p, WF);
        OK(bool(now));
        old.reset();
        OK(r.m.wake_bit(true));
    }
    {   // A failed wake holds nothing, and doesn't disturb the one before.
        Rig r;
        OK(r.on(WF));
        for (Hang h : {Hang::Asleep, Hang::Number}) {
            r.m.hang = h;
            OK(!r.p.wake(WF) && !r.m.wake_bit(true));
            r.m.hang = Hang::None;
            OK(r.p.wake(WF));
            r.m.hang = h;
            OK(!r.p.wake(WF) && r.m.wake_bit(true));
            r.m.hang = Hang::None;
            r.p.release(WF);
            OK(!r.m.wake_bit(true));
        }
    }
}

// ------------------------------------------------------------------- pauses

static void pauses() {
    {   // After going off.
        Rig r;
        OK(r.on(WF) && r.off(WF) && r.on(BT));
        OK(r.m.rest_seen_us >= 50'000 && r.m.rest_seen_us < 60'000);
        // The time that has passed already counts.
        OK(r.off(BT));
        r.m.ms(45);
        OK(r.on(BT) && r.m.rest_seen_us >= 50'000 && r.m.rest_seen_us < 60'000);
        OK(r.off(BT));
        r.m.ms(5000);
        r.m.begin();
        OK(r.p.switch_on(BT) && r.m.took_us() < 60'000);  // no pause in it
        // force_off() counts as well, and a second one starts no new pause.
        OK(r.p.force_off());
        r.m.ms(40);
        OK(r.p.force_off() && r.on(WF) && r.m.rest_seen_us >= 50'000 && r.m.rest_seen_us < 60'000);
    }
    {   // After a start that failed, at every write to the power chip that can fail.
        int n = 1;
        for (;; ++n) {
            Rig r;
            r.m.lose_from = n;
            r.m.lose_count = 3;
            if (r.on(WF)) break;
            const bool had_power = r.m.supply_went_off();
            OK(r.on(WF));
            if (had_power) OK(r.m.rest_seen_us >= 50'000);
            r.expect(false, true);
        }
        OK(n > 10);
    }
    {   // After one that failed later.
        for (Hang h : {Hang::Switch1, Hang::Switch2, Hang::Answers, Hang::Requests, Hang::Asleep, Hang::Link, Hang::Fuse}) {
            Rig r;
            r.m.hang = h;
            OK(!r.on(WF));
            r.m.hang = Hang::None;
            OK(r.on(WF) && r.m.rest_seen_us >= 50'000 && r.m.rest_seen_us < 60'000);
        }
    }
    {   // The caller's longer rest, once.
        Rig r;
        OK(r.on(WF));
        r.p.rest_longer();
        r.m.need_rest_us = 500'000;
        OK(r.on(BT) && r.off(BT) && r.off(WF));
        OK(r.on(WF) && r.m.rest_seen_us >= 500'000 && r.m.rest_seen_us < 520'000);
        r.m.need_rest_us = 50'000;
        OK(r.off(WF) && r.on(WF) && r.m.rest_seen_us < 60'000);
    }
    {   // A new object doesn't know when the supplies went off.
        Rig r;
        OK(r.on(WF) && r.off(WF));
        P another(r.m);
        OK(another.switch_on(BT));
        r.m.check_on(true, false);
    }
}

// -------------------------------------------------------- a thread that waits

static void away(Radio first, bool clocks) {
    u64 most;
    {
        Rig r;
        r.both(); OK(r.off(first));
        most = clocks ? r.m.clocks : r.m.pauses;
    }
    OK(most > 50);
    for (u64 n = 1; n <= most; ++n) {
        Rig r;
        (clocks ? r.m.away_at_clock : r.m.away_at_pause) = n;
        OK(r.on(first) && r.on(first == BT ? WF : BT));
        r.expect(true, true);
        OK(r.off(first));
        r.expect(first == WF, first == BT);
        OK(r.off(first == BT ? WF : BT));
    }
}

// --------------------------------- two radios that come and go independently

// Each radio does the steps that the layer above does. All orders in which the
// steps of the two can mix are tried. After each one the note and the settings
// must fit.
static bool step(Rig& r, Radio radio, int n) {
    const u32 bit_ = radio == BT ? 5 : 6;
    switch (n) {
    case 0: return r.p.switch_on(radio);
    case 1: return r.p.wake(radio);
    case 2: return r.p.bus_clocks(true);
    case 3: return r.p.clock_vote(bit_, true) && r.p.bus_clocks(false);
    case 4: r.p.release(radio); return r.p.wake(radio) && r.p.clock_vote(bit_, false);
    default: return r.p.switch_off(radio);
    }
}
static void mixed() {
    constexpr int kSteps = 6;
    int orders = 0;
    for (u32 order = 0; order < 1u << (2 * kSteps); ++order) {
        if (__builtin_popcount(order) != kSteps) continue;
        ++orders;
        Rig r(order);
        r.m.firmware_locks = order & 1;
        int at[2] = {0, 0};
        for (int i = 0; i < 2 * kSteps; ++i) {
            const int k = order >> i & 1;
            r.m.begin();
            NEED(step(r, k ? WF : BT, at[k]), "order %x: step %d of radio %d, line %s", order, at[k], k, r.m.lines.empty() ? "" : r.m.lines.back().c_str());
            ++at[k];
            const bool on[2] = {at[0] > 0 && at[0] < kSteps, at[1] > 0 && at[1] < kSteps};
            r.expect(on[0], on[1]);
            if (!on[0] && !on[1]) continue;
            const bool used = at[0] == 3 || at[1] == 3;
            OK(used ? r.m.plls_on() : r.m.plls_off());
            OK(r.m.chip_clock() == (at[0] == 4 || at[1] == 4));
        }
    }
    OK(orders == 924);
}

// ----------------------------------------------------------------------------

struct Group { const char* name; void (*run)(); };
static const Group groups[] = {
    {"rounds", rounds}, {"inherited", inherited}, {"voltages", voltages}, {"refusals", refusals},
    {"busy_power_chip", busy_power_chip}, {"endless_waits", endless_waits},
    {"second_radio_fails", second_radio_fails}, {"other_chips", other_chips}, {"locks", locks},
    {"plls", plls}, {"votes", votes}, {"wake_requests", wake_requests}, {"pauses", pauses},
    {"away_pauses_bt", [] { away(BT, false); }}, {"away_pauses_wifi", [] { away(WF, false); }},
    {"away_looks_bt", [] { away(BT, true); }}, {"away_looks_wifi", [] { away(WF, true); }},
    {"mixed", mixed},
};

int main(int n, char** arg) {
    if (n == 2 && !strcmp(arg[1], "--list")) {
        for (const auto& g : groups) puts(g.name);
        return 0;
    }
    int ran = 0;
    for (const auto& g : groups) {
        bool wanted = n < 2;
        for (int i = 1; i < n; ++i) wanted |= !strcmp(arg[i], g.name);
        if (!wanted) continue;
        g_case = g.name;
        g.run();
        printf("ok   %s\n", g.name);
        ++ran;
    }
    return ran ? 0 : 2;
}
