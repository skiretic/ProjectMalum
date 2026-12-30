// SPDX-License-Identifier: MIT
//
// Test of the recording in mt6893_microphone.hpp against a model of both chips
// that is written from audio-microphone-SPEC.md alone. The model works out every
// rule from the registers, not from the state of the code.
#include "mt6893_microphone.hpp"
#include "mt6359_check.hpp"

#include <cstring>
#include <map>
#include <memory>

using namespace malum::mt6893_microphone;
namespace ml = malum::mt6893_lanes;

namespace {

enum class Way { mask, whole, set, clear, read_only };
struct Row {
    uint16_t address;
    Way way;
    uint16_t bits;
};
const Row rows[] = {
    {0x0088, Way::mask, 0xE000},  {0x008E, Way::mask, 0x0003},  {0x00DE, Way::read_only, 0x0E00},
    {0x00E0, Way::set, 0x0E00},   {0x00E2, Way::clear, 0x0E00}, {0x00E4, Way::read_only, 0x003F},
    {0x00E6, Way::set, 0x003F},   {0x00E8, Way::clear, 0x003F}, {0x07A8, Way::mask, 0x2000},
    {0x1C9A, Way::mask, 0x0001},  {0x1C9E, Way::read_only, 1},  {0x230C, Way::mask, 0x0066},
    {0x2388, Way::mask, 0x0001},  {0x238E, Way::mask, 0x0003},  {0x2396, Way::mask, 0x00BD},
    {0x23CA, Way::whole, 0xFFFF}, {0x23E0, Way::mask, 0xFFF7},  {0x23E2, Way::whole, 0xFFFF},
    {0x23E4, Way::whole, 0xFFFF}, {0x23E8, Way::mask, 0xFF00},  {0x23FA, Way::mask, 0x000F},
    {0x2508, Way::mask, 0x77C7},  {0x2512, Way::mask, 0x007F},  {0x2524, Way::whole, 0xFFFF},
    {0x2526, Way::whole, 0xFFFF}, {0x2536, Way::mask, 0x0001},  {0x25A2, Way::mask, 0x0010},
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

struct BlockRow {
    uint32_t offset, bits;
    bool writable;
};
const BlockRow block_rows[] = {
    {0x010, 0x80000000, true},  {0x114, 0xFFFFFFFF, true}, {0x120, 1, true},
    {0x290, 0xFFFFFFFF, true},  {0x294, 0xFFFFFFFF, true}, {0x298, 0xFFFFFFFF, true},
    {0x29C, 0xFFFFFFFF, true},  {0x2A0, 0xFFFFFFFF, true}, {0x374, 0x0F000913, true},
    {0x378, 3, true},           {0x37C, 0xFFFFFFFF, true}, {0x380, 3, false},
    {0x384, 0xFFFFFFFF, false}, {0x388, 3, true},          {0x38C, 0xFFFFFFFF, true},
    {0x470, 0xFFFFFFFF, true},  {0x474, 0xFFFFFFFF, true}, {0xE00, 0xFFFFFFFF, true},
    {0xE20, 1, true},           {0xE28, 0x0000F100, true}, {0xE40, 0x000000FF, true},
};

struct Halted {};
// What the receiver has to be set to when recording begins.
enum class Phases { none, fixed, choice };
enum class Op { none, prepare, start, tick, stop, halt };

struct Model {
    static constexpr int size = 0x2700;
    uint16_t reg[size]{}, before[size]{};
    uint64_t times[40][16]{};
    uint64_t (&since(uint16_t a))[16] { return times[row_of(a) - rows]; }
    std::map<uint32_t, uint32_t> block, block_before;
    uint64_t now = 1000000;
    Op op = Op::none;

    // World
    bool playback = false, told = false;
    int borrowed = 0;
    bool block_refused = false;
    bool gate_open = true, lanes_open = false, playback_open = false, interface_running = false;
    uint64_t receiver_off_at = 0;

    // Channel
    bool dma = false;
    uint64_t dma_since = 0, tail_until = 0, tail_us = 0, stops_after = ~0ull;
    bool channel_sticks = false; // only reads so
    bool never_moves = false, outside = false;
    uint64_t want_first = 0, want_bytes = 0;

    // Link
    ml::Lane lane[2];     // what the meter sees with the plain clock
    ml::Lane inverted[2]; // and with the inverted one, if it sees the inversion
    bool sees_inversion = false;
    const ml::Lane &seen(int l) { return sees_inversion && block[0xE00] >> 31 ? inverted[l] : lane[l]; }
    uint32_t meter = 0xABCD0000, meter_result = 0;
    uint64_t meter_at = 0;
    uint32_t meter_takes = 5;
    bool meter_clears = true, meter_silent = false;
    Phases phases = Phases::fixed;
    uint32_t old_position = 0; // stands in the register until the channel has got going
    uint64_t old_us = 0;
    uint16_t odd = 0; // reads "on" though it is off, from the list below

    // Faults
    enum class Fault { none, fail_once, fail_from, lost, halt_after };
    Fault fault = Fault::none;
    uint32_t fault_at = 0, accesses = 0, writes = 0;
    bool faulted = false, chip_forbidden = false;
    uint32_t slow = 1;
    uint32_t notes[16]{};

    explicit Model(uint32_t seed) {
        Random random(seed);
        for (int a = 0; a < size; a += 2)
            reg[a] = static_cast<uint16_t>(random.next());
        reg[0x1C9E] = static_cast<uint16_t>((reg[0x1C9E] & ~1) | (reg[0x1C9A] & 1));
        std::memcpy(before, reg, sizeof reg);
        for (const BlockRow &row : block_rows)
            block[row.offset] = random.next() ^ random.next() << 16;
        block_before = block;
        gate_open = random.below(2) != 0;
        for (int i = 0; i < 43; ++i) {
            lane[0].number[i] = i < 1 ? 3 : 4;
            lane[1].number[i] = i < 2 ? 3 : 4;
            inverted[0].number[i] = i < 12 ? 3 : 4; // half a cycle on
            inverted[1].number[i] = i < 14 ? 3 : 4;
        }
    }
    bool is(uint16_t a, uint16_t mask, uint16_t value) const { return (reg[a] & mask) == value; }
    bool is_for(uint16_t a, uint16_t mask, uint16_t value, uint64_t us) {
        if (!is(a, mask, value)) return false;
        for (int bit = 0; bit < 16; ++bit)
            if ((mask >> bit & 1) && now - since(a)[bit] < us) return false;
        return true;
    }
    bool sources() const { return is(0x25A2, 0x10, 0) && is(0x07A8, 0x2000, 0x2000); }
    bool clocks(uint64_t us) { return is_for(0x230C, 6, 0, us) && is_for(0x2536, 1, 1, us) && sources(); }
    bool digital(uint64_t us) { return is_for(0x2396, 0xBD, 0, us) && is_for(0x2388, 1, 1, us); }
    bool dark() const { return is(0x2508, 0x1007, 0) && reg[0x2526] == 0; }
    bool pins_open() const { return lanes_open && is(0x00DE, 0x0E00, 0x0200) && is(0x00E4, 0x3F, 0x09); }
    bool channel_busy() const { return dma || now < tail_until; }

    void count() {
        if (++accesses == fault_at && fault == Fault::halt_after) throw Halted{};
    }
    void wait_us(uint32_t us) {
        REQUIRE(us < 100000, "very long wait", "%u", us);
        now += uint64_t{us} * slow;
    }
    void note(What what, uint32_t, uint32_t) { ++notes[static_cast<int>(what)]; }

    // ------------------------------------------------ power chip
    bool failing() {
        ++writes;
        if ((fault == Fault::fail_once && writes == fault_at) ||
            (fault == Fault::fail_from && writes >= fault_at)) {
            faulted = true;
            return true;
        }
        return false;
    }
    bool read(uint16_t address, uint16_t &value) {
        REQUIRE(!chip_forbidden, "halt touches the power chip", "read 0x%04X", address);
        const Row *row = row_of(address);
        REQUIRE(row, "unknown register", "read of 0x%04X", address);
        REQUIRE(row->way != Way::set && row->way != Way::clear, "set or clear register read", "0x%04X",
                address);
        if (failing()) return false;
        value = reg[address];
        // Section 8, answer 4: these may read anything while nothing is recorded.
        if (odd && op != Op::start &&
            (address == 0x23E4 || address == 0x23E0 || address == 0x2524 || address == 0x2512 ||
             address == 0x2388))
            value = static_cast<uint16_t>(value ^ 0x0063);
        if (odd && op != Op::start && (address == 0x23E8 || address == 0x2508)) value ^= 0x0700;
        if (odd > 1 && op != Op::start && address == odd)
            value ^= address == 0x2508 ? 0x1000 : address == 0x230C ? 2 : address == 0x2396 ? 8 : 1;
        count();
        return true;
    }
    bool change(uint16_t address, uint16_t mask, uint16_t value) {
        REQUIRE(!chip_forbidden, "halt touches the power chip", "write 0x%04X", address);
        const Row *row = row_of(address);
        REQUIRE(row, "unknown register", "write to 0x%04X", address);
        REQUIRE(row->way != Way::read_only, "read-only register written", "0x%04X", address);
        REQUIRE((value & ~mask) == 0, "value outside of the mask", "0x%04X", address);
        const bool acts = row->way == Way::set || row->way == Way::clear;
        if (row->way != Way::mask) REQUIRE(mask == 0xFFFF, "must be written whole", "0x%04X", address);
        REQUIRE(((acts ? value : mask) & ~row->bits) == 0, "bits of others", "0x%04X mask 0x%04X", address,
                mask);
        uint16_t target = address, next = static_cast<uint16_t>((reg[address] & ~mask) | value);
        if (acts) {
            target = address < 0x00E4 ? 0x00DE : 0x00E4;
            next = row->way == Way::set ? reg[target] | value : static_cast<uint16_t>(reg[target] & ~value);
        }
        limits(target, reg[target], next, mask);
        if (failing()) return false;
        if (fault == Fault::lost && writes == fault_at) {
            faulted = true;
            return true; // says so, but it has not arrived
        }
        order(target, reg[target], next);
        for (int bit = 0; bit < 16; ++bit)
            if ((reg[target] ^ next) >> bit & 1) since(target)[bit] = now;
        reg[target] = next;
        if (target == 0x1C9A) {
            if (is(0x1C9E, 1, 0)) since(0x1C9E)[0] = now;
            reg[0x1C9E] |= 1;
        }
        count();
        return true;
    }

    void limits(uint16_t a, uint16_t was, uint16_t next, uint16_t mask) {
        const uint16_t rose = next & ~was, moved = was ^ next;
        for (const Shared &part : shared_parts)
            if (part.address == a) {
                if (playback)
                    REQUIRE((moved & part.bits) == 0, "M2 shared bit moved", "0x%04X to 0x%04X", a, next);
                if (moved & part.bits) REQUIRE(told, "shared part without telling", "0x%04X", a);
            }
        if (a == 0x230C && (moved & 0x60))
            REQUIRE(!playback && op == Op::prepare, "playback's clocks", "0x%04X", next);
        if (a == 0x1C9A) REQUIRE(next & 1, "VAUD18 switched off", " ");
        if ((a == 0x2508 && (rose & 0x1007)) || (a == 0x2526 && (rose & 1)))
            REQUIRE(op == Op::start, "M1 microphone on outside of a start", "0x%04X = 0x%04X", a, next);
        if (a == 0x2508) {
            if (mask & 0x0700) REQUIRE((next & 0x0700) == 0x0400, "M5 gain", "0x%04X", next);
            if (mask & 0x00C0) REQUIRE((next & 0x00C0) == 0x0040, "other input", "0x%04X", next);
            if (rose & 0x1003)
                REQUIRE((next & 0x67C0) == 0x4440, "2.1 selection of the preamplifier", "0x%04X", next);
        }
        if (a == 0x2526)
            REQUIRE(next == 0 || next == 0x20 || next == 0x21, "2.1 supply value", "0x%04X", next);
        if (a == 0x23E4) {
            REQUIRE((next & 0x7F) <= 42 && (next >> 8 & 0x7F) <= 42, "phase above 42", "0x%04X", next);
            if (next & 0x8080)
                REQUIRE(op == Op::prepare && !playback, "test pattern outside of the measurement", "0x%04X",
                        next);
        }
        if (a == 0x23CA) REQUIRE(next == 0x0210, "2.1 value", "0x%04X", a);
        if (a == 0x23E2) REQUIRE(next == 0x0100, "2.1 value", "0x%04X", a);
        if (a == 0x2524) REQUIRE(next == 4, "2.1 value", "0x%04X", a);
        if (a == 0x23FA) REQUIRE((next & 0xF) == 0, "2.1 value", "0x%04X", a);
        if (a == 0x23E8)
            REQUIRE(mask == 0x0100 || (next >> 8) == 0x30 || (next >> 8) == 0x38 || (next >> 8) == 0x39,
                    "2.1 value", "0x%04X", a);
        if (a == 0x238E) REQUIRE((next & 2) == 0, "2.1 value", "0x%04X", a);
        if (a == 0x0088 || a == 0x008E)
            REQUIRE((next & row_of(a)->bits) == 0, "2.1 pin direction", "0x%04X", a);
    }

    // Section 4. After a fault the rows about what went before can't hold.
    void order(uint16_t a, uint16_t was, uint16_t next) {
        if (faulted) return;
        const uint16_t rose = next & ~was, fell = was & ~next;
        const bool supply = a == 0x2526 && (rose & 1), pre = a == 0x2508 && (rose & 1);
        if (supply || (a == 0x2508 && (rose & 0x1003)) || (a == 0x25A2 && fell))
            REQUIRE(is_for(0x1C9E, 1, 1, 240), "4 VAUD18 240 us", "0x%04X", a);
        if (supply || pre || (a == 0x2536 && rose)) REQUIRE(sources(), "4 bias and crystal", "0x%04X", a);
        if ((a == 0x2396 && fell) || (a == 0x2388 && rose))
            REQUIRE(clocks(250), "4 clocks 250 us", "0x%04X", a);
        // The measurement runs without digital power (section 8, answer 2).
        if (op == Op::prepare && a == 0x23E8 && (rose & 0x900))
            REQUIRE(clocks(250), "4 clocks 250 us", "0x%04X", a);
        else if ((a == 0x238E && (rose & 1)) || (a == 0x23E8 && (rose & 0x900)) ||
                 (a == 0x23E0 && (rose & 1)))
            REQUIRE(digital(250) && clocks(250), "4 digital power 250 us", "0x%04X", a);
        if (a == 0x23E0) {
            if ((was ^ next) & 0xFFE0) REQUIRE((was & 3) == 2, "4 divider while it runs", "0x%04X", next);
            if (rose & 1)
                REQUIRE(!(was & 2) && (next & 0xFFF7) == 0x2061, "4 generator without power", "0x%04X", next);
        }
        if (a == 0x2512 && (rose & 0x60))
            REQUIRE((was & 0x1F) == 1 && (next & 0x60) == 0x20, "4 converter clock", "0x%04X", next);
        if (supply) REQUIRE((was & 0x7F70) == 0x20, "4 voltage before supply", "0x%04X", next);
        if (a == 0x2508) {
            if (rose & 2)
                REQUIRE(is(0x23E0, 0xFFF7, 0x2061) && reg[0x23E2] == 0x0100, "4 coupling without its clock",
                        " ");
            if (rose & 1)
                REQUIRE((was & 0x67C4) == 0x4444 && reg[0x2526] == 0x21, "4 preamplifier before charging",
                        "0x%04X", was);
            if ((fell & 4) && (was & 0x1003))
                REQUIRE(is_for(0x2508, 0x1003, 0x1003, 100) || (next & 0x1003) == 0,
                        "4 charging ends too early", "0x%04X", next);
            if (((was ^ next) & 0x67C0))
                REQUIRE((was & 0x1003) == 0, "selection moved while on", "0x%04X", next);
        }
        if (a == 0x23E8 && (rose & 0x100))
            REQUIRE((was >> 8) == 0x38 && reg[0x23CA] == 0x0210 && is(0x23FA, 0xF, 0), "4 sending FIFO",
                    "0x%04X", was);
        if (a == 0x2526 && (fell & 1))
            REQUIRE(is(0x2508, 0x1001, 0), "4 supply off before the converter", "0x%04X", reg[0x2508]);
        if ((a == 0x2396 && rose) || (a == 0x2388 && fell))
            REQUIRE(is_for(0x238E, 1, 0, 250) && is_for(0x23E8, 0x100, 0, 250),
                    "4 digital power off too early", "0x%04X", a);
        if ((a == 0x230C && rose) || (a == 0x2536 && fell) || (a == 0x07A8 && fell))
            REQUIRE(is_for(0x2396, 0xBD, 0xBD, 250) && is_for(0x2388, 1, 0, 250), "4 clocks stop too early",
                    "0x%04X", a);
        if (a == 0x23E4 && was != next) REQUIRE(!receiving(), "phases moved while receiving", "0x%04X", next);
    }

    // ------------------------------------------------ audio block
    bool receiving() { return borrowed && (block[0x114] & 1); }
    const BlockRow *block_row(uint32_t offset) {
        REQUIRE(borrowed > 0, "block touched without being borrowed", "0x%03X", offset);
        for (const BlockRow &row : block_rows)
            if (row.offset == offset) return &row;
        REQUIRE(false, "unknown register of the block", "0x%03X", offset);
        return nullptr;
    }
    uint32_t place() {
        if (outside) return static_cast<uint32_t>(want_first + want_bytes + 64);
        const uint64_t end = dma ? now : tail_until < now ? tail_until : now;
        uint64_t run = never_moves || dma_since == 0 || end < dma_since ? 0 : end - dma_since;
        if (run > stops_after) run = stops_after;
        return static_cast<uint32_t>(want_first +
                                     (want_bytes ? (run * 48 / 1000 * 8) % want_bytes & ~15ull : 0));
    }
    uint32_t block_read(uint32_t offset) {
        block_row(offset);
        count();
        if (dma_since != 0 && offset == 0x384)
            return dma && now - dma_since < old_us ? old_position : place();
        if (channel_sticks && offset == 0x010) return block[offset] | 0x80000000;
        if (dma_since != 0 && offset == 0x380)
            return static_cast<uint32_t>(want_first >> 32) | (block[0x380] & ~3u);
        return block[offset];
    }
    void block_write(uint32_t offset, uint32_t value) {
        const BlockRow *row = block_row(offset);
        REQUIRE(row->writable, "read-only register of the block", "0x%03X", offset);
        const uint32_t was = block[offset], rose = value & ~was, fell = was & ~value;
        REQUIRE(((was ^ value) & ~row->bits) == 0, "bits of others in the block", "0x%03X = 0x%08X", offset,
                value);
        const bool recording = (offset == 0x010) && (rose >> 31);
        if (offset >= 0x374 && offset <= 0x38C && was != value)
            REQUIRE(!channel_busy(), "M4 ring moved under the channel", "0x%03X", offset);
        if (recording) {
            REQUIRE(op == Op::start, "channel on outside of a start", " ");
            REQUIRE(gate_open, "4 channel without its gate", " ");
            const uint64_t first = uint64_t{block[0x378] & 3} << 32 | block[0x37C];
            const uint64_t last = uint64_t{block[0x388] & 3} << 32 | block[0x38C];
            REQUIRE(first == want_first && last == want_first + want_bytes - 1,
                    "M4 channel outside of the ring", "0x%llX to 0x%llX", (unsigned long long)first,
                    (unsigned long long)last);
            REQUIRE((block[0x374] & 0x0F000913) == 0x0A000002, "4 format before the channel", "0x%08X",
                    block[0x374]);
            REQUIRE(block[0x470] == 8 && block[0x474] == 8, "4 connections before the channel", " ");
            dma = true;
            dma_since = now;
        }
        if (offset == 0x010 && (fell >> 31)) {
            if (dma) tail_until = now + tail_us;
            dma = false;
        }
        if (offset == 0x114) {
            REQUIRE((value & ~1u) == 0x00060400, "2.2 filter", "0x%08X", value);
            if ((rose & 1) && !faulted) {
                const bool inverted = block[0xE00] >> 31;
                REQUIRE(op == Op::start && gate_open && interface_running,
                        "receiver without gate or interface", " ");
                REQUIRE((block[0xE00] & 0x7FFFFFFF) == 0x00010000, "4 protocol before samples", "0x%08X",
                        block[0xE00]);
                REQUIRE(inverted == (phases != Phases::none),
                        "receiving clock inverted without a measurement, or not with one", " ");
                REQUIRE((block[0xE40] & 0xFF) == 0x39 && (reg[0x23E8] >> 8) == 0x39 && is(0x238E, 3, 1),
                        "4 link before samples", " ");
                REQUIRE(!(reg[0x23E4] & 0x8080), "test pattern instead of samples", " ");
                const unsigned p = reg[0x23E4] & 0x7F, q = reg[0x23E4] >> 8 & 0x7F;
                uint32_t want = 0;
                if (phases == Phases::choice) {
                    const ml::Lane &l0 = this->inverted[0], &l1 = this->inverted[1];
                    const int a = l0.number[p], b = l1.number[q];
                    for (int d = -1; d <= 1; ++d) // both far from a change
                        REQUIRE(l0.number[p + d] == a && l1.number[q + d] == b, "phase beside a change",
                                "%u %u", p, q);
                    want = static_cast<uint32_t>(std::abs(a - b)) << 12 | (a >= b ? 0 : 0x100);
                } else {
                    REQUIRE(p == 0 && q == 0, "phases: not the fixed ones", "%u %u", p, q);
                }
                REQUIRE((block[0xE28] & 0xF100) == want, "4 alignment before samples", "0x%08X",
                        block[0xE28]);
                REQUIRE((block[0x120] & 1) == 0 && (block[0xE20] & 1) == 0, "digital microphone's receiver",
                        " ");
                REQUIRE(block[0x290] == 0 && block[0x294] == 0x3FB8 && block[0x298] == 0x3FB80000 &&
                            block[0x29C] == 0x3FB80000 && block[0x2A0] == 0xC048,
                        "2.2 high-pass", " ");
            }
            if (!(value & 1) && ((fell & 1) || receiver_off_at == 0)) receiver_off_at = now;
        }
        if (offset == 0xE40) {
            REQUIRE((value & 0xFF) == 0x38 || (value & 0xFF) == 0x39, "2.2 receiving FIFO", "0x%08X", value);
            if ((rose & 1) && !faulted) {
                REQUIRE((was & 0xFF) == 0x38, "4 receiving FIFO's settings", "0x%08X", was);
                REQUIRE(pins_open() && clocks(0) && (op == Op::prepare || digital(0)) &&
                            (reg[0x23E8] >> 8) == 0x39,
                        "4 receiving FIFO without a clock", " ");
            }
        }
        if (offset == 0xE00) {
            REQUIRE((value & 0x7FFFFFFF) == 0x00010000, "2.2 receiver", "0x%08X", value);
            if (was != value && !faulted)
                REQUIRE(!(block[0xE40] & 1) || op == Op::prepare, "receiver moved with its FIFO on", " ");
        }
        block[offset] = value;
        count();
    }

    // ------------------------------------------------ meter
    bool link_up() {
        return pins_open() && playback_open && borrowed && (block[0xE40] & 0xFF) == 0x39 &&
               (reg[0x23E8] >> 8) == 0x39 && clocks(0) && is(0x230C, 0x60, 0) &&
               (reg[0x23E4] & 0x8080) == 0x8080;
    }
    void meter_moment() {
        if ((meter & 0xFFFF) != 5 || now - meter_at < meter_takes || meter_silent) return;
        if (!link_up()) return;
        meter_result = 0x00000A00; // a third lane that nobody uses
        for (int l = 0; l < 2; ++l) {
            const uint8_t number = seen(l).number[reg[0x23E4] >> (8 * l) & 0x7F];
            if (number <= 15)
                meter_result |= static_cast<uint32_t>(number) << (4 * l) | 1u << (28 + l);
            else
                meter_result |= 7u << (4 * l); // nonsense, without the ready bit
        }
    }
    uint32_t meter_read(uint32_t offset) {
        REQUIRE(offset == 0x32C || offset == 0x330, "unknown register of the meter", "0x%03X", offset);
        meter_moment();
        count();
        return offset == 0x32C ? meter : meter_result;
    }
    void meter_write(uint32_t offset, uint32_t value) {
        REQUIRE(offset == 0x32C, "unknown register of the meter", "0x%03X", offset);
        REQUIRE((value & 0xFFFF0000) == (meter & 0xFFFF0000), "meter: upper half", "0x%08X", value);
        const uint32_t low = value & 0xFFFF;
        REQUIRE(low == 4 || low == 5, "meter: value", "0x%08X", value);
        if (low == 5) {
            REQUIRE(!playback && dark() && op == Op::prepare, "M6 measurement", " ");
            REQUIRE(is(0x238E, 1, 0) && is(0x2388, 1, 0) && is(0x2396, 0xBD, 0xBD) && is(0x2512, 0x61, 0) &&
                        is(0x23E0, 1, 0) && (block[0x114] & 1) == 0 && !gate_open &&
                        (block[0x010] >> 31) == 0,
                    "8 off during the measurement", "0x%04X", reg[0x2396]);
            REQUIRE((meter & 0xFFFF) == 4, "meter not off before it runs", " ");
            meter_at = now;
        } else if (meter_clears) {
            meter_result = 0;
        }
        meter = value;
        count();
    }

    // ------------------------------------------------ the caller
    bool borrow_block() {
        if (block_refused) return false;
        ++borrowed;
        return true;
    }
    void return_block() {
        REQUIRE(borrowed > 0, "block given back twice", " ");
        REQUIRE(!channel_busy(), "M4 channel not at rest", " ");
        --borrowed;
    }
    void gate(bool open) {
        REQUIRE(borrowed > 0, "gate without the block", " ");
        if (!open)
            REQUIRE((block[0x114] & 1) == 0 && now - receiver_off_at >= 125, "4 gate closes too early", " ");
        gate_open = open;
        count();
    }
    void interface_on() { interface_running = true; }
    void lanes(bool open) { lanes_open = open; }
    void playback_pins(bool open) {
        REQUIRE(!playback && op == Op::prepare, "playback's pins", " ");
        playback_open = open;
    }
    bool playback_uses_chip() const { return playback; }
    void recording_uses_chip(bool on) {
        if (!on && !faulted) REQUIRE(is(0x2396, 0x38, 0x38) && dark(), "told off too early", " ");
        told = on;
    }

    void playback_starts() {
        for (const Shared &part : shared_parts)
            poke(part.address, part.bits, part.on);
        poke(0x1C9A, 1, 1);
        poke(0x1C9E, 1, 1);
        poke(0x230C, 0x60, 0);
        now += 5000;
        playback = true;
    }
    void playback_stops() {
        playback = false;
        poke(0x230C, 0x60, 0x60);
        if (!told)
            for (const Shared &part : shared_parts)
                poke(part.address, part.bits, part.on ^ part.bits);
        now += 5000;
    }
    void poke(uint16_t a, uint16_t mask, uint16_t value) {
        const uint16_t next = static_cast<uint16_t>((reg[a] & ~mask) | value);
        for (int bit = 0; bit < 16; ++bit)
            if ((reg[a] ^ next) >> bit & 1) since(a)[bit] = now;
        reg[a] = next;
    }
};

struct Bench {
    Model m;
    Microphone<Model> code{m};
    explicit Bench(uint32_t seed) : m(seed) {}

    template <class Call> auto run(Op op, Call call) {
        m.op = op;
        auto result = call();
        m.op = Op::none;
        return result;
    }
    bool prepare(uint64_t limit = 120000) {
        const uint64_t t = m.now;
        const bool good = run(Op::prepare, [&] { return code.prepare(); });
        REQUIRE(m.now - t <= limit * m.slow, "time of prepare", "%llu us", (unsigned long long)(m.now - t));
        return good;
    }
    bool start(uint64_t ring = 0x140000000, uint64_t bytes = 48000) {
        m.want_first = ring;
        m.want_bytes = bytes;
        const uint64_t t = m.now;
        const bool good = run(Op::start, [&] { return code.start(ring, bytes); });
        REQUIRE(m.now - t <= 70000 * m.slow, "time of a start", "%llu us", (unsigned long long)(m.now - t));
        if (good)
            REQUIRE(m.now - t <= (10000 + 2000) * m.slow, "time of a start", "%llu us",
                    (unsigned long long)(m.now - t));
        return good;
    }
    bool tick() {
        const bool good = run(Op::tick, [&] { return code.tick(); });
        m.now += 10000;
        return good;
    }
    void stop() {
        const uint64_t t = m.now;
        run(Op::stop, [&] {
            code.stop();
            return 0;
        });
        REQUIRE(m.now - t <= 5000 * m.slow, "time of stop", "%llu us", (unsigned long long)(m.now - t));
    }
    void is_off() {
        REQUIRE(m.dark(), "M1 microphone left on", "0x%04X 0x%04X", m.reg[0x2508], m.reg[0x2526]);
        REQUIRE(m.is(0x23E0, 0x23, 0x22) || m.is(0x23E0, 3, 2), "off: coupling clock", "0x%04X",
                m.reg[0x23E0]);
        REQUIRE(m.is(0x2512, 0x61, 0), "off: converter clock", "0x%04X", m.reg[0x2512]);
        REQUIRE(m.reg[0x23E4] == 0, "off: test pattern or phases", "0x%04X", m.reg[0x23E4]);
        REQUIRE((m.reg[0x23E8] >> 8) == 0x30 && m.is(0x238E, 3, 0), "off: sender", "0x%04X", m.reg[0x23E8]);
        REQUIRE(m.is(0x2396, 0x38, 0x38), "off: digital power", "0x%04X", m.reg[0x2396]);
        REQUIRE(m.is(0x00DE, 0x0E00, 0) && m.is(0x00E4, 0x3F, 0) && m.is(0x0088, 0xE000, 0) &&
                    m.is(0x008E, 3, 0) && !m.lanes_open && !m.playback_open,
                "off: pins", "0x%04X", m.reg[0x00E4]);
        for (const Shared &part : shared_parts)
            REQUIRE(m.is(part.address, part.bits, m.playback ? part.on : part.on ^ part.bits),
                    m.playback ? "M2 shared part off" : "off: shared part left on", "0x%04X", part.address);
        block_is_off();
        REQUIRE((m.meter & 0xFFFF) == 4 && (m.meter >> 16) == 0xABCD, "off: meter", "0x%08X", m.meter);
    }
    void block_is_off() {
        REQUIRE(m.borrowed == 0 && !m.told, "block kept", "%d", m.borrowed);
        REQUIRE((m.block[0x010] >> 31) == 0 && !m.channel_busy(), "M4 channel left on", " ");
        REQUIRE((m.block[0x114] & 1) == 0 && (m.block[0xE40] & 0xFF) == 0x38 && !m.gate_open, "off: receiver",
                " ");
    }
    void runs() {
        REQUIRE(m.is(0x2508, 0x77C7, 0x5443) && m.reg[0x2526] == 0x21 && m.is(0x238E, 3, 1) &&
                    m.is(0x2388, 1, 1) && m.is(0x2396, 0xBD, 0) && (m.reg[0x23E8] >> 8) == 0x39 &&
                    m.is(0x2512, 0x7F, 0x21) && m.reg[0x2524] == 4,
                "records: registers", "0x%04X", m.reg[0x2508]);
        REQUIRE(m.dma && m.borrowed == 1 && m.told, "records: channel", " ");
    }
    // Both pictures are the ones that the meter showed.
    void pictures() {
        const Lanes &l = code.lanes_result();
        for (int i = 0; i < 43; ++i) {
            const ml::Lane *other = m.sees_inversion ? m.inverted : m.lane;
            REQUIRE(l.plain.lane0.number[i] == m.lane[0].number[i] &&
                        l.plain.lane1.number[i] == m.lane[1].number[i],
                    "measured numbers", "step %d", i);
            REQUIRE(l.inverted.lane0.number[i] == other[0].number[i] &&
                        l.inverted.lane1.number[i] == other[1].number[i],
                    "measured numbers, inverted clock", "step %d", i);
        }
    }
    void foreign() {
        for (int a = 0; a < Model::size; a += 2) {
            const Row *row = row_of(static_cast<uint16_t>(a));
            REQUIRE(((m.before[a] ^ m.reg[a]) & ~(row ? row->bits : 0)) == 0, "bits of others changed",
                    "0x%04X", a);
        }
        for (const BlockRow &row : block_rows)
            REQUIRE(((m.block[row.offset] ^ m.block_before[row.offset]) & ~row.bits) == 0,
                    "bits of others in the block", "0x%03X", row.offset);
    }
};

void plain_story() {
    current_case = "three recordings";
    Bench b(1);
    REQUIRE(!b.start() && b.m.accesses == 0, "start before prepare", " ");
    REQUIRE(b.prepare(), "prepare fails", " ");
    b.is_off();
    const Lanes &l = b.code.lanes_result();
    REQUIRE(l.used.measured && l.used.phase0 == 0 && l.used.phase1 == 0 && l.used.number0 == 3 &&
                l.used.number1 == 3 && l.used.alignment == 0,
            "fixed phases by default", "%d %d", l.used.phase0, l.used.phase1);
    // The log also hears what the choice would have been.
    REQUIRE(!l.differ && l.choice.measured && l.choice.number0 == 4 && l.choice.number1 == 4 &&
                l.choice.room >= 20 && l.stale_plain == 0 && l.stale_inverted == 0,
            "measurement", "room %d", l.choice.room);
    b.pictures();
    REQUIRE(b.m.block[0xE00] == 0x00010000, "receiver after the measurement", "0x%08X", b.m.block[0xE00]);
    uint32_t offset = 0;
    for (int round = 0; round < 3; ++round) {
        REQUIRE(!b.code.position(offset), "position without recording", " ");
        REQUIRE(b.start(), "start fails", " ");
        b.runs();
        const uint32_t n = b.m.accesses;
        REQUIRE(!b.start() && b.m.accesses == n, "second start", " ");
        for (int i = 0; i < 100; ++i) {
            REQUIRE(b.tick(), "tick fails", "%d", i);
            REQUIRE(b.code.position(offset) && offset < 48000 && offset == b.m.place() - 0x40000000u,
                    "position", "%u", offset);
        }
        b.runs();
        b.stop();
        b.is_off();
        REQUIRE(!b.tick(), "tick after stop", " ");
        b.stop();
        b.is_off();
    }
    b.foreign();
    current_case = "a ring that takes one tick";
    REQUIRE(b.start(0x3FFFFF000, 3840), "start fails", " ");
    for (int i = 0; i < 20; ++i)
        REQUIRE(b.tick(), "ring of one tick taken as standing", "%d", i);
    b.stop();
    b.is_off();
    current_case = "waits ten times as long";
    b.m.slow = 10;
    REQUIRE(b.prepare() && b.start() && b.tick(), "slow waits", " ");
    b.stop();
    b.is_off();
}

void random_states() {
    current_case = "10,000 random states";
    for (uint32_t i = 0; i < 10000; ++i) {
        auto b = std::make_unique<Bench>(100 + i);
        b->m.meter_takes = i % 60;
        REQUIRE(b->prepare(), "prepare fails", "seed %u", i);
        b->is_off();
        b->foreign();
        if (i % 50 == 0) {
            REQUIRE(b->start(), "start fails", "seed %u", i);
            b->runs();
            b->stop();
            b->is_off();
            b->foreign();
        }
    }
}

void with_playback() {
    current_case = "playback starts and stops between calls";
    for (uint32_t picture = 0; picture < 64; ++picture) {
        Bench b(2);
        int gap = 0;
        auto between = [&] {
            const bool on = picture >> gap++ & 1;
            if (on && !b.m.playback) b.m.playback_starts();
            if (!on && b.m.playback) b.m.playback_stops();
        };
        REQUIRE(b.prepare(), "prepare fails", " ");
        for (int round = 0; round < 2; ++round) {
            between();
            REQUIRE(b.start(), "start fails", "picture %u", picture);
            b.runs();
            between();
            REQUIRE(b.tick(), "tick fails", " ");
            between();
            b.stop();
            b.is_off();
        }
        b.foreign();
    }
    current_case = "prepare while playback runs";
    Bench b(3);
    b.m.playback_starts();
    b.m.phases = Phases::none;
    REQUIRE(b.prepare(), "prepare fails", " ");
    REQUIRE(!b.code.lanes_result().used.measured, "M6 measurement", " ");
    b.is_off();
    REQUIRE(b.start(), "start fails", " ");
    b.stop();
    b.is_off();
    b.foreign();
}

void failures() {
    current_case = "each write or read fails";
    using F = Model::Fault;
    for (int playback = 0; playback < 2; ++playback)
        for (F fault : {F::fail_once, F::fail_from})
            for (int which = 0; which < 3; ++which) // prepare, start, stop
                for (uint32_t at = 1;; ++at) {
                    auto b = std::make_unique<Bench>(4);
                    Model &m = b->m;
                    if (which != 0) REQUIRE(b->prepare(), "prepare fails", " ");
                    if (playback) {
                        m.playback_starts();
                        if (which == 0) m.phases = Phases::none;
                    }
                    if (which == 2) REQUIRE(b->start(), "start fails", " ");
                    m.writes = 0;
                    m.fault = fault;
                    m.fault_at = at;
                    bool good = true;
                    if (which == 0)
                        good = b->prepare();
                    else if (which == 1)
                        good = b->start();
                    else
                        b->stop();
                    const bool hit = m.faulted;
                    if (which == 1 && good) {
                        REQUIRE(!hit || fault == F::fail_once, "start says yes after a failure", "at %u", at);
                        b->runs();
                        b->stop();
                    }
                    if (hit && which == 1) REQUIRE(!good, "start says yes after a failure", "at %u", at);
                    b->block_is_off();
                    if (fault == F::fail_once) b->is_off();
                    m.fault = F::none;
                    m.faulted = false;
                    if (which == 0) {
                        if (!good) {
                            REQUIRE(!b->start(), "start after a failed prepare", " ");
                            REQUIRE(b->prepare(), "prepare after a failure", "at %u", at);
                        }
                        // One phase that could not be written is a hole, no more.
                        m.phases = b->code.lanes_result().used.measured ? Phases::fixed : Phases::none;
                    }
                    if (at % 2 && which != 0) { // `stop` alone also clears up
                        b->stop();
                        b->is_off();
                    }
                    REQUIRE(b->start(), "start after a failure", "%d at %u", which, at);
                    b->runs();
                    b->stop();
                    b->is_off();
                    b->foreign();
                    if (!hit) break;
                }
}

// A write says "done", but the register stays as it was.
void lost_writes() {
    current_case = "a lost write";
    for (int playback = 0; playback < 2; ++playback)
        for (int which = 1; which < 3; ++which) // start, stop
            for (uint32_t at = 1; at < 200; ++at) {
                Bench b(9);
                REQUIRE(b.prepare(), "prepare fails", " ");
                if (playback) b.m.playback_starts();
                if (which == 2) REQUIRE(b.start(), "start fails", " ");
                b.m.writes = 0;
                b.m.fault = Model::Fault::lost;
                b.m.fault_at = at;
                if (which == 1) {
                    if (b.start()) {
                        const Model &m = b.m;
                        REQUIRE(m.is(0x2508, 0x77C7, 0x5443) && m.reg[0x2526] == 0x21 && m.is(0x238E, 3, 1) &&
                                    m.is(0x2388, 1, 1) && m.is(0x2396, 0xBD, 0) &&
                                    (m.reg[0x23E8] >> 8) == 0x39 && m.is(0x2512, 0x7F, 0x21),
                                "start says yes with wrong registers", "write %u", at);
                        b.stop();
                    }
                } else {
                    b.stop();
                }
                REQUIRE(b.m.dark(), "M1 microphone left on", "lost write %u", at);
                b.block_is_off();
                b.m.fault = Model::Fault::none;
                b.m.faulted = false;
                b.stop(); // clears up what the first one missed
                b.is_off();
                REQUIRE(b.start(), "start after a lost write", "%u", at);
                b.runs();
                b.stop();
                b.is_off();
                b.foreign();
            }
}

void channel_troubles() {
    current_case = "the channel never moves";
    Bench b(5);
    REQUIRE(b.prepare(), "prepare fails", " ");
    b.m.never_moves = true;
    REQUIRE(!b.start(), "standing position not noticed at the start", " ");
    b.is_off();
    b.m.never_moves = false;
    current_case = "an old position in the register";
    for (uint32_t old : {0x7FFF0000u, 0x40000100u, 0x40000000u}) {
        for (uint64_t us : {500, 3500}) {
            b.m.old_position = old;
            b.m.old_us = us;
            b.m.never_moves = true;
            REQUIRE(!b.start(), "one position taken as movement", "0x%08X", old);
            b.is_off();
            b.m.never_moves = false;
            REQUIRE(us > 1000 || b.start(), "start fails", "old position");
            b.stop();
            b.is_off();
        }
    }
    b.m.old_us = 0;
    current_case = "the channel stops later";
    REQUIRE(b.start(), "start fails", " ");
    REQUIRE(b.tick() && b.tick(), "tick fails", " ");
    b.m.stops_after = b.m.now - b.m.dma_since;
    int ticks = 0;
    while (b.tick())
        REQUIRE(++ticks < 10, "standing position not noticed", " ");
    REQUIRE(ticks == 3 || ticks == 2, "three ticks without movement", "%d", ticks);
    b.is_off();
    b.m.stops_after = ~0ull;
    current_case = "a position outside of the ring";
    REQUIRE(b.start() && b.tick(), "start fails", " ");
    b.m.outside = true;
    uint32_t offset = 0;
    REQUIRE(!b.code.position(offset), "position outside of the ring", " ");
    REQUIRE(!b.tick(), "position outside of the ring", "tick");
    b.is_off();
    REQUIRE(!b.start(), "position outside of the ring", "start");
    b.is_off();
    b.m.outside = false;
    current_case = "the channel goes on writing";
    for (uint64_t tail : {50, 200, 1000, 1700}) {
        REQUIRE(b.start(), "start fails", " ");
        b.m.tail_us = tail;
        b.stop(); // return_block looks whether it rests
        b.is_off();
        b.m.never_moves = false;
    }
    b.m.tail_us = 0;
    current_case = "the block is not given, or does not answer";
    b.m.block_refused = true;
    const uint32_t n = b.m.accesses;
    REQUIRE(!b.start() && b.m.accesses == n && !b.m.told, "touched without the block", " ");
    b.m.block_refused = false;
    REQUIRE(b.start(), "start fails", " ");
    b.stop();
}

void rings() {
    current_case = "rings";
    Bench b(6);
    REQUIRE(b.prepare(), "prepare fails", " ");
    const struct {
        uint64_t ring, bytes;
    } bad[] = {{0x140000008, 4096},
               {0x140000001, 4096},
               {0x140000000, 4100},
               {0x140000000, 0},
               {0, 4096},
               {0x0FFFFF000, 0x2000},
               {0x1FFFFFFF0, 32},
               {0x400000000, 4096},
               {0x3FFFFF000, 0x2000},
               {0xFFFFFFFFFFFFFFF0, 32},
               {0x140000000, 0xFFFFFFFFFFFFFFF0},
               {0x140000000, 0x100001000}};
    for (const auto &r : bad) {
        const uint32_t n = b.m.accesses;
        REQUIRE(!b.start(r.ring, r.bytes) && b.m.accesses == n && b.m.borrowed == 0, "bad ring", "0x%llX",
                (unsigned long long)r.ring);
    }
    const struct {
        uint64_t ring, bytes;
    } fine[] = {{0x0FFFFF000, 0x1000}, {0x3FFFF0000, 0x10000}, {0x10, 0x4000}, {0x100000000, 0x8000}};
    for (const auto &r : fine) {
        REQUIRE(b.start(r.ring, r.bytes) && b.tick(), "good ring", "0x%llX", (unsigned long long)r.ring);
        b.stop();
        b.is_off();
    }
}

void halts() {
    current_case = "halt at each point";
    for (int playback = 0; playback < 2; ++playback)
        for (int which = 0; which < 4; ++which) // prepare, start, tick, stop
            for (uint32_t at = 1;; ++at) {
                Bench b(7);
                if (which != 0) REQUIRE(b.prepare(), "prepare fails", " ");
                if (playback) b.m.playback_starts();
                if (which >= 2) REQUIRE(b.start(), "start fails", " ");
                b.m.accesses = 0;
                b.m.fault = Model::Fault::halt_after;
                b.m.fault_at = at;
                bool stopped = false;
                try {
                    if (which == 0)
                        b.prepare();
                    else if (which == 1)
                        b.start();
                    else if (which == 2)
                        b.tick();
                    else
                        b.stop();
                } catch (Halted) {
                    stopped = true;
                }
                b.m.fault = Model::Fault::none;
                b.m.chip_forbidden = true;
                b.m.tail_us = 200;
                b.m.op = Op::halt;
                b.code.halt();
                REQUIRE((which == 0 && !b.m.borrowed) ||
                            ((b.m.block[0x010] >> 31) == 0 && !b.m.channel_busy()),
                        "halt: channel left on", "at %u", at);
                b.code.stop();
                REQUIRE(!b.code.tick(), "halt: tick goes on", " ");
                REQUIRE(!b.code.start(0x140000000, 4096) && !b.code.prepare(), "halt: starts again", " ");
                b.foreign();
                if (!stopped) break;
                if (which == 0 && at > 60) at += 7;
            }
}

// Records once with what is expected.
void record_once(Bench &b, Phases phases) {
    b.m.phases = phases;
    REQUIRE(b.start(), "start fails", " ");
    b.runs();
    b.stop();
    b.is_off();
}

void links() {
    current_case = "the meter does not see the inversion";
    {
        Bench b(8);
        b.code.phases_by_choice(true);
        // The ready bits stay when the meter goes off.
        b.m.meter_clears = false;
        b.m.meter_takes = 8;
        REQUIRE(b.prepare(), "prepare fails", " ");
        REQUIRE(b.code.lanes_result().stale_plain == 42 && b.code.lanes_result().stale_inverted == 43,
                "stale results counted", "%u %u", b.code.lanes_result().stale_plain,
                b.code.lanes_result().stale_inverted);
        b.m.meter_clears = true;
        for (int first = 1; first < 43; first += 3) {
            for (int i = 0; i < 43; ++i) {
                b.m.lane[0].number[i] = i < first ? 3 : 4;
                b.m.lane[1].number[i] = i < 20 ? 3 : 4;
            }
            REQUIRE(b.prepare(), "prepare fails", " ");
            b.pictures();
            const Lanes &l = b.code.lanes_result();
            REQUIRE(!l.differ && l.choice.measured && l.used.phase0 == 0 && l.used.phase1 == 0,
                    "choice used though the meter doesn't see the inversion", " ");
            record_once(b, Phases::fixed);
        }
    }
    current_case = "the meter sees the inversion";
    Bench b(8);
    b.m.sees_inversion = true;
    REQUIRE(b.prepare() && b.code.lanes_result().differ, "difference not seen", " ");
    b.pictures();
    record_once(b, Phases::fixed); // still the default
    b.code.phases_by_choice(true);
    record_once(b, Phases::fixed); // not before the next `prepare`
    REQUIRE(b.prepare(), "prepare fails", " ");
    record_once(b, Phases::choice);
    b.code.phases_by_choice(false);
    record_once(b, Phases::choice);
    REQUIRE(b.prepare(), "prepare fails", " ");
    record_once(b, Phases::fixed);
    b.code.phases_by_choice(true);
    // The choice follows the second picture, and the lanes are not mixed up.
    for (int first = 0; first < 43; ++first)
        for (int second = 0; second < 43; second += 6) {
            for (int i = 0; i < 43; ++i) {
                b.m.inverted[0].number[i] = i < first ? 3 : 4;
                b.m.inverted[1].number[i] = i < second ? 3 : i < second + 15 ? 4 : 6;
            }
            REQUIRE(b.prepare(), "prepare fails", " ");
            b.pictures();
            const Lanes &l = b.code.lanes_result();
            REQUIRE(l.used.measured == (first != 0) && l.choice.measured == l.used.measured,
                    "measured or not", "%d %d", first, second);
            record_once(b, first != 0 ? Phases::choice : Phases::none);
        }
    // Different numbers: alignment, in both directions.
    for (int turn = 0; turn < 2; ++turn) {
        for (int i = 0; i < 43; ++i) {
            b.m.inverted[turn].number[i] = i < 20 ? 3 : 4;
            b.m.inverted[1 - turn].number[i] = i < 20 ? 7 : 9;
        }
        REQUIRE(b.prepare() && b.code.lanes_result().used.alignment != 0, "alignment", " ");
        record_once(b, Phases::choice);
    }
    current_case = "steps without an answer";
    b.code.phases_by_choice(false);
    b.m.lane[0].number[30] = ml::no_answer;
    REQUIRE(b.prepare(), "prepare fails", " ");
    b.pictures();
    record_once(b, Phases::fixed);
    b.m.lane[1].number[0] = 5; // differs at step 0
    REQUIRE(b.prepare() && !b.code.lanes_result().used.measured, "different numbers at step 0", " ");
    record_once(b, Phases::none);
    b.m.lane[1].number[0] = ml::no_answer;
    REQUIRE(b.prepare() && !b.code.lanes_result().used.measured, "no answer at step 0", " ");
    record_once(b, Phases::none);
    b.m.meter_silent = true;
    b.m.notes[static_cast<int>(What::link_no_answer)] = 0;
    for (bool by_choice : {false, true}) {
        b.code.phases_by_choice(by_choice);
        REQUIRE(b.prepare() && !b.code.lanes_result().used.measured, "measured without an answer", " ");
        b.is_off();
        record_once(b, Phases::none);
    }
    REQUIRE(b.m.notes[static_cast<int>(What::link_no_answer)] == 4, "missing answer not noted", " ");
    b.foreign();
}

void odd_while_off() {
    current_case = "reads oddly while off";
    Bench b(10);
    b.m.odd = 1;
    REQUIRE(b.prepare(), "a remark counts", " ");
    REQUIRE(b.m.notes[static_cast<int>(What::reads_not_off)] != 0, "a remark is not noted", " ");
    b.is_off();
    for (int i = 0; i < 3; ++i) {
        REQUIRE(b.start() && b.tick(), "a remark counts", "start");
        b.stop();
        b.is_off();
    }
    current_case = "reads \"on\" while off";
    for (uint16_t address :
         {uint16_t{0x2508}, uint16_t{0x2526}, uint16_t{0x238E}, uint16_t{0x230C}, uint16_t{0x2396}}) {
        b.m.odd = address;
        REQUIRE(!b.prepare(), "still on, but not a failure", "0x%04X", address);
        REQUIRE(!b.start(), "start after a failed prepare", " ");
        b.m.odd = 0;
        REQUIRE(b.prepare(), "prepare fails", " ");
        // With playback the shared registers don't count.
        const bool shared = address == 0x230C || address == 0x2396;
        if (shared) {
            b.m.phases = Phases::none;
            b.m.playback_starts();
            b.m.odd = address;
            REQUIRE(b.prepare(), "shared register counts with playback", "0x%04X", address);
            b.m.odd = 0;
            b.m.playback_stops();
            b.m.phases = Phases::fixed;
            REQUIRE(b.prepare(), "prepare fails", " ");
        }
    }
    b.foreign();
    current_case = "the channel does not go off";
    REQUIRE(b.start(), "start fails", " ");
    b.m.channel_sticks = true;
    b.stop();
    REQUIRE(!b.start(), "channel still on, but not a failure", " ");
    b.m.channel_sticks = false;
    REQUIRE(b.start(), "start fails", " ");
    b.stop();
    b.is_off();
}

} // namespace

int main() {
    plain_story();
    rings();
    links();
    channel_troubles();
    with_playback();
    halts();
    failures();
    lost_writes();
    odd_while_off();
    random_states();
    std::printf("microphone: all cases pass\n");
}
