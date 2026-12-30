// SPDX-License-Identifier: MIT
//
// Test of mt6359_plug.hpp against a model of the detection that is written from
// audio-jack-SPEC.md alone. Argument: which share of the random patterns to run,
// "k/n"; without it all of them.
#include "mt6359_plug.hpp"
#include "mt6359_check.hpp"

#include <cstring>
#include <deque>
#include <memory>

using namespace malum::mt6359_plug;

namespace {

struct Row {
    uint16_t address, bits, value;
    bool whole, setting, counts;
};
// Section 2.1 and 2.2. `value` only for settings.
const Row rows[] = {
    {0x24E2, 0x0001, 0x0001, false, true, false}, {0x2528, 0x3074, 0x3004, false, true, true},
    {0x252C, 0x188F, 0x008F, false, true, true},  {0x252E, 0xFFFF, 0x0000, true, true, false},
    {0x2530, 0x0004, 0x0004, false, true, false}, {0x2532, 0x0103, 0x0103, false, true, true},
    {0x268C, 0xFFFF, 0x0067, true, true, true},   {0x268E, 0xFFFF, 0x04FF, true, true, false},
    {0x2690, 0xFFFF, 0x04FF, true, true, false},  {0x2692, 0xFFFF, 0x81F0, true, true, false},
    {0x2694, 0xFFFF, 0x0041, true, true, false},  {0x2698, 0xFFFF, 0x0800, true, true, false},
    {0x269A, 0xFFFF, 0x0800, true, true, false},  {0x269E, 0xFFFF, 0x0020, true, true, false},
    {0x26A0, 0xFFFF, 0x0044, true, true, false},  {0x26A4, 0xF0FF, 0x5035, false, true, false},
    {0x26A6, 0xFFFF, 0x000E, true, true, false},  {0x26AC, 0x7000, 0x1000, false, true, true},
    {0x26AE, 0xFFFF, 0x0027, true, true, false},  {0x26B0, 0xFFFF, 0x0100, true, true, false},
    {0x2320, 0x0002, 0, false, false, false},     {0x2334, 0xFFFF, 0, true, false, false},
    {0x268A, 0x1443, 0, false, false, false},
};
const Row *row_of(uint16_t address) {
    for (const Row &row : rows)
        if (row.address == address) return &row;
    return nullptr;
}

enum class Kind { as_seen, forgiving, stuck, blind_for_good, settings_lost };
const Kind kinds[] = {Kind::as_seen, Kind::forgiving, Kind::stuck, Kind::blind_for_good, Kind::settings_lost};

struct Move {
    uint64_t when;
    bool in;
};

struct Model {
    static constexpr int size = 0x2700;
    uint16_t reg[size]{};
    uint16_t before[size]{};
    Kind kind;
    uint64_t now = 1000000;
    uint64_t steady_us = 10000; // how long the contact has to rest
    uint64_t first_us = 250000; // from "on" to the first answer

    // The world
    bool plug = false;
    uint64_t moved_at = 0;
    std::deque<Move> moves;
    uint32_t plug_at_access = 0; // moves the plug in at this access
    bool plug_at_access_in = true;

    // The detection
    bool contact_in = false; // what bits 1:0 say
    bool kept_in = false;    // what bits 7:6 say
    bool waiting = false;    // bit 2 of 0x26AC
    bool kind_waiting = false;
    bool blind = false;
    uint64_t on_at = 0;
    uint64_t ack_at = 0;
    uint64_t machine_reset_at = 0, machine_free_at = 0;
    bool machine_held_long = false;
    uint32_t set_ups = 0;
    uint64_t closest_set_ups = ~0ull;

    // Faults
    enum class Fault {
        none,
        write_once,
        write_twice,
        write_from,
        write_lost,
        read_once,
        read_from,
        read_ones,
        read_zero
    };
    Fault fault = Fault::none;
    uint32_t fault_at = 0;
    bool faulted = false;
    bool odd = false;
    uint32_t writes = 0, reads = 0, accesses = 0, stop_at = ~0u, writes_after_stop = 0;
    uint64_t waited = 0;
    uint32_t repairs_in_a_row = 0;
    uint32_t notes = 0, notes_given_up = 0, notes_plug = 0, notes_differ = 0, notes_other = 0,
             notes_again = 0;

    // What the chip showed when it was last looked at
    bool shown_contact = false, shown_kept = false, shown_waiting = false;

    explicit Model(Kind k, uint32_t seed) : kind(k) {
        Random random(seed);
        for (int a = 0; a < size; a += 2)
            reg[a] = static_cast<uint16_t>(random.next());
        std::memcpy(before, reg, sizeof reg);
        blind = true; // nothing is set up yet
        waiting = random.below(2) != 0;
        kind_waiting = random.below(2) != 0;
    }

    bool on() const { return reg[0x268A] & 0x40; }
    bool configured() const {
        for (const Row &row : rows)
            if (row.setting && (reg[row.address] & row.bits) != row.value) return false;
        return (reg[0x268A] & 0x1403) == 0 && !(reg[0x2320] & 2) && !(reg[0x26AC] & 0x0500);
    }
    // One moment of the detection.
    void live() {
        if (!on() || !deaf_known()) return;
        if (now - on_at < first_us || now - moved_at < steady_us) return;
        if (kind == Kind::blind_for_good && set_ups >= 1) {
            if (plug) waiting = true; // the only sign
            return;
        }
        if (blind) return;
        contact_in = plug;
        if (plug && !kept_in) {
            kept_in = true;
            waiting = true;
        }
        if (!plug && kept_in && !waiting && kind == Kind::forgiving) kept_in = false;
    }
    bool config_good = false; // worked out at each write
    uint64_t lost_at = 0;     // a setting changed by itself: accepted for 60 ms (section 4)
    bool deaf_known() const { return config_good; }
    void advance(uint64_t us) {
        const uint64_t end = now + us;
        for (;;) {
            // Every point where the contact becomes steady is a moment.
            uint64_t next = end;
            if (!moves.empty() && moves.front().when < next) next = moves.front().when;
            const uint64_t steady = moved_at + steady_us, first = on_at + first_us;
            if (steady > now && steady < next) next = steady;
            if (first > now && first < next) next = first;
            now = next > now ? next : now;
            live();
            if (!moves.empty() && moves.front().when <= now) {
                if (plug != moves.front().in) {
                    plug = moves.front().in;
                    moved_at = now;
                }
                moves.pop_front();
                continue;
            }
            if (now >= end) break;
        }
    }
    void access() {
        if (++accesses == plug_at_access) {
            plug = plug_at_access_in;
            moved_at = now;
        }
        advance(5);
        if (kind != Kind::stuck && (reg[0x26AC] & 0x0400) && now - ack_at >= 200 && !on())
            waiting = kept_in = contact_in = false;
        if ((reg[0x26AC] & 0x0100) && now - ack_at >= 200) kind_waiting = false;
    }
    uint16_t value_of(uint16_t address) const {
        if (address == 0x26BC) {
            unsigned low = kept_in ? 0x00 : 0xFC;
            low |= contact_in ? 1 : 3;
            return static_cast<uint16_t>((contact_in || kept_in ? 0x2000 : 0) | low);
        }
        if (address == 0x26AC)
            return static_cast<uint16_t>((reg[address] & ~5) | (waiting ? 4 : 0) | (kind_waiting ? 1 : 0));
        return reg[address];
    }

    bool read(uint16_t address, uint16_t &value) {
        REQUIRE(address == 0x26BC || row_of(address), "unknown register", "read of 0x%04X", address);
        REQUIRE(address != 0x2334, "unknown register", "read of the latched interrupts");
        access();
        ++reads;
        if (address == 0x26BC) shown_contact = contact_in, shown_kept = kept_in, shown_waiting = waiting;
        if (address == 0x26AC) shown_waiting = shown_waiting || waiting;
        value = value_of(address);
        // Resets and settings read otherwise while the detection is off.
        if (odd && !on() && address != 0x26AC && address != 0x26BC)
            value = address == 0x2320   ? value | 2
                    : address == 0x268A ? value | 0x1403
                                        : static_cast<uint16_t>(~value);
        if ((fault == Fault::read_once && reads == fault_at) ||
            (fault == Fault::read_from && reads >= fault_at)) {
            faulted = true;
            return false;
        }
        if (reads == fault_at && fault == Fault::read_ones) faulted = true, value = 0xFFFF;
        if (reads == fault_at && fault == Fault::read_zero) faulted = true, value = 0;
        return true;
    }

    bool change(uint16_t address, uint16_t mask, uint16_t value) {
        access();
        ++writes;
        REQUIRE(writes < 100000000, "no end", "too many writes");
        if (writes >= stop_at) {
            // Only taking an acknowledgement back may still happen.
            ++writes_after_stop;
            REQUIRE(address == 0x26AC && value == 0 && writes_after_stop <= 8, "write after stopping()",
                    "0x%04X", address);
        }
        const Row *row = row_of(address);
        REQUIRE(row != nullptr, "unknown register", "write to 0x%04X", address);
        REQUIRE((value & ~mask) == 0, "value outside of the mask", "0x%04X", address);
        REQUIRE(!(address == 0x2528 && (mask & 1)), "J5 microphone supply", "mask 0x%04X", mask);
        if (address == 0x2334)
            REQUIRE(mask == 0xFFFF && value == 0x0060, "interrupts of others", "0x%04X", value);
        if (row->whole) REQUIRE(mask == 0xFFFF, "must be written whole", "0x%04X", address);
        const uint16_t allowed = address == 0x26AC ? 0x7500 : row->bits;
        REQUIRE((mask & ~allowed) == 0, "bits of others", "0x%04X mask 0x%04X", address, mask);
        if (row->setting && (mask & row->bits)) {
            REQUIRE((value & row->bits) == (row->value & mask & row->bits), "wrong setting",
                    "0x%04X = 0x%04X", address, value);
            REQUIRE(!on(), "3 setting while on", "0x%04X", address);
            REQUIRE(!(reg[0x2320] & 2), "3 setting before the end of the reset", "0x%04X", address);
        }
        if (address == 0x268A) {
            REQUIRE((value & 0x1401) == 0, "detection of others switched on", "0x%04X", value);
            // The state machine's reset has its times.
            if (reg[address] & 2) {
                if (machine_reset_at != 0)
                    REQUIRE((mask == 2 && value == 2) || now - machine_reset_at >= 2000, "3 reset 2 ms",
                            "too short");
            } else if (machine_free_at != 0 && (value & 0x40))
                REQUIRE(now - machine_free_at >= 1000, "3 reset over for 1 ms", "too short");
        }
        if (address == 0x26AC && (value & 0x0500)) REQUIRE(!on(), "3 acknowledge while on", "0x%04X", value);
        if (address == 0x26AC && (mask & 0x0500) && !(value & 0x0500) && (reg[address] & 0x0500) &&
            !faulted && ack_at)
            REQUIRE((!waiting && !kind_waiting) || now - ack_at >= 1000, "3 acknowledge taken back too early",
                    " ");
        if (address == 0x2334 && !faulted) REQUIRE(!waiting, "3 interrupts before the acknowledgement", " ");

        const bool hit = writes == fault_at || (fault == Fault::write_twice && writes == fault_at + 1) ||
                         (fault == Fault::write_from && writes >= fault_at);
        if (hit && fault != Fault::none && fault < Fault::read_once) {
            faulted = true;
            return fault == Fault::write_lost;
        }

        const uint16_t old = reg[address];
        const uint16_t next = static_cast<uint16_t>((old & ~mask) | value);
        if (address == 0x2334) return true; // clears latched bits, keeps nothing
        reg[address] = next;
        if (address == 0x2320 && (next & 2) && kind == Kind::settings_lost)
            for (const Row &r : rows)
                if (r.setting)
                    reg[r.address] = static_cast<uint16_t>((reg[r.address] & ~r.bits) | (~r.value & r.bits));
        if (address == 0x26AC && (next & 0x0400) && !(old & 0x0400)) {
            ack_at = now;
            if (on() && waiting && kind != Kind::stuck) { // point 2 of 2.3
                kept_in = contact_in = false;
                waiting = kind != Kind::forgiving;
                blind = kind != Kind::forgiving;
            }
        }
        config_good = configured();
        if (address == 0x268A) {
            if ((mask & 2) && (next & 2)) machine_reset_at = now;
            if (!(next & 2) && (old & 2)) machine_free_at = now;
            if ((next & 0x40) && !(old & 0x40)) {
                REQUIRE(!waiting && !kind_waiting, "3 on while a change waits", " ");
                REQUIRE((next & 2) == 0 && machine_reset_at != 0, "3 on without a reset",
                        "fault %d at %u, reg 0x%04X", int(fault), fault_at, next);
                if (!faulted) REQUIRE(config_good, "3 on without all settings", " ");
                blind = false;
                if (set_ups++ != 0 && now - on_at < closest_set_ups) closest_set_ups = now - on_at;
                on_at = now;
                kept_in = contact_in = false;
            }
        }
        return true;
    }
    void wait_us(uint32_t us) {
        waited += us;
        advance(us);
    }
    bool stopping() const { return writes + 1 >= stop_at; }
    void note(What what, uint16_t, uint16_t) {
        ++notes;
        notes_given_up += what == What::given_up;
        repairs_in_a_row += what == What::set_up_again;
        if (what == What::given_up)
            REQUIRE(repairs_in_a_row == 6, "J6 given up too early", "%u repairs", repairs_in_a_row);
        notes_plug += what == What::waits_for_plug;
        notes_differ += what == What::reads_differently;
        notes_other += what == What::other_setting;
        notes_again += what == What::set_up_again;
    }
};

struct Bench {
    Model chip;
    Plug<Model> code{chip};
    Bench(Kind kind, uint32_t seed) : chip(kind, seed) {}

    void judge(Result result) {
        REQUIRE(result == code.last(), "last()", " ");
        const bool settled_plug = chip.plug && chip.now - chip.moved_at > chip.steady_us + 15000 &&
                                  !(chip.lost_at != 0 && chip.now - chip.lost_at < 65000);
        if (result != Result::not_clear) chip.repairs_in_a_row = 0;
        if (result == Result::empty) {
            REQUIRE(!chip.shown_contact && !chip.shown_waiting, "J1 empty with a plug that shows", "kind %d",
                    int(chip.kind));
            REQUIRE(!settled_plug, "J1 empty with a plug", "kind %d, in for %llu us", int(chip.kind),
                    (unsigned long long)(chip.now - chip.moved_at));
        }
        if (result == Result::plugged) {
            REQUIRE(chip.shown_contact && chip.shown_kept, "J2 plugged without both", " ");
            REQUIRE(chip.now - chip.on_at >= 300000, "J3 answer too early", " ");
        }
        if (result == Result::empty) REQUIRE(chip.now - chip.on_at >= 300000, "J3 answer too early", " ");
        // J4
        if (chip.shown_contact) REQUIRE(result != Result::empty, "J4 plug not believed", " ");
        if (chip.fault != Model::Fault::write_from)
            REQUIRE((chip.reg[0x26AC] & 0x0500) == 0 || chip.ack_at == 0, "acknowledge bits stand", " ");
    }
    bool arrange() {
        const uint32_t reads = chip.reads;
        const bool good = code.arrange();
        REQUIRE(chip.reads > reads || !good, "arrange does nothing", " ");
        REQUIRE(code.last() == Result::not_clear, "answer before a start", " ");
        const uint32_t w = chip.writes;
        REQUIRE(code.glance() == Result::not_clear, "answer before a start", " ");
        REQUIRE(chip.writes == w, "glance writes", " ");
        return good;
    }
    Result start(bool speakers) {
        chip.repairs_in_a_row = 0;
        const uint64_t t = chip.now;
        const Result r = code.at_start(speakers);
        REQUIRE(chip.now - t <= 320000, "time of a start", "%llu us", (unsigned long long)(chip.now - t));
        judge(r);
        return r;
    }
    Result tick() {
        const uint32_t w = chip.writes, r = chip.reads;
        const uint64_t t = chip.waited;
        const Result result = code.tick();
        if (chip.writes == w) {
            REQUIRE(chip.reads - r <= 3 || chip.faulted || chip.stop_at != ~0u, "tick: reads", "%u",
                    chip.reads - r);
            REQUIRE(chip.waited == t, "tick: waits", " ");
        } else {
            REQUIRE(chip.waited - t <= 6000, "repair: waits", "%llu us",
                    (unsigned long long)(chip.waited - t));
            REQUIRE(result == Result::not_clear, "J1 answer during a repair", " ");
        }
        judge(result);
        chip.advance(10000 - 20);
        return result;
    }
    Result ticks(int count) {
        Result result = Result::not_clear;
        for (int i = 0; i < count; ++i)
            result = tick();
        return result;
    }
    void plug(bool in) {
        if (chip.plug != in) chip.moved_at = chip.now;
        chip.plug = in;
    }
    Result truth() const { return chip.plug ? Result::plugged : Result::empty; }
    void foreign() {
        for (int a = 0; a < Model::size; a += 2) {
            const Row *row = row_of(static_cast<uint16_t>(a));
            uint16_t ours = row ? row->bits : 0;
            if (a == 0x26AC) ours = 0x7500;
            REQUIRE(((chip.before[a] ^ chip.reg[a]) & ~ours) == 0, "bits of others changed", "0x%04X", a);
        }
    }
};

void decisions() {
    current_case = "all values";
    for (uint32_t answer = 0; answer < 65536; ++answer)
        for (uint16_t confirm :
             {uint16_t{0}, uint16_t{4}, uint16_t{0x1000}, uint16_t{0xFFFB}, uint16_t{0xFFFF}})
            for (bool back : {false, true}) {
                Result want = Result::not_clear;
                if (back && answer != 0xFFFF) {
                    if (answer % 256 == 255 && !(confirm & 4)) want = Result::empty;
                    if (answer % 256 < 64 && answer % 4 != 3) want = Result::plugged;
                }
                REQUIRE(decide(static_cast<uint16_t>(answer), confirm, back) == want, "rule of 2.3",
                        "0x%04X 0x%04X %d", answer, confirm, back);
            }
    AT_COMPILE_TIME(decide(0x00FF, 0x1000, true) == Result::empty);
    AT_COMPILE_TIME(decide(0x2001, 0x1004, true) == Result::plugged);
    AT_COMPILE_TIME(decide(0x2003, 0x1004, true) == Result::not_clear);
}

void plain_story() {
    current_case = "plain story";
    for (Kind kind : {Kind::as_seen, Kind::forgiving, Kind::settings_lost})
        for (uint32_t seed = 1; seed <= 50; ++seed) {
            Bench b(kind, seed);
            REQUIRE(b.arrange(), "arrange fails", "seed %u", seed);
            REQUIRE(b.start(true) == Result::empty, "empty at a start", "kind %d", int(kind));
            REQUIRE(b.chip.notes_plug == 1, "note", "waits for a plug");
            REQUIRE(b.ticks(50) == Result::empty, "stays empty", " ");
            for (int round = 0; round < 3; ++round) {
                b.plug(true);
                b.chip.advance(b.chip.steady_us);
                REQUIRE(b.tick() == Result::plugged, "J4 plug at the first look", " ");
                REQUIRE(b.ticks(100) == Result::plugged, "stays plugged", " ");
                const uint32_t w = b.chip.writes;
                REQUIRE(b.code.at_start(false) == Result::plugged && b.chip.writes == w,
                        "headphones: start without a write", " ");
                b.plug(false);
                REQUIRE(b.ticks(45) == Result::empty, "empty after 0.45 s", "kind %d", int(kind));
                REQUIRE(b.code.raw().answer == 0x00FF && b.code.raw().repairs == 0, "raw()", " ");
            }
            REQUIRE(b.code.glance() == Result::empty, "glance", " ");
            // A start for the speakers is a new set-up, also when all looks well.
            const uint32_t before = b.chip.set_ups;
            b.start(true);
            REQUIRE(b.chip.set_ups == before + 1, "start for speakers skips the set-up", " ");
            // Headphones only, empty: a new set-up too.
            b.start(false);
            REQUIRE(b.chip.set_ups == before + 2, "start without a plug skips the set-up", " ");
            b.foreign();
        }
}

// The five looks: a plug whose contact shows between the first and the last.
void looks_at_a_start() {
    current_case = "plug shows between the looks of a start";
    for (uint64_t at = 302000; at <= 309000; at += 100) {
        Bench b(Kind::as_seen, 3);
        REQUIRE(b.arrange(), "arrange fails", " ");
        b.chip.steady_us = 100;
        b.chip.moves.push_back({b.chip.now + at, true});
        const Result r = b.start(true);
        const uint64_t shown = b.chip.moved_at + 100;
        if (b.chip.plug && shown + 1100 < b.chip.now)
            REQUIRE(r != Result::empty, "one look is not enough for empty", "at %llu",
                    (unsigned long long)at);
        if (r == Result::empty)
            REQUIRE(b.chip.now - b.chip.on_at >= 304000, "five looks", "%llu",
                    (unsigned long long)(b.chip.now - b.chip.on_at));
    }
}

void plug_at_each_point() {
    current_case = "plug at each point";
    for (Kind kind : kinds)
        for (bool in_first : {false, true})
            for (uint32_t at = 1; at <= 420; ++at) {
                Bench b(kind, 7);
                b.chip.steady_us = at % 3 * 3000;
                b.chip.first_us = at % 2 ? 250000 : 1000;
                b.plug(in_first);
                b.arrange();
                b.chip.accesses = 0;
                b.chip.plug_at_access = at;
                b.chip.plug_at_access_in = !in_first;
                b.start(true);
                b.ticks(60);
                b.chip.reg[0x2532] ^= 2; // forces a repair
                b.chip.config_good = false;
                b.chip.lost_at = b.chip.now;
                b.ticks(150);
                if (kind != Kind::stuck && kind != Kind::blind_for_good)
                    REQUIRE(b.tick() == b.truth(), "right in the end", "kind %d point %u", int(kind), at);
                b.foreign();
            }
    current_case = "plug at each millisecond";
    for (Kind kind : kinds)
        for (uint32_t ms = 0; ms < 420; ++ms) {
            Bench b(kind, 8);
            b.arrange();
            b.chip.moves.push_back({b.chip.now + ms * 1000, true});
            b.start(true);
            b.ticks(120);
            if (kind != Kind::stuck && kind != Kind::blind_for_good)
                REQUIRE(b.tick() == Result::plugged, "right in the end", "kind %d ms %u", int(kind), ms);
        }
}

void useless_repairs() {
    current_case = "repairs without effect";
    for (Kind kind : {Kind::stuck, Kind::blind_for_good}) {
        Bench b(kind, 9);
        b.chip.waiting = b.chip.kind_waiting = false;
        REQUIRE(b.arrange(), "arrange fails", " ");
        REQUIRE(b.start(true) == Result::empty, "empty at a start", " ");
        b.plug(true);
        b.chip.kept_in = b.chip.contact_in = false;
        uint32_t last_again = 0;
        uint64_t again_at[8] = {};
        for (int i = 0; i < 1500; ++i) {
            if (i == 20) b.plug(kind == Kind::blind_for_good); // "stuck" shows itself when the plug goes
            b.tick();
            if (b.chip.notes_again != last_again && last_again < 8) again_at[last_again++] = b.chip.now;
        }
        REQUIRE(b.chip.notes_again == 6 && b.chip.notes_given_up == 1, "J6 six repairs", "%u, given up %u",
                b.chip.notes_again, b.chip.notes_given_up);
        for (int i = 1; i < 6; ++i) {
            const uint64_t gap = again_at[i] - again_at[i - 1];
            const uint64_t least = i == 1 ? 500000 : 1300000;
            REQUIRE(gap >= least && gap <= least + 60000, "4 time between repairs", "%d: %llu us", i,
                    (unsigned long long)gap);
        }
        const uint32_t w = b.chip.writes, r = b.chip.reads;
        REQUIRE(b.ticks(50) == Result::not_clear && b.chip.writes == w && b.chip.reads == r, "J6 given up",
                " ");
        REQUIRE(b.code.glance() == Result::not_clear, "J6 given up", "glance");
        b.start(true);
        REQUIRE(b.chip.writes > w, "J6 the next start tries again", " ");
        b.ticks(200);
        REQUIRE(b.chip.notes_again > 6, "J6 the next start tries again", "repairs");
    }
}

void bouncing() {
    current_case = "bouncing contact";
    for (uint32_t seed = 1; seed <= 20; ++seed) {
        Bench b(Kind::as_seen, seed);
        b.chip.steady_us = seed * 700;
        REQUIRE(b.arrange() && b.start(true) == Result::empty, "arrange fails", " ");
        b.chip.closest_set_ups = ~0ull;
        for (int i = 0; i < 1000; ++i)
            b.chip.moves.push_back({b.chip.now + 1000 + i * 10000ull + (i * 37 % 5) * 1000, i % 2 == 0});
        const uint32_t first = b.chip.set_ups;
        b.ticks(1010);
        REQUIRE(b.chip.closest_set_ups >= 350000, "more than one repair per period", "%llu us",
                (unsigned long long)b.chip.closest_set_ups);
        REQUIRE(b.chip.set_ups - first <= 29, "more than one repair per period", "%u",
                b.chip.set_ups - first);
        b.ticks(300);
        REQUIRE(b.tick() == b.truth() || b.chip.notes_given_up, "right after bouncing", "seed %u", seed);
    }
}

// Runs until the last movement is over and looks whether the answer comes in time.
// 0.5 s when the detection was in order at the last movement; if it came while
// a repair settled, its answer has to wait for the times of section 4.
// Section 7, answer 1: 3 s are the most.
struct Tally {
    uint32_t in_order = 0, later = 0, given_up = 0;
};
void settle_pattern(Bench &b, Tally &tally) {
    while (!b.chip.moves.empty()) {
        const uint64_t last = b.chip.moves.back().when;
        if (last - b.chip.now > 10000 || last < b.chip.now) {
            b.tick();
            continue;
        }
        break;
    }
    const bool idle = b.chip.now - b.chip.on_at > 320000 && b.code.raw().repairs == 0;
    const uint32_t gone = b.chip.notes_given_up;
    b.tick();
    // A repair may just have begun, and the movement come right after it.
    const bool order = idle && (b.chip.on_at > b.chip.moved_at || b.chip.moved_at - b.chip.on_at > 310000);
    b.ticks(order ? 48 : 298);
    if (b.chip.notes_given_up != gone || (b.chip.notes_given_up != 0 && b.code.last() == Result::not_clear)) {
        REQUIRE(!order, "right after the last movement", "too late");
        ++tally.given_up;
        b.start(true);
        b.chip.notes_given_up = 0;
        return;
    }
    const Result end = b.tick();
    REQUIRE(end == b.truth(), "right after the last movement",
            "order %d, says %d, 0x%04X, plug %d, moved %llu, on %llu, now %llu, repairs %u, steady %llu",
            order, int(end), b.code.raw().answer, b.chip.plug, (unsigned long long)b.chip.moved_at,
            (unsigned long long)b.chip.on_at, (unsigned long long)b.chip.now, b.code.raw().repairs,
            (unsigned long long)b.chip.steady_us);
    ++(order ? tally.in_order : tally.later);
}

void every_distance() {
    current_case = "20 times in and out, every distance";
    Tally tally;
    for (uint64_t ms = 1; ms <= 2000; ++ms) {
        Bench b(Kind::as_seen, static_cast<uint32_t>(ms));
        REQUIRE(b.arrange() && b.start(true) == Result::empty, "arrange fails", " ");
        for (uint64_t i = 1; i <= 40; ++i)
            b.chip.moves.push_back({b.chip.now + i * ms * 1000, i % 2 == 1});
        settle_pattern(b, tally);
        b.foreign();
    }
    std::printf("plug: distances: in order %u, during a repair %u, given up %u\n", tally.in_order,
                tally.later, tally.given_up);
}

void random_patterns(uint32_t part, uint32_t parts) {
    current_case = "random patterns";
    Tally tally;
    Random random(4711 + part);
    std::unique_ptr<Bench> b;
    for (uint32_t i = 0; i < 100000 / parts; ++i) {
        if (i % 100 == 0) {
            b = std::make_unique<Bench>(Kind::as_seen, random.next());
            b->chip.steady_us = random.below(20) * 1000;
            b->chip.first_us = random.below(290) * 1000;
            REQUIRE(b->arrange(), "arrange fails", " ");
            b->start(true);
        }
        uint64_t when = b->chip.now;
        const uint32_t count = 1 + random.below(5);
        bool in = b->chip.plug;
        for (uint32_t k = 0; k < count; ++k) {
            // Evenly over the sizes from 1 ms to 2 s.
            const uint32_t top = 1u << (1 + random.below(11));
            const uint32_t ms = 1 + random.below(top < 2000 ? top : 2000);
            when += ms * 1000ull + random.below(1000);
            in = !in;
            b->chip.moves.push_back({when, in});
        }
        settle_pattern(*b, tally);
        if (random.below(10) == 0) b->start(random.below(2) != 0);
    }
    std::printf("plug: patterns %u/%u: in order %u, during a repair %u, given up %u\n", part + 1, parts,
                tally.in_order, tally.later, tally.given_up);
    REQUIRE(tally.given_up * 1000 < tally.in_order + tally.later, "given up too often", "%u", tally.given_up);
}

void faults() {
    current_case = "each write or read fails";
    using F = Model::Fault;
    for (Kind kind : {Kind::as_seen, Kind::settings_lost})
        for (F fault : {F::write_once, F::write_twice, F::write_from, F::write_lost, F::read_once,
                        F::read_from, F::read_ones, F::read_zero})
            for (int plug = 0; plug < 3; ++plug) // out, in, goes in and out during play
                for (uint32_t at = 1; at < 1000; ++at) {
                    Bench b(kind, 11);
                    b.plug(plug == 1);
                    Model &c = b.chip;
                    if (at % 2) REQUIRE(b.arrange(), "arrange fails", " ");
                    c.writes = c.reads = 0;
                    c.fault = fault;
                    c.fault_at = at;
                    const Result first = b.start(true);
                    if (fault == F::write_once && at % 2)
                        REQUIRE(first == b.truth(), "no second try", "write %u", at);
                    b.ticks(10);
                    if (plug == 2) b.plug(true);
                    b.ticks(30);
                    if (plug == 2) b.plug(false);
                    b.ticks(100);
                    const bool hit = c.faulted;
                    if (fault != F::write_from && fault != F::read_from)
                        REQUIRE(b.ticks(60) == b.truth(), "not right again after one fault",
                                "fault %d at %u plug %d", int(fault), at, plug);
                    c.fault = F::none;
                    c.faulted = false;
                    REQUIRE(b.start(true) == b.truth(), "start after a fault", "fault %d at %u", int(fault),
                            at);
                    b.foreign();
                    if (!hit) break;
                    if (at > 200) at += 6;
                }
    current_case = "the waiting change can't be read";
    // Blind with a plug in: one reading of 0x26AC as 0 must not make it "empty".
    for (F fault : {F::read_zero, F::read_ones, F::read_once})
        for (uint32_t at = 1; at <= 60; ++at) {
            Bench b(Kind::blind_for_good, 12);
            b.chip.waiting = false;
            REQUIRE(b.arrange() && b.start(true) == Result::empty, "arrange fails", " ");
            b.plug(true);
            b.chip.advance(20000);
            b.chip.reads = 0;
            b.chip.fault = fault;
            b.chip.fault_at = at;
            b.ticks(30);
        }
}

void setting_changes() {
    current_case = "a setting changes by itself";
    const struct {
        uint16_t address, bits;
    } parts[] = {{0x268A, 0x1443}, {0x268C, 0xFFFF}, {0x2528, 0x3074},
                 {0x252C, 0x188F}, {0x2532, 0x0103}, {0x26AC, 0x7500}};
    for (const auto &part : parts)
        for (int bit = 0; bit < 16; ++bit) {
            const uint16_t flip = static_cast<uint16_t>(1 << bit);
            for (bool start_for_headphones : {false, true}) {
                Bench b(Kind::as_seen, 13);
                REQUIRE(b.arrange(), "arrange fails", " ");
                b.plug(start_for_headphones);
                const Result usual = start_for_headphones ? Result::plugged : Result::empty;
                REQUIRE(b.start(true) == usual, "start fails", " ");
                b.ticks(3 + bit % 5);
                b.chip.reg[part.address] ^= flip;
                b.chip.config_good = b.chip.configured();
                b.chip.ack_at = 0;
                if (!(part.bits & flip)) {
                    if (part.address == 0x26AC && (flip & 5)) continue;
                    REQUIRE(b.ticks(8) == usual, "bit of others counts", "0x%04X bit %d", part.address, bit);
                    b.chip.reg[part.address] ^= flip;
                    continue;
                }
                if (start_for_headphones) {
                    const uint32_t w = b.chip.writes;
                    b.start(false);
                    REQUIRE(b.chip.writes > w, "reads back: left out at a start", "0x%04X bit %d",
                            part.address, bit);
                } else {
                    REQUIRE(b.ticks(6) == Result::not_clear, "reads back: left out", "0x%04X bit %d",
                            part.address, bit);
                    REQUIRE(b.chip.notes_differ != 0, "note", "reads differently");
                    b.ticks(45);
                }
                REQUIRE(b.tick() == usual, "not repaired", "0x%04X bit %d", part.address, bit);
                b.foreign();
            }
        }
}

// Somebody has reset the chip: 0x00FF with the detection off is no answer.
void idle_chip() {
    current_case = "an idle chip";
    Bench b(Kind::as_seen, 15);
    REQUIRE(b.arrange() && b.start(true) == Result::empty, "arrange fails", " ");
    for (int i = 0; i < 7; ++i) {
        b.ticks(i); // whichever register is next in turn
        REQUIRE(b.code.glance() == Result::empty, "glance", " ");
        b.chip.reg[0x268A] &= static_cast<uint16_t>(~0x1443);
        b.chip.config_good = false;
        const uint32_t w = b.chip.writes;
        REQUIRE(b.code.glance() == Result::not_clear, "idle register taken as empty", " ");
        REQUIRE(b.code.at_start(false) == Result::empty && b.chip.writes > w, "idle register taken as empty",
                "start");
    }
    current_case = "registers read oddly while it is off";
    Bench c(Kind::as_seen, 16);
    c.chip.odd = true;
    REQUIRE(c.arrange(), "judged while off", " ");
    REQUIRE(c.start(true) == Result::empty, "judged while off", "start");
    c.plug(true);
    REQUIRE(c.ticks(5) == Result::plugged, "judged while off", "plug");
    c.plug(false);
    REQUIRE(c.ticks(48) == Result::empty, "judged while off", "repair");
    c.foreign();
}

void stopping() {
    current_case = "stopping() before each write";
    for (uint32_t at = 1; at < 200; ++at) {
        Bench b(Kind::as_seen, 14);
        REQUIRE(b.arrange(), "arrange fails", " ");
        b.chip.writes = 0;
        b.chip.stop_at = at;
        const uint64_t t = b.chip.now;
        b.start(true);
        REQUIRE(b.chip.now - t < 320000, "stopping: no end", " ");
        REQUIRE((b.chip.reg[0x26AC] & 0x0500) == 0, "stopping: acknowledge bits stand", "write %u", at);
        const bool done = b.chip.writes + 1 < at;
        b.ticks(100); // no repair begins
        REQUIRE((b.chip.reg[0x26AC] & 0x0500) == 0, "stopping: acknowledge bits stand", "write %u", at);
        if (done) return;
    }
    REQUIRE(false, "stopping: no end", " ");
}

} // namespace

int main(int argc, char **argv) {
    unsigned part = 0, parts = 1;
    if (argc > 1 && std::sscanf(argv[1], "%u/%u", &part, &parts) != 2) return 2;
    if (part == 0) {
        decisions();
        plain_story();
        looks_at_a_start();
        useless_repairs();
        setting_changes();
        stopping();
        idle_chip();
        bouncing();
        faults();
        plug_at_each_point();
        every_distance();
    }
    random_patterns(part, parts);
    std::printf("plug: all cases pass\n");
}
