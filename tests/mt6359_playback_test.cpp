// SPDX-License-Identifier: MIT
//
// Test of mt6359_playback.hpp against a model of the chip that is written from
// audio-playback-SPEC.md alone. The model looks at the registers after every
// write and knows nothing of the state inside the code under test.
#include "mt6359_playback.hpp"
#include "mt6359_check.hpp"

#include <memory>
#include <vector>

using namespace malum::mt6359_playback;

namespace {

enum class Op { none, take_over, rise, move, go_down, cut };
enum class Way { mask, whole, set, clear, read_only };

struct Row {
    uint16_t address;
    Way way;
    uint16_t bits; // the ones that have a row in section 2
};

const Row rows[] = {
    {0x0032, Way::mask, 0x3FF0},  {0x003C, Way::whole, 0xFFFF}, {0x003E, Way::whole, 0xFFFF},
    {0x0040, Way::mask, 0x00FF},  {0x0088, Way::mask, 0x0E00},  {0x00D8, Way::read_only, 0x0FFF},
    {0x00DA, Way::set, 0x0FFF},   {0x00DC, Way::clear, 0x0FFF}, {0x00DE, Way::read_only, 0x0007},
    {0x00E0, Way::set, 0x0007},   {0x00E2, Way::clear, 0x0007}, {0x07A8, Way::mask, 0x2000},
    {0x1C9A, Way::mask, 0x0001},  {0x1C9E, Way::read_only, 1},  {0x230C, Way::mask, 0x0066},
    {0x2388, Way::mask, 0x0001},  {0x238A, Way::mask, 0x0001},  {0x2394, Way::mask, 0x0003},
    {0x2396, Way::mask, 0x00C5},  {0x239A, Way::whole, 0xFFFF}, {0x239E, Way::mask, 0xFFFF},
    {0x24DE, Way::whole, 0xFFFF}, {0x2536, Way::mask, 0x0003},  {0x2588, Way::whole, 0xFFFF},
    {0x258A, Way::whole, 0xFFFF}, {0x258C, Way::mask, 0xFFFF},  {0x2590, Way::whole, 0xFFFF},
    {0x259A, Way::whole, 0xFFFF}, {0x259C, Way::whole, 0xFFFF}, {0x259E, Way::mask, 0x0380},
    {0x25A0, Way::mask, 0x01C3},  {0x25A2, Way::mask, 0x0011},  {0x25A4, Way::mask, 0x0015},
    {0x2608, Way::whole, 0xFFFF}, {0x260C, Way::whole, 0xFFFF},
};

const Row *row_of(uint16_t address) {
    for (const Row &row : rows)
        if (row.address == address) return &row;
    return nullptr;
}

struct Shared {
    uint16_t address, bits, on;
};
const Shared shared_parts[] = {{0x07A8, 0x2000, 0x2000}, {0x230C, 0x0006, 0},      {0x2388, 0x0001, 0x0001},
                               {0x2396, 0x0085, 0},      {0x2536, 0x0001, 0x0001}, {0x25A2, 0x0010, 0}};

// "On" bits and settings in the state "on", with some more (section 7, answer 3).
struct Odd {
    uint16_t address, bits, on;
};
const Odd odd_reads[] = {
    {0x230C, 0x0066, 0},      {0x238A, 1, 1},           {0x2396, 0x00C5, 0},      {0x239A, 0xFFFF, 0xCBA1},
    {0x239E, 0xFFFF, 0x000F}, {0x24DE, 0xFFFF, 0xC801}, {0x258A, 0xFFFF, 0x7703}, {0x259A, 0xFFFF, 0x0201},
    {0x259C, 0xFFFF, 0x0087}, {0x25A0, 0x0100, 0},      {0x25A2, 0x0011, 1},      {0x25A4, 0x0015, 0x0015},
    {0x2388, 1, 1},           {0x2536, 1, 1},           {0x07A8, 0x2000, 0x2000}, {0x1C9E, 3, 3}};

struct Stopped {}; // thrown to leave an operation in its middle

struct Model {
    static constexpr int size = 0x2700;
    uint16_t reg[size]{};
    uint64_t times[40][16]{}; // when each bit has last changed, by row
    uint64_t (&since(uint16_t address))[16] { return times[row_of(address) - rows]; }
    const uint64_t (&since(uint16_t address) const)[16] { return times[row_of(address) - rows]; }
    uint64_t now = 1000000;
    uint64_t gain_time = 0, pull_time = 0, strength_time = 0, fade_time = 0;
    Op op = Op::none;
    uint32_t ceiling = 31; // loudest index that the present call may reach
    bool recording = false;
    bool first_write_pending = true; // L8
    uint32_t slow = 1;

    // Faults, counted in writes or reads from `arm`.
    enum class Fault {
        none,
        fail_once,
        fail_from,
        arrives_but_fails,
        lost,
        stop_after,
        read_once,
        read_from
    };
    Fault fault = Fault::none;
    uint32_t fault_at = 0, writes = 0, reads = 0;
    bool faulted = false;
    uint16_t stuck = 0;
    bool odd = false; // while off, everything that S 7 doesn't vouch for reads "on"

    // What an operation did.
    uint64_t op_start = 0;
    uint32_t op_writes = 0;
    bool waited_with_power = false;
    std::vector<uint8_t> gains; // values written in this operation

    explicit Model(uint32_t seed) {
        Random random(seed);
        for (int a = 0; a < size; a += 2)
            reg[a] = static_cast<uint16_t>(random.next());
        reg[0x1C9E] = static_cast<uint16_t>((reg[0x1C9E] & ~1) | (reg[0x1C9A] & 1));
    }
    void poke(uint16_t address, uint16_t mask, uint16_t value) {
        reg[address] = static_cast<uint16_t>((reg[address] & ~mask) | value);
        if (address == 0x1C9A) reg[0x1C9E] = static_cast<uint16_t>((reg[0x1C9E] & ~1) | (reg[0x1C9A] & 1));
    }

    // ---- questions about the registers
    bool is(uint16_t address, uint16_t mask, uint16_t value) const { return (reg[address] & mask) == value; }
    bool is_for(uint16_t address, uint16_t mask, uint16_t value, uint64_t us) const {
        if (!is(address, mask, value)) return false;
        for (int bit = 0; bit < 16; ++bit)
            if ((mask >> bit & 1) && now - since(address)[bit] < us) return false;
        return true;
    }
    unsigned left() const { return reg[0x260C] & 31u; }
    unsigned pull() const { return reg[0x258C] >> 12 & 7u; }
    bool supply(uint64_t us) const { return is_for(0x1C9E, 1, 1, us); }
    bool clocks(uint64_t us) const {
        return is_for(0x230C, 0x66, 0, us) && is_for(0x2536, 3, 1, us) && is_for(0x07A8, 0x2000, 0x2000, 0);
    }
    bool digital(uint64_t us) const { return is_for(0x2396, 0xC5, 0, us) && is_for(0x2388, 1, 1, us); }
    bool buffer_dead() const { return is(0x2588, 0x0FFF, 0); }

    struct Loudness {
        unsigned gain;
        bool input, core, open;
    };
    Loudness loudness() const {
        const bool core = !is(0x2588, 0x30, 0);
        // The pull-down matters only for an output that something drives.
        return {31 - (left() < (reg[0x260C] >> 7 & 31u) ? left() : (reg[0x260C] >> 7 & 31u)),
                !is(0x2588, 0x0F00, 0), core, core && pull() != 7};
    }

    // Exempt from 3.2: `cut`, `take_over`, and an operation that has begun to cut.
    bool emergency = false, jumped = false;
    bool cutting() const { return op == Op::cut || op == Op::take_over || emergency; }

    // ---- what the code under test sees
    void wait_us(uint32_t us) {
        if (!buffer_dead()) waited_with_power = true;
        now += uint64_t{us} * slow;
    }
    bool read(uint16_t address, uint16_t &value) {
        const Row *row = row_of(address);
        REQUIRE(row != nullptr, "unknown register", "read of 0x%04X", address);
        REQUIRE(row->way != Way::set && row->way != Way::clear, "set or clear register read", "0x%04X",
                address);
        ++reads;
        if ((fault == Fault::read_once && reads == fault_at) ||
            (fault == Fault::read_from && reads >= fault_at)) {
            faulted = true;
            return false;
        }
        value = reg[address];
        if (odd && buffer_dead()) {
            if (address == 0x258C) value = 0x0000; // the pull-down doesn't show
            for (const Odd &o : odd_reads)
                if (o.address == address) value = static_cast<uint16_t>((value & ~o.bits) | o.on);
        }
        return true;
    }
    bool change(uint16_t address, uint16_t mask, uint16_t value) {
        ++writes;
        REQUIRE(writes < 2000000, "no end", "too many writes");
        const Row *row = row_of(address);
        REQUIRE(row != nullptr, "unknown register", "write to 0x%04X", address);
        REQUIRE(row->way != Way::read_only, "read-only register written", "0x%04X", address);
        REQUIRE((value & ~mask) == 0, "value outside of the mask", "0x%04X", address);
        const bool acts = row->way == Way::set || row->way == Way::clear;
        if (acts || row->way == Way::whole)
            REQUIRE(mask == 0xFFFF, "must be written whole", "0x%04X mask 0x%04X", address, mask);
        if (acts)
            REQUIRE((value & ~row->bits) == 0, "bits of others", "0x%04X value 0x%04X", address, value);
        else
            REQUIRE((mask & ~row->bits) == 0, "bits of others", "0x%04X mask 0x%04X", address, mask);
        REQUIRE(!(address == 0x00DC && (value & 1)), "clock pin cleared", "value 0x%04X", value);

        uint16_t target = address;
        uint16_t result = static_cast<uint16_t>((reg[address] & ~mask) | value);
        if (address == 0x00DA || address == 0x00E0) {
            target = address == 0x00DA ? 0x00D8 : 0x00DE;
            result = reg[target] | value;
        } else if (address == 0x00DC || address == 0x00E2) {
            target = address == 0x00DC ? 0x00D8 : 0x00DE;
            result = static_cast<uint16_t>(reg[target] & ~value);
        }

        // Limits are looked at also for a write that will not arrive.
        ++op_writes;
        limits(address, target, result);
        const bool hit = (fault == Fault::fail_from && writes >= fault_at) || writes == fault_at;
        if (hit && (fault == Fault::fail_once || fault == Fault::fail_from)) {
            faulted = true;
            return false;
        }
        if (address == stuck && stuck != 0) {
            faulted = true;
            return true; // never arrives
        }
        if (hit && fault == Fault::lost) {
            faulted = true;
            return true;
        }
        const Loudness before = loudness();
        const uint16_t old = reg[target];
        if (!faulted) order(target, old, result);
        store(target, result);
        const Loudness after = loudness();
        // Nothing gets louder once a fault has shown. A lost write doesn't show.
        const bool shown = (faulted && fault != Fault::lost) || emergency;
        const bool up = (op == Op::rise || op == Op::move) && !shown;
        if (!up) {
            REQUIRE(after.gain <= before.gain, "louder: gain", "at 0x%04X", address);
            REQUIRE(after.input <= before.input, "louder: input connected", "at 0x%04X", address);
            REQUIRE(after.core <= before.core, "louder: core on", "at 0x%04X", address);
            REQUIRE(after.open <= before.open, "louder: pull-down released", "at 0x%04X", address);
        }
        if (op == Op::cut && !faulted) cut_times();
        if (hit && fault == Fault::arrives_but_fails) {
            faulted = true;
            return false;
        }
        if (hit && fault == Fault::stop_after) throw Stopped{};
        return true;
    }
    void store(uint16_t target, uint16_t result) {
        const uint16_t old = reg[target];
        const uint16_t moved = old ^ result;
        for (int bit = 0; bit < 16; ++bit)
            if (moved >> bit & 1) since(target)[bit] = now;
        reg[target] = result;
        if (target == 0x260C) gain_time = now;
        if (target == 0x258C && (moved & 0x7000)) pull_time = now;
        if (target == 0x258A && (moved & 0x7700)) strength_time = now;
        if (target == 0x259A && (moved & 0xF000)) fade_time = now;
        if (target == 0x1C9A && (moved & 1)) {
            since(0x1C9E)[0] = now;
            reg[0x1C9E] = static_cast<uint16_t>((reg[0x1C9E] & ~1) | (result & 1));
        }
    }

    // ---- section 1, section 2's fixed values, and the bits of recording.
    // Always, also after a fault.
    void limits(uint16_t address, uint16_t target, uint16_t result) {
        if (first_write_pending) {
            REQUIRE(address == 0x260C && result == 0x0F9F, "L8 first write", "0x%04X = 0x%04X", address,
                    result);
            first_write_pending = false;
        }
        if (op == Op::cut && op_writes == 1)
            REQUIRE(address == 0x260C && result == 0x0F9F, "cut: first write", "0x%04X", address);
        if (address == 0x260C) {
            const unsigned l = result & 31u, r = result >> 7 & 31u;
            REQUIRE((result & ~0x0F9F) == 0, "gain: other bits", "0x%04X", result);
            REQUIRE(l == r, "L6 both sides", "0x%04X", result);
            REQUIRE(l >= 9, "L1 too loud", "index %u", l);
            gains.push_back(static_cast<uint8_t>(l));
            if (l == 31 && left() != 30 && !(op == Op::rise && op_writes == 1))
                emergency = true, jumped = jumped || left() < 30; // L7: straight to 31
            if (l != 31) {
                REQUIRE(l >= ceiling, "L2 to L4 permission", "index %u, allowed %u", l, ceiling);
                REQUIRE(l + 1 == left() || l == left() + 1, "L7 step", "%u to %u", left(), l);
                REQUIRE(now - gain_time >= 600, "L7 time", "%llu us", (unsigned long long)(now - gain_time));
            }
        }
        const uint16_t moved = reg[target] ^ result;
        if ((target == 0x2588 || target == 0x258A) && moved) {
            const bool input_only = target == 0x2588 && (moved & ~0x0F00) == 0;
            const bool late_input = !inputs_before_ramp && op == Op::rise && input_only;
            if (!late_input && !cutting())
                REQUIRE(left() >= 30, "L9 index", "0x%04X at index %u", target, left());
            if (!cutting() && !faulted)
                REQUIRE(pull() == 7, "L9 pull-down", "0x%04X at pull-down %u", target, pull());
        }
        if (target == 0x2394) REQUIRE((result & 3) == 0, "L10 test tone", "0x%04X", result);
        if (target == 0x1C9A) REQUIRE(result & 1, "VAUD18 switched off", "0x%04X", result);
        if (target == 0x2588) {
            REQUIRE((result & 0xF000) == 0x3000, "protection bits", "0x%04X", result);
            for (int shift : {8, 10})
                REQUIRE((result >> shift & 3) == 0 || (result >> shift & 3) == 2 || cutting(), "input value",
                        "0x%04X", result);
            REQUIRE((result & 3) == (result >> 2 & 3) || cutting(), "converter supplies", "0x%04X", result);
        }
        if (target == 0x239A) REQUIRE((result | 1) == 0xCBA1, "scrambler settings", "0x%04X", result);
        if (target == 0x24DE) REQUIRE((result | 1) == 0xC801, "pump settings", "0x%04X", result);
        if (target == 0x239E)
            REQUIRE((result & ~0x000B) == 0 || (modulator_prelude && result == 6), "modulator value",
                    "0x%04X", result);
        if (target == 0x258A) REQUIRE((result & 0x8800) == 0, "stage value", "0x%04X", result);
        if (target == 0x259A) REQUIRE((result & 0x01FF) == 0, "loop value", "0x%04X", result);
        if (target == 0x2590 || target == 0x2608) REQUIRE(result == 0, "must be 0", "0x%04X", target);
        if (target == 0x259C) REQUIRE(result == 0 || result == 0x0087, "damping value", "0x%04X", result);
        if (target == 0x003C || target == 0x003E)
            REQUIRE(result == 0x8888, "drive strength", "0x%04X", result);
        if (recording)
            for (const Shared &part : shared_parts)
                if (part.address == target)
                    REQUIRE((moved & part.bits) == 0, "shared bit moved", "0x%04X to 0x%04X", target, result);
    }

    void cut_times() {
        if (op_writes == 1) REQUIRE(left() == 31, "cut: first write", "index %u", left());
        if (op_writes == 2) REQUIRE(is(0x2588, 0x0F00, 0), "cut: second write", "inputs 0x%04X", reg[0x2588]);
        if (op_writes == 6) REQUIRE(is(0x2588, 0x00F0, 0), "cut: six writes", "power 0x%04X", reg[0x2588]);
        if (!is(0x2588, 0x00F0, 0)) REQUIRE(!waited_with_power, "cut: waited", "before the power was gone");
    }

    // ---- section 3, for one register that goes from `was` to `is_now`
    void order(uint16_t a, uint16_t was, uint16_t next) {
        const uint16_t rose = next & ~was, fell = was & ~next;
        const bool held = pull() == 7;
        const bool free_order = cutting(); // exempt from 3.2
        const bool core = !is(0x2588, 0x30, 0);

        // 3.1, pull-down
        const bool dead = buffer_dead();
        if ((a == 0x25A4 && (rose | fell)) || (a == 0x24DE && ((rose | fell) & 1)) ||
            (a == 0x25A0 && ((rose | fell) & 0x100)) || (a == 0x258C && ((rose | fell) & 0x100)))
            REQUIRE(held, "3.1 pull-down first", "0x%04X at %u", a, pull());
        if (a == 0x258C && ((rose | fell) & 0x7000)) {
            const int from = was >> 12 & 7, to = next >> 12 & 7;
            REQUIRE(from - to == 1 || to - from == 1, "3.1 pull-down step", "%d to %d", from, to);
            REQUIRE(now - pull_time >= 100, "3.1 pull-down time", "%d to %d", from, to);
            if (to < from && (op != Op::rise || emergency))
                REQUIRE(dead && is(0x25A4, 0x15, 0) && is(0x24DE, 1, 0) && is(0x25A0, 0x100, 0x100),
                        "3.2 pull-down released too early", "%d to %d", from, to);
            if (to < from && op == Op::rise && !emergency)
                REQUIRE(is(0x2588, 0x0F00, 0x0A00) && left() == ceiling_target,
                        "3.2 pull-down released before the end", "%d to %d", from, to);
        }
        // 3.1, what derives from what
        const bool analog_on = (a == 0x25A4 && rose) || (a == 0x24DE && (rose & 1)) ||
                               (a == 0x25A0 && (fell & 0x100)) || (a == 0x2588 && (rose & 0x0FFF)) ||
                               (a == 0x258A && rose) || (a == 0x25A2 && ((rose & 1) || (fell & 0x10)));
        if (analog_on && !free_order) REQUIRE(supply(240), "3.1 VAUD18 240 us", "0x%04X", a);
        if ((a == 0x25A4 && rose) || (a == 0x25A0 && (fell & 0x100)) || (a == 0x2536 && (rose & 1)))
            REQUIRE(is(0x25A2, 0x10, 0) && is(0x07A8, 0x2000, 0x2000), "3.1 bias and crystal", "0x%04X", a);
        const bool digital_on = (a == 0x2396 && fell) || (a == 0x2388 && (rose & 1)) ||
                                (a == 0x238A && (rose & 1)) || (a == 0x239E && rose) ||
                                (a == 0x24DE && (rose & 1));
        if (digital_on) REQUIRE(clocks(250), "3.1 clocks 250 us", "0x%04X", a);
        if ((a == 0x238A && (rose & 1)) || (a == 0x239E && rose))
            REQUIRE(digital(250), "3.1 digital power 250 us", "0x%04X", a);
        if (a == 0x239E && (rose & 8))
            REQUIRE((was & 3) == 3 && is(0x239A, 1, 1), "3.1 FIFO", "from 0x%04X", was);
        if (a == 0x24DE && (rose & 1))
            REQUIRE((was & 0xFFFE) == 0xC800, "3.1 pump settings", "from 0x%04X", was);
        if (a == 0x25A4 && (rose & 0x10))
            REQUIRE(is(0x24DE, 1, 1), "3.1 pump before regulator", "0x%04X", next);
        if (a == 0x25A4 && (rose & 1)) REQUIRE(was & 4, "3.1 remote sensing", "0x%04X", next);
        if ((a == 0x25A4 && rose) || (a == 0x24DE && (rose & 1)) || (a == 0x2588 && (rose & 0xFF)))
            REQUIRE(is_for(0x258C, 0x100, 0x100, 250) || free_order, "3.1 reference ground 250 us", "0x%04X",
                    a);
        if (a == 0x2588 && (rose & 0xC0) && !free_order) {
            REQUIRE(is_for(0x25A4, 0x10, 0x10, 100), "3.1 negative regulator 100 us", "0x%04X", next);
            REQUIRE(is(0x25A0, 0x1C3, 0) && is(0x258C, 0x8077, 0x8033) && is(0x2590, 0xFFFF, 0) &&
                        is(0x259C, 0xFFFF, 0x87) && is(0x259E, 0x380, 0x80),
                    "3.1 settings before bias", "0x%04X", next);
            REQUIRE(left() == 30, "3.1 index 30 before bias", "index %u", left());
        }
        // A setting never moves under power.
        if (!dead &&
            ((a == 0x2590 && was != next) || (a == 0x259C && was != next) || (a == 0x259E && was != next) ||
             (a == 0x25A0 && ((rose | fell) & 0xC3)) || (a == 0x258C && ((rose | fell) & 0x8077))))
            REQUIRE(free_order, "3.1 setting moved under power", "0x%04X", a);

        const uint16_t stage = reg[0x258A], loop = reg[0x259A], power = reg[0x2588];
        if (!free_order) {
            if (a == 0x2588) {
                for (int side = 0; side < 2; ++side) {
                    const uint16_t c = static_cast<uint16_t>(0x10 << side),
                                   b = static_cast<uint16_t>(0x40 << side);
                    if (rose & c) REQUIRE(was & b, "3.2 bias before core", "0x%04X", next);
                    if (fell & b) REQUIRE(!(was & c), "3.2 core off before bias", "0x%04X", next);
                }
                if (rose & 0xF0)
                    REQUIRE((stage & 0x3C) == 0x3C && (loop & 0xFC00) == 0x0C00, "3.2 helper holds", "0x%04X",
                            next);
                if (rose & 0x0F00)
                    REQUIRE(is_for(0x2588, 0x0F, 0x0F, 100) && is_for(0x25A2, 1, 1, 100) &&
                                (stage & 0xFC) == 0,
                            "3.2 converters 100 us", "0x%04X", next);
                if (fell & 0x0F) REQUIRE((was & 0x0F00) == 0, "3.2 inputs open first", "0x%04X", next);
                if (fell & 0xF0) REQUIRE((stage & 3) == 0, "3.2 main stage before core", "0x%04X", next);
            }
            if (a == 0x258A) {
                const int from = was >> 8 & 7, to = next >> 8 & 7;
                if (rose & 3)
                    REQUIRE((was & 0xC0) == 0xC0 && core && (loop & 0x200) && to == 0, "3.2 main stage on",
                            "0x%04X", next);
                if ((rose | fell) & 0x7700) {
                    REQUIRE((next >> 12 & 7) == to && (from - to == 1 || to - from == 1), "3.2 strength step",
                            "0x%04X to 0x%04X", was, next);
                    REQUIRE(now - strength_time >= 600 && is_for(0x258A, 3, 3, 600), "3.2 strength time",
                            "0x%04X", next);
                    if (to < from)
                        REQUIRE(left() >= 30 && (power & 0x0F00) == 0 && (was & 0xFC) == 0xFC &&
                                    (loop & 0xFC00) == 0x0C00,
                                "3.2 strength falls", "0x%04X", next);
                }
                if (fell & 3)
                    REQUIRE(from == 0 && (was & 0xFC) == 0xFC, "3.2 main stage off", "from 0x%04X", was);
                if (op == Op::rise && (fell & 0x30))
                    REQUIRE((loop >> 12) == 15, "3.2 faded to 15", "0x%04X", loop);
                if (op == Op::rise && (fell & 0xCC))
                    REQUIRE((was & 0x7733) == 0x7703 && (loop & 0x200), "3.2 helper off", "from 0x%04X", was);
                if (op == Op::go_down && (fell & 0xFC))
                    REQUIRE((power & 0xF0) == 0, "3.2 helper off before core", "from 0x%04X", was);
                if ((fell & 0xC0) && core) {
                    REQUIRE(!(next & 3) || (loop & 0x200), "3.2 separated", "main stage without a loop");
                    REQUIRE(!(next & 0xC) || (loop & 0xC00) == 0xC00, "3.2 separated",
                            "helper without a loop");
                }
                // A stage with power always has a loop, its own or over the connection.
                if (core && (next & 0x0F))
                    REQUIRE((loop & 0x200) || (loop & 0xC00) == 0xC00, "3.2 no loop", "0x%04X", next);
                if (core && (next & 0x0C) && !(next & 0xC0))
                    REQUIRE((loop & 0xC00) == 0xC00, "3.2 no loop", "helper alone, 0x%04X", next);
            }
            if (a == 0x259A) {
                if (((fell & 0x200) || (fell & 0xC00)) && core) {
                    const bool other = (fell & 0x200) ? (next & 0xC00) == 0xC00 : (next & 0x200) != 0;
                    REQUIRE(other && (was & 0xE00) == 0xE00 && (stage & 0xC0) == 0xC0, "3.2 loops overlap",
                            "0x%04X to 0x%04X", was, next);
                }
                if (op == Op::go_down && (fell & 0xC00))
                    REQUIRE((power & 0xF0) == 0, "3.2 helper's loop off before core", "0x%04X", next);
                const int from = was >> 12, to = next >> 12;
                if (from != to && core && (stage & 0x30)) {
                    REQUIRE(from - to == 1 || to - from == 1, "3.2 fading step", "%d to %d", from, to);
                    REQUIRE(now - fade_time >= 600 && now - strength_time >= 600 &&
                                is_for(0x258A, 0x30, 0x30, 600),
                            "3.2 fading time", "%d to %d", from, to);
                    REQUIRE((stage & 0x7700) == 0x7700, "3.2 fading at full strength", "0x%04X", stage);
                }
            }
        }
        // Off, for all operations
        const bool analog_off =
            (a == 0x25A4 && fell) || (a == 0x24DE && (fell & 1)) || (a == 0x25A0 && (rose & 0x100));
        if (analog_off) REQUIRE(dead && left() == 31, "3.2 regulators after the buffer", "0x%04X", a);
        if (a == 0x24DE && (fell & 1))
            REQUIRE(is(0x25A4, 0x10, 0), "3.2 regulator before pump", "0x%04X", next);
        if ((a == 0x2396 && rose) || (a == 0x2388 && (fell & 1)))
            REQUIRE(is_for(0x238A, 1, 0, 250) && is_for(0x239E, 0xFFFF, 0, 250) && is_for(0x239A, 1, 0, 250),
                    "3.2 digital power off too early", "0x%04X", a);
        if (a == 0x230C && (rose & 0x60))
            REQUIRE(is_for(0x2396, 0x40, 0x40, 250), "3.2 clocks stop too early", "0x%04X", next);
        if ((a == 0x230C && (rose & 6)) || (a == 0x2536 && (fell & 1)) || (a == 0x07A8 && fell))
            REQUIRE(is_for(0x2396, 0xC5, 0xC5, 250) && is_for(0x2388, 1, 0, 250), "3.2 clocks stop too early",
                    "0x%04X", a);
    }
    unsigned ceiling_target = 31; // index that `rise` was asked for
};

struct Bench {
    Model chip;
    Playback<Model> code{chip};
    uint16_t before[Model::size];

    explicit Bench(uint32_t seed) : chip(seed) {
        for (int a = 0; a < Model::size; ++a)
            before[a] = chip.reg[a];
    }
    // Everything that has no row is as it was.
    void foreign() {
        for (int a = 0; a < Model::size; a += 2) {
            const Row *row = row_of(static_cast<uint16_t>(a));
            const uint16_t ours = row ? row->bits : 0;
            REQUIRE(((before[a] ^ chip.reg[a]) & ~ours) == 0, "bits of others changed", "0x%04X", a);
        }
    }
    template <class Call> bool run(Op op, uint32_t ceiling, Call call) {
        chip.op = op;
        chip.ceiling = ceiling;
        chip.op_start = chip.now;
        chip.op_writes = 0;
        chip.waited_with_power = false;
        chip.gains.clear();
        chip.emergency = chip.jumped = false;
        const bool result = call();
        if (op == Op::rise || op == Op::move || op == Op::go_down)
            REQUIRE(!(result && chip.jumped), "L7 step", "straight to 31 without need");
        chip.emergency = false;
        chip.op = Op::none;
        return result;
    }
    bool take_over() {
        chip.first_write_pending = true;
        return run(Op::take_over, 31, [&] { return code.take_over(chip.recording); });
    }
    static uint32_t loudest(Permission p) {
        return p == Permission::headphones ? 9 : p == Permission::speakers ? 11 : 18;
    }
    bool rise(uint32_t index, Permission p = Permission::none) {
        chip.ceiling_target = index;
        // The way up passes 30 (3.1), also when it ends at 31.
        const uint32_t top = index > 30 ? 30 : index;
        return run(Op::rise, top > loudest(p) ? top : loudest(p), [&] { return code.rise(index, p); });
    }
    bool move(uint32_t index, Permission p = Permission::none) {
        const uint32_t here = chip.left();
        const uint32_t top = index < here ? index : here;
        return run(Op::move, top, [&] { return code.move(index, p); });
    }
    bool go_down() {
        return run(Op::go_down, chip.left(), [&] { return code.go_down(chip.recording); });
    }
    bool cut() {
        return run(Op::cut, 31, [&] { return code.cut(chip.recording); });
    }

    void is_off(bool shared_too) {
        const Model &c = chip;
        REQUIRE(c.reg[0x260C] == 0x0F9F, "off: gain", "0x%04X", c.reg[0x260C]);
        REQUIRE(c.reg[0x2588] == 0x3000, "off: buffer", "0x%04X", c.reg[0x2588]);
        REQUIRE(c.reg[0x258A] == 0 && c.reg[0x259A] == 0 && c.reg[0x259C] == 0, "off: stages",
                "0x%04X 0x%04X", c.reg[0x258A], c.reg[0x259A]);
        REQUIRE(c.is(0x25A4, 0x15, 0) && c.reg[0x24DE] == 0xC800 && c.is(0x25A0, 0x100, 0x100) &&
                    c.is(0x25A2, 1, 0),
                "off: supplies", "0x%04X 0x%04X", c.reg[0x25A4], c.reg[0x24DE]);
        REQUIRE(c.is(0x258C, 0x7100, 0), "off: pull-down", "0x%04X", c.reg[0x258C]);
        REQUIRE(c.is(0x238A, 1, 0) && c.reg[0x239E] == 0 && c.reg[0x239A] == 0xCBA0 &&
                    c.is(0x2396, 0x40, 0x40) && c.is(0x230C, 0x60, 0x60) && c.is(0x2394, 3, 0),
                "off: digital part", "0x%04X", c.reg[0x2396]);
        REQUIRE(c.is(0x00D8, 0x0FF8, 0) && c.is(0x0088, 0x0E00, 0), "off: data pins", "0x%04X",
                c.reg[0x00D8]);
        for (const Shared &part : shared_parts) {
            if (shared_too)
                REQUIRE(c.is(part.address, part.bits, part.on ^ part.bits), "off: shared part left on",
                        "0x%04X", part.address);
            if (c.recording)
                REQUIRE(c.is(part.address, part.bits, part.on), "shared part off", "0x%04X", part.address);
        }
        REQUIRE(code.index() == 31, "off: index()", "%u", code.index());
    }
    void once_settings() {
        const Model &c = chip;
        REQUIRE(c.is(0x0032, 0x3FF0, 0x3FF0) && c.reg[0x003C] == 0x8888 && c.reg[0x003E] == 0x8888 &&
                    c.is(0x0040, 0xFF, 0x88),
                "pins' electrical settings", "0x%04X", c.reg[0x0032]);
        REQUIRE(c.is(0x00D8, 7, 1) && c.is(0x00DE, 7, 1), "clock and sync pins", "0x%04X", c.reg[0x00D8]);
        REQUIRE(c.is(0x2536, 2, 0) && c.reg[0x2608] == 0, "clock source, zero crossing", "0x%04X",
                c.reg[0x2536]);
    }
    void plays(uint32_t index) {
        struct {
            uint16_t a, m, v;
        } const want[] = {{0x07A8, 0x2000, 0x2000}, {0x1C9E, 1, 1},           {0x230C, 0x66, 0},
                          {0x2388, 1, 1},           {0x238A, 1, 1},           {0x2394, 3, 0},
                          {0x2396, 0xC5, 0},        {0x239A, 0xFFFF, 0xCBA1}, {0x239E, 0xFFFF, 0x000B},
                          {0x24DE, 0xFFFF, 0xC801}, {0x2536, 3, 1},           {0x2588, 0xFFFF, 0x3AFF},
                          {0x258A, 0xFFFF, 0x7703}, {0x258C, 0xFFFF, 0x8133}, {0x2590, 0xFFFF, 0},
                          {0x259A, 0xFFFF, 0xF200}, {0x259C, 0xFFFF, 0x0087}, {0x259E, 0x380, 0x80},
                          {0x25A0, 0x1C3, 0},       {0x25A2, 0x11, 1},        {0x25A4, 0x15, 0x15},
                          {0x2608, 0xFFFF, 0},      {0x00D8, 0xFFF, 0x249},   {0x00DE, 7, 1}};
        for (const auto &w : want)
            REQUIRE(chip.is(w.a, w.m, w.v), "playing: registers of 2.5", "0x%04X = 0x%04X", w.a,
                    chip.reg[w.a]);
        REQUIRE(chip.reg[0x260C] == index * 0x81, "playing: gain", "0x%04X", chip.reg[0x260C]);
        REQUIRE(code.index() == index, "playing: index()", "%u", code.index());
    }
    bool check() {
        Finding finding{};
        return run(Op::none, 31, [&] { return code.check(finding); });
    }
};

void set_shared(Model &chip, bool on) {
    for (const Shared &part : shared_parts)
        chip.poke(part.address, part.bits, on ? part.on : part.on ^ part.bits);
    if (on) chip.poke(0x1C9A, 1, 1);
}

void round_trips() {
    current_case = "100 times on and off";
    Bench b(1);
    for (int i = 0; i < 100; ++i) {
        REQUIRE(b.take_over(), "take_over fails", "round %d", i);
        b.is_off(true);
        b.once_settings();
        uint64_t t = b.chip.now;
        REQUIRE(b.rise(18), "rise fails", "round %d", i);
        REQUIRE(b.chip.now - t <= 40000, "time of rise", "%llu us", (unsigned long long)(b.chip.now - t));
        b.plays(18);
        REQUIRE(b.check(), "check fails", "round %d", i);
        t = b.chip.now;
        REQUIRE(b.go_down(), "go_down fails", "round %d", i);
        REQUIRE(b.chip.now - t <= 40000, "time of go_down", "%llu us", (unsigned long long)(b.chip.now - t));
        b.is_off(true);
        REQUIRE(b.go_down(), "go_down when off", "round %d", i);
    }
    b.foreign();
}

void found_states() {
    current_case = "states of 2.6";
    const uint16_t states[3][5] = {
        {0x3000, 0x0F9F, 1, 0xFF, 0x66}, {0x3000, 0x0000, 0, 0xFF, 0x66}, {0x0000, 0x0F9F, 1, 0x00, 0x00}};
    for (const auto &s : states) {
        Bench b(2);
        b.chip.poke(0x2588, 0xFFFF, s[0]);
        b.chip.poke(0x260C, 0xFFFF, s[1]);
        b.chip.poke(0x1C9A, 1, s[2]);
        b.chip.poke(0x2396, 0xC5, s[3] & 0xC5);
        b.chip.poke(0x230C, 0x66, s[4]);
        REQUIRE(!b.rise(18) && b.chip.writes == 0, "rise before take_over", "%u writes", b.chip.writes);
        REQUIRE(b.take_over(), "take_over fails", "2588 = 0x%04X", s[0]);
        b.is_off(true);
        REQUIRE(b.rise(18), "rise fails", "after a found state");
        b.plays(18);
        b.foreign();
    }
    current_case = "10,000 random states";
    for (uint32_t i = 0; i < 10000; ++i) {
        auto b = std::make_unique<Bench>(1000 + i);
        REQUIRE(b->take_over(), "take_over fails", "seed %u", i);
        b->is_off(true);
        b->once_settings();
        b->foreign();
        if (i % 20 == 0) {
            REQUIRE(b->rise(30), "rise fails", "seed %u", i);
            b->plays(30);
            b->foreign();
        }
    }
}

const Permission permissions[] = {Permission::none, Permission::speakers, Permission::headphones,
                                  static_cast<Permission>(77)};

void targets() {
    current_case = "every index with every permission";
    std::vector<uint32_t> indexes;
    for (uint32_t i = 0; i <= 32; ++i)
        indexes.push_back(i);
    for (uint32_t i : {255u, 256u + 18u, 65536u + 20u, 0xFFFFFFFFu})
        indexes.push_back(i);
    Bench b(3);
    REQUIRE(b.take_over(), "take_over fails", "targets");
    for (Permission p : permissions)
        for (uint32_t index : indexes) {
            const bool allowed = index <= 31 && index >= Bench::loudest(p);
            uint32_t w = b.chip.writes, r = b.chip.reads;
            REQUIRE(b.rise(index, p) == allowed, "rise: wrong targets", "index %u permission %d", index,
                    int(p));
            if (!allowed) {
                REQUIRE(b.chip.writes == w && b.chip.reads == r, "refused but touched", "index %u", index);
                continue;
            }
            b.plays(index);
            // L5: a permission does not stay for the next call.
            w = b.chip.writes, r = b.chip.reads;
            REQUIRE(!b.move(17) && b.chip.writes == w && b.chip.reads == r, "L5 permission stays", "after %u",
                    index);
            REQUIRE(!b.move(10, Permission::speakers) && b.chip.writes == w, "L5 permission stays",
                    "after %u", index);
            REQUIRE(!b.rise(20) && b.chip.writes == w, "rise while playing", "index %u", index);
            REQUIRE(b.go_down(), "go_down fails", "from %u", index);
        }
    for (Permission p : permissions)
        for (uint32_t index : indexes) {
            REQUIRE(b.rise(20), "rise fails", "for move");
            const bool allowed = index <= 31 && index >= Bench::loudest(p);
            const uint32_t w = b.chip.writes, r = b.chip.reads;
            REQUIRE(b.move(index, p) == allowed, "move: wrong targets", "index %u permission %d", index,
                    int(p));
            if (!allowed)
                REQUIRE(b.chip.writes == w && b.chip.reads == r, "refused but touched", "index %u", index);
            b.plays(allowed ? index : 20);
            REQUIRE(b.go_down(), "go_down fails", "after move");
        }
    b.is_off(true);
}

void ramps() {
    current_case = "ramps";
    Bench b(4);
    REQUIRE(b.take_over() && b.rise(18), "rise fails", "ramps");
    const uint8_t goals[] = {11, 18, 9, 18, 18};
    for (uint8_t goal : goals) {
        const uint8_t from = static_cast<uint8_t>(b.chip.left());
        REQUIRE(b.move(goal, Permission::headphones), "move fails", "to %u", goal);
        std::vector<uint8_t> want;
        for (int i = from; i != goal;)
            want.push_back(static_cast<uint8_t>(i += goal < i ? -1 : 1));
        REQUIRE(b.chip.gains == want, "ramp values", "%u to %u, %zu writes", from, goal, b.chip.gains.size());
        b.plays(goal);
    }
}

// Runs one operation of a fixed story with a fault armed for it.
// 0: rise, 1: move up, 2: move down, 3: go_down, 4: cut, 5: take_over
constexpr int stories = 6;
bool story(Bench &b, int which) {
    switch (which) {
    case 0:
        return b.rise(16, Permission::speakers);
    case 1:
        return b.move(11, Permission::speakers);
    case 2:
        return b.move(22, Permission::none);
    case 3:
        return b.go_down();
    case 4:
        return b.cut();
    default:
        return b.take_over();
    }
}
void story_setup(Bench &b, int which, bool recording) {
    REQUIRE(b.take_over(), "take_over fails", "story");
    if (recording) {
        set_shared(b.chip, true);
        b.chip.recording = true;
        b.chip.now += 10000;
    }
    if (which != 0) REQUIRE(b.rise(18), "rise fails", "story");
    b.chip.writes = b.chip.reads = 0;
}

void cut_everywhere() {
    current_case = "cut after each write";
    for (int recording = 0; recording < 2; ++recording)
        for (int which = 0; which < 4; ++which)
            for (uint32_t at = 1;; ++at) {
                auto b = std::make_unique<Bench>(5);
                story_setup(*b, which, recording != 0);
                b->chip.fault = Model::Fault::stop_after;
                b->chip.fault_at = at;
                bool stopped = false;
                try {
                    story(*b, which);
                } catch (Stopped) {
                    stopped = true;
                }
                b->chip.fault = Model::Fault::none;
                REQUIRE(b->cut(), "cut fails", "story %d write %u", which, at);
                b->is_off(!recording);
                REQUIRE(b->rise(18), "rise after cut", "story %d write %u", which, at);
                b->plays(18);
                b->foreign();
                if (!stopped) break;
            }
}

bool code_off(Bench &b) {
    return b.code.index() == 31;
}

// The rows of 2.5 again, as a question.
bool playing_ok(const Model &c, uint32_t index) {
    return c.is(0x07A8, 0x2000, 0x2000) && c.is(0x1C9E, 1, 1) && c.is(0x230C, 0x66, 0) &&
           c.is(0x2388, 1, 1) && c.is(0x238A, 1, 1) && c.is(0x2394, 3, 0) && c.is(0x2396, 0xC5, 0) &&
           c.reg[0x239A] == 0xCBA1 && c.reg[0x239E] == 0x000B && c.reg[0x24DE] == 0xC801 &&
           c.is(0x2536, 3, 1) && c.reg[0x2588] == 0x3AFF && c.reg[0x258A] == 0x7703 &&
           c.reg[0x258C] == 0x8133 && c.reg[0x2590] == 0 && c.reg[0x259A] == 0xF200 &&
           c.reg[0x259C] == 0x0087 && c.is(0x259E, 0x380, 0x80) && c.is(0x25A0, 0x1C3, 0) &&
           c.is(0x25A2, 0x11, 1) && c.is(0x25A4, 0x15, 0x15) && c.reg[0x2608] == 0 &&
           c.reg[0x260C] == index * 0x81;
}

void failures() {
    current_case = "each write or read fails";
    using F = Model::Fault;
    for (int recording = 0; recording < 2; ++recording)
        for (F fault :
             {F::fail_once, F::fail_from, F::arrives_but_fails, F::lost, F::read_once, F::read_from})
            for (int which = 0; which < stories; ++which)
                for (uint32_t at = 1;; ++at) {
                    auto b = std::make_unique<Bench>(6);
                    story_setup(*b, which, recording != 0);
                    Model &c = b->chip;
                    c.fault = fault;
                    c.fault_at = at;
                    const bool good = story(*b, which);
                    const bool hit = c.faulted;
                    const bool one = fault != F::fail_from && fault != F::read_from;
                    if (!hit) {
                        REQUIRE(good, "story fails", "story %d", which);
                        break;
                    }
                    if (which <= 2 && fault != F::lost)
                        REQUIRE(!good, "failure not told", "story %d at %u", which, at);
                    if (!good && one) {
                        // One fault: the output is dead and mute in any case.
                        REQUIRE(c.reg[0x260C] == 0x0F9F && c.reg[0x2588] == 0x3000, "not cut after a failure",
                                "story %d at %u: 0x%04X 0x%04X", which, at, c.reg[0x260C], c.reg[0x2588]);
                        REQUIRE(c.is(0x25A4, 0x15, 0) && c.is(0x24DE, 1, 0) && c.is(0x238A, 1, 0) &&
                                    c.reg[0x258A] == 0,
                                "not everything tried", "story %d at %u", which, at);
                        REQUIRE(code_off(*b), "index() after a failure", "story %d", which);
                    }
                    if (good && which >= 3) {
                        if (which != 3 || fault != F::lost)
                            b->is_off(!recording);
                        else
                            REQUIRE(c.reg[0x2588] == 0x3000 && c.reg[0x260C] == 0x0F9F,
                                    "go_down lost a write", "at %u", at);
                    }
                    if (good && which <= 2 && fault == F::lost) {
                        // `check` finds it, unless the register was right already.
                        c.fault = F::none;
                        const bool right = playing_ok(c, b->code.index());
                        REQUIRE(b->check() == right, "check misses a lost write", "story %d at %u", which,
                                at);
                    }
                    c.fault = F::none;
                    c.faulted = false;
                    // The next take_over works.
                    REQUIRE(b->take_over(), "take_over after a failure", "story %d at %u", which, at);
                    b->is_off(!recording);
                    REQUIRE(b->rise(18), "rise after a failure", "story %d at %u", which, at);
                    b->plays(18);
                    b->foreign();
                }
}
} // namespace

namespace {
void check_finds() {
    current_case = "check looks at every register";
    const struct {
        uint16_t address, bits;
    } parts[] = {{0x07A8, 0x2000}, {0x1C9E, 0x0001}, {0x230C, 0x0066}, {0x2388, 0x0001}, {0x238A, 0x0001},
                 {0x2394, 0x0003}, {0x2396, 0x00C5}, {0x239A, 0xFFFF}, {0x239E, 0xFFFF}, {0x24DE, 0xFFFF},
                 {0x2536, 0x0003}, {0x2588, 0xFFFF}, {0x258A, 0xFFFF}, {0x258C, 0xFFFF}, {0x2590, 0xFFFF},
                 {0x259A, 0xFFFF}, {0x259C, 0xFFFF}, {0x259E, 0x0380}, {0x25A0, 0x01C3}, {0x25A2, 0x0011},
                 {0x25A4, 0x0015}, {0x2608, 0xFFFF}, {0x260C, 0xFFFF}};
    Bench b(7);
    REQUIRE(b.take_over() && b.rise(18), "rise fails", "check");
    for (const auto &part : parts)
        for (int bit = 0; bit < 16; ++bit) {
            const uint16_t flip = static_cast<uint16_t>(1 << bit);
            b.chip.reg[part.address] ^= flip;
            Finding f{};
            const bool fine = b.code.check(f);
            REQUIRE(fine == !(part.bits & flip), "check leaves something out", "0x%04X bit %d", part.address,
                    bit);
            if (!fine)
                REQUIRE(f.address == part.address && f.value == b.chip.reg[part.address] && f.answered,
                        "finding", "0x%04X", f.address);
            b.chip.reg[part.address] ^= flip;
        }
    b.chip.fault = Model::Fault::read_once;
    for (uint32_t at = 1; at <= 23; ++at) {
        b.chip.reads = 0;
        b.chip.fault_at = at;
        Finding f{};
        REQUIRE(!b.code.check(f) && !f.answered && f.address != 0, "check without an answer", "read %u", at);
    }
}

void gain_moves_by_itself() {
    current_case = "the gain changes by itself";
    for (uint16_t value :
         {uint16_t{0}, uint16_t{0x0F9F}, uint16_t{17 * 0x81}, uint16_t{18 * 0x81 ^ 1}, uint16_t{0xF912}})
        for (int which = 1; which < 4; ++which) {
            Bench b(8);
            story_setup(b, which, false);
            b.chip.poke(0x260C, 0xFFFF, value);
            REQUIRE(!story(b, which), "foreign gain not noticed", "0x%04X", value);
            REQUIRE(b.chip.reg[0x260C] == 0x0F9F && b.chip.reg[0x2588] == 0x3000, "foreign gain: not cut",
                    "0x%04X", value);
        }
}

// What `rise` has to look at itself before it goes on.
void found_wrong_at_rise() {
    current_case = "the output is on before rise";
    Bench b(12);
    REQUIRE(b.take_over(), "take_over fails", "found on");
    b.chip.poke(0x2588, 0xFFFF, 0x30F0);
    REQUIRE(!b.rise(18), "output found on", "rise went on");
    REQUIRE(b.chip.reg[0x2588] == 0x3000, "output found on", "0x%04X", b.chip.reg[0x2588]);
    current_case = "the gain is at its loudest before rise";
    Bench g(14);
    REQUIRE(g.take_over(), "take_over fails", "gain");
    g.chip.poke(0x260C, 0xFFFF, 0);
    REQUIRE(g.rise(18), "rise fails", "gain");
    g.plays(18);
    current_case = "VAUD18 does not come";
    Bench d(13);
    REQUIRE(d.take_over(), "take_over fails", "VAUD18");
    d.chip.poke(0x1C9A, 1, 1);
    d.chip.reg[0x1C9E] &= 0xFFFE;
    REQUIRE(!d.rise(18), "VAUD18 not looked at", "rise went on");
}

void with_recording() {
    current_case = "recording starts and stops between calls";
    for (uint32_t picture = 0; picture < 128; ++picture) {
        Bench b(9);
        int gap = 0;
        bool playing = false;
        auto between = [&] {
            const bool on = picture >> gap++ & 1;
            if (on == b.chip.recording) return;
            if (on)
                set_shared(b.chip, true);
            else if (!playing)
                set_shared(b.chip, false);
            b.chip.recording = on;
            b.chip.now += 10000;
        };
        REQUIRE(b.take_over(), "take_over fails", "recording");
        between();
        REQUIRE(b.rise(18), "rise fails", "recording");
        playing = true;
        between();
        REQUIRE(b.move(12, Permission::speakers), "move fails", "recording");
        b.plays(12);
        between();
        REQUIRE(b.go_down(), "go_down fails", "recording");
        playing = false;
        b.is_off(!b.chip.recording);
        between();
        REQUIRE(b.rise(18), "rise fails", "recording");
        playing = true;
        between();
        REQUIRE(b.cut(), "cut fails", "recording");
        playing = false;
        b.is_off(!b.chip.recording);
        between();
        REQUIRE(b.take_over(), "take_over fails", "recording");
        b.is_off(!b.chip.recording);
        between();
        REQUIRE(b.rise(20) && b.check(), "rise fails", "recording");
        b.foreign();
    }
}

void odd_while_off() {
    current_case = "reads oddly while off";
    for (int recording = 0; recording < 2; ++recording) {
        Bench b(15);
        b.chip.poke(0x258C, 0x7000, 0); // found at rest: its true value can't be known here
        b.chip.odd = true;
        const bool good = b.take_over();
        REQUIRE(good == !on_bits_count, "on bits: count or not", "take_over %d", good);
        b.is_off(true);
        const OffReport &report = b.code.off_report();
        size_t on = 0, remarks = 0;
        for (size_t i = 0; i < report.count; ++i) {
            REQUIRE(report.entry[i].weight != Weight::must, "off report", "0x%04X",
                    report.entry[i].finding.address);
            on += report.entry[i].weight == Weight::on_bit;
            remarks += report.entry[i].weight == Weight::remark;
        }
        REQUIRE(on == 8 + 6 && remarks == 4, "off report", "%zu on, %zu remarks", on, remarks);
        if (!good) return;
        if (recording) {
            set_shared(b.chip, true);
            b.chip.recording = true;
            b.chip.now += 10000;
        }
        for (int i = 0; i < 3; ++i) {
            REQUIRE(b.rise(18) && b.check(), "rise fails", "odd");
            b.plays(18);
            REQUIRE(b.go_down(), "go_down fails", "odd");
            b.is_off(!recording);
            REQUIRE(b.rise(18), "rise fails", "odd");
            REQUIRE(b.cut(), "cut fails", "odd");
            b.is_off(!recording);
        }
        size_t shared = 0;
        for (size_t i = 0; i < report.count; ++i)
            shared += report.entry[i].finding.address == 0x2388;
        REQUIRE(shared == (recording ? 0 : 1), "off report: shared parts", "%zu", shared);
        b.foreign();
    }
    // The two that always count.
    current_case = "gain or buffer does not go off";
    for (uint16_t address : {uint16_t{0x2588}, uint16_t{0x260C}}) {
        Bench b(16);
        REQUIRE(b.take_over() && b.rise(18), "rise fails", "stuck");
        b.chip.stuck = address;
        REQUIRE(!b.cut(), "must be off", "0x%04X", address);
        REQUIRE(b.chip.pull() == 7, "pull-down released though not silent", "0x%04X", address);
        REQUIRE(b.code.off_report().count != 0 && b.code.off_report().entry[0].weight == Weight::must,
                "off report", "must");
        b.chip.stuck = 0;
        b.chip.faulted = false;
        REQUIRE(b.take_over(), "take_over after a failure", "stuck");
        b.is_off(true);
    }
    // A quiet way down that finds nothing wrong leaves an empty report.
    Bench b(17);
    REQUIRE(b.take_over() && b.rise(18) && b.go_down() && b.code.off_report().count == 0, "off report",
            "not empty");
}

void slow_waits() {
    current_case = "waits ten times as long";
    Bench b(10);
    b.chip.slow = 10;
    REQUIRE(b.take_over() && b.rise(18) && b.move(9, Permission::headphones) && b.check() && b.go_down(),
            "slow waits", "something fails");
    b.is_off(true);
    b.foreign();
}

void time_from_the_loudest() {
    current_case = "time from the loudest index";
    Bench b(11);
    REQUIRE(b.take_over() && b.rise(9, Permission::headphones), "rise fails", "index 9");
    const uint64_t t = b.chip.now;
    REQUIRE(b.go_down(), "go_down fails", "index 9");
    REQUIRE(b.chip.now - t <= 40000, "time of go_down", "%llu us", (unsigned long long)(b.chip.now - t));
}
} // namespace

// Limits that the type holds by itself.
AT_COMPILE_TIME(Level::target(8, Permission::headphones) == Level::off());
AT_COMPILE_TIME(Level::target(0, static_cast<Permission>(200)) == Level::off());
AT_COMPILE_TIME(Level::target(17, Permission::none) == Level::off());
#ifndef PRELUDE_VARIANT
AT_COMPILE_TIME(!modulator_prelude);
#endif

int main() {
    ramps();
    round_trips();
    targets();
    check_finds();
    gain_moves_by_itself();
    found_wrong_at_rise();
    with_recording();
    odd_while_off();
    slow_waits();
    time_from_the_loudest();
    cut_everywhere();
    failures();
    found_states();
    std::printf("playback: all cases pass\n");
}
