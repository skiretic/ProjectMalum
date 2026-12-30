// SPDX-License-Identifier: MIT
// Test of mt6893_twowire.hpp on a model of the controller, its DMA channel, the
// memory between them and a chip, in simulated time. The model is made from
// section 2 of the sheet and stops the test on anything the sheet forbids.

#include "mt6893_twowire.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <random>
#include <utility>
#include <vector>

using namespace malum::mt6893_twowire;

namespace {

const char *g_case = "";

[[noreturn]] void fail(const char *why, uint64_t detail = 0) {
    std::printf("FAILED [%s]: %s (0x%llx)\n", g_case, why, static_cast<unsigned long long>(detail));
    std::exit(1);
}
void require(bool ok, const char *why, uint64_t detail = 0) {
    if (!ok) fail(why, detail);
}

constexpr uint64_t kNever = UINT64_MAX;
constexpr uint64_t kUs = 1000, kMs = 1000 * kUs; // the model counts nanoseconds
constexpr size_t kFifoDepth = 8;

enum class Fault { None, NobodyThere, NoAckAt, LostAt, Silent };
enum class Gentle { Works, BitStays, BitFallsOnly };

// What goes wrong in the next transaction.
struct Script {
    Fault fault = Fault::None;
    size_t at = 0;                   // byte of the first part at which it happens
    bool completed_together = false; // "completed" in the same moment as "no acknowledge"
    uint64_t hold_us = 0;            // the chip holds the clock line before its first byte
    bool channel_sticks = false;     // the channel never finishes its last step
    uint64_t store_lag_us = 3;       // how long after the bus the last byte reaches memory
    bool stores_late = false;        // a channel left running writes 25 ms after the start
    uint16_t extra_events = 0;       // shown together with "completed"
};

struct Part {
    unsigned chip;
    bool receive;
    std::vector<uint8_t> bytes;
};

struct Hardware {
    // --- settings of a test ---
    Script script;
    bool reset_clears_timing = false;
    Gentle gentle = Gentle::Works;
    bool hard_works = true;
    bool handshake_resets_allowed = false;
    uint64_t byte_ns = 90 * kUs;
    uint64_t away_at = kNever; // the thread loses the processor for 50 ms before this operation
    std::mt19937 random{1};

    // --- what tests look at ---
    std::vector<Part> parts;
    unsigned starts = 0, stops = 0, transactions = 0, controller_resets = 0, hard_resets = 0;
    uint64_t ops = 0, now = 5 * kMs;
    bool in_call = false;

    // --- memory: what the processor sees and what the devices see ---
    uint64_t base;
    std::vector<uint8_t> cpu, cpu_seen, dev;

    // --- controller ---
    std::map<uint32_t, uint16_t> reg;
    const std::map<uint32_t, uint16_t> timing{{0x20, 0x0123}, {0x28, 0x0456}, {0x2C, 0x0789}, {0x30, 0x1000},
                                              {0x3C, 0x0abc}, {0x48, 0x0004}, {0x90, 0x0077}};
    uint16_t events = 0;
    std::deque<uint8_t> fifo;
    bool controller_held = false;
    enum class Phase { Idle, Address, Data, PartDone, Stopping, Dead } phase = Phase::Idle;
    uint64_t bus_at = kNever;
    size_t part_index = 0, position = 0;
    uint16_t late_events = 0;
    bool healthy = true;

    // --- channel ---
    std::map<uint32_t, uint32_t> dma;
    bool channel_busy = false, foreign = false, finishing = false;
    uint64_t dma_at = kNever, gentle_at = 0, gentle_ends = kNever, hard_at = 0, channel_started = 0;
    uint32_t reset_bits = 0;
    size_t fetched = 0, stored = 0;

    explicit Hardware(uint64_t base_address)
        : base(base_address), cpu(kLeastMemory, 0xC5), cpu_seen(cpu), dev(cpu) {
        for (auto [o, v] : timing)
            reg[o] = v;
        reg[0x34] = 3;
    }

    bool unstoppable() const { return gentle != Gentle::Works && !hard_works; }

    // --- time ---
    void advance(uint64_t ns) {
        const uint64_t until = now + ns;
        for (;;) {
            const uint64_t next = std::min({bus_at, dma_at, gentle_ends});
            if (next > until) break;
            now = std::max(now, next);
            if (next == gentle_ends) {
                gentle_ends = kNever;
                reset_bits &= ~1u;
                if (gentle == Gentle::Works) stop_channel();
            } else if (next == bus_at) {
                bus_step();
            } else {
                dma_step();
            }
        }
        now = until;
    }
    void operation(uint64_t cost_ns) {
        require(in_call, "access outside a call");
        if (ops++ == away_at) advance(50 * kMs);
        require(ops < 20'000, "no end in sight");
        advance(cost_ns);
    }

    // --- the bus and the chip ---
    bool joined() const { return (reg.at(0x10) & 0x10) != 0; }
    bool part_receives() const { return joined() ? part_index == 1 : (reg.at(0x04) & 1) != 0; }
    size_t part_count() { return joined() && part_index == 1 ? reg[0x44] : reg[0x14]; }

    void end_with_error(uint16_t now_shown, uint16_t shown_after_stop) {
        events |= now_shown;
        late_events = shown_after_stop;
        phase = Phase::Stopping;
        bus_at = now + 30 * kUs;
    }
    bool fault_here(Fault f, size_t at) const {
        return script.fault == f && part_index == 0 && script.at == at;
    }

    void bus_step() {
        switch (phase) {
        case Phase::Address:
            ++starts;
            parts.push_back({static_cast<unsigned>(reg[0x04] >> 1), part_receives(), {}});
            position = 0;
            if (script.fault == Fault::NobodyThere) {
                return end_with_error(script.completed_together ? 3 : 2, 1);
            }
            phase = Phase::Data;
            bus_at = now + byte_ns + (part_index == 0 ? script.hold_us * kUs : 0);
            return;
        case Phase::Data: {
            if (fault_here(Fault::Silent, position)) {
                healthy = false;
                phase = Phase::Dead;
                bus_at = kNever;
                return;
            }
            if (fault_here(Fault::LostAt, position)) return end_with_error(8, 0);
            Part &part = parts.back();
            if (part.receive) {
                if (fifo.size() >= kFifoDepth) {
                    bus_at = now + kUs;
                    return;
                }
                part.bytes.push_back(static_cast<uint8_t>(random()));
                fifo.push_back(part.bytes.back());
            } else {
                if (fifo.empty()) {
                    bus_at = now + kUs;
                    return;
                }
                part.bytes.push_back(fifo.front());
                fifo.pop_front();
                if (fault_here(Fault::NoAckAt, position)) {
                    return end_with_error(script.completed_together ? 3 : 2, 1);
                }
            }
            bus_at = now + byte_ns;
            if (++position == part_count()) {
                if (++part_index < reg[0x18]) {
                    phase = Phase::Address; // repeated START
                } else {
                    phase = Phase::PartDone;
                    bus_at = now + 5 * kUs;
                }
            }
            return;
        }
        case Phase::PartDone:
            // "A part is done" comes first: it must not be taken for the end.
            if (reg[0x24] & 0x4000) events |= 0x10;
            phase = Phase::Stopping;
            late_events = static_cast<uint16_t>(1 | script.extra_events);
            bus_at = now + 30 * kUs;
            return;
        case Phase::Stopping:
            ++stops;
            events |= late_events;
            reg[0x24] = 0;
            phase = Phase::Idle;
            bus_at = kNever;
            return;
        case Phase::Idle:
        case Phase::Dead:
            fail("model: step without a transaction");
        }
    }

    // --- the channel ---
    void stop_channel() {
        channel_busy = false;
        finishing = false;
        dma_at = kNever;
    }
    uint64_t address(uint32_t low, uint32_t high) { return (uint64_t{dma[high]} << 32) | dma[low]; }
    uint8_t &device_byte(uint64_t at) {
        require(in_call || unstoppable(), "the channel uses the buffer after the return");
        require(at >= base && at - base < dev.size(), "the channel leaves the memory", at);
        return dev[at - base];
    }
    void dma_step() {
        const uint32_t dir = dma[0x18];
        const bool turns = (dir & 0x200) != 0;
        const bool sends = turns || (dir & 1) == 0;
        const bool stores = turns || (dir & 1) != 0;
        dma_at = now + kUs;

        if (script.stores_late && phase == Phase::Dead && stores && now >= channel_started + 25 * kMs) {
            device_byte(address(0x20, 0x58)) = 0xEE;
        }
        if (foreign) { // some other system's transfer, not in our memory
            if (sends && dma[0x24] != 0 && fifo.size() < kFifoDepth) {
                fifo.push_back(0x99);
                --dma[0x24];
            }
            if (stores && dma[0x28] != 0 && !fifo.empty()) {
                fifo.pop_front();
                --dma[0x28];
            }
        } else if (sends && dma[0x24] != 0) {
            if (fifo.size() >= kFifoDepth) return;
            fifo.push_back(device_byte(address(0x1C, 0x54) + fetched++));
            --dma[0x24];
        } else if (stores && dma[0x28] != 0 && !fifo.empty()) {
            // In a joined transaction the FIFO holds sent bytes until the turn.
            if (turns && part_index == 0) return;
            if (dma[0x28] == 1 && !finishing) {
                finishing = true;
                dma_at = script.channel_sticks ? kNever : now + script.store_lag_us * kUs;
                return;
            }
            device_byte(address(0x20, 0x58) + stored++) = fifo.front();
            fifo.pop_front();
            --dma[0x28];
        }
        const bool all = (!sends || dma[0x24] == 0) && (!stores || dma[0x28] == 0);
        if (all && !(script.channel_sticks && !foreign)) {
            dma[0x00] |= stores ? 2u : 1u;
            stop_channel();
        }
    }

    // --- controller window ---
    uint16_t rd16(uint32_t o) {
        operation(100);
        static constexpr uint32_t known[] = {0x04, 0x08, 0x0C, 0x10, 0x14, 0x18, 0x1C, 0x20, 0x24, 0x28,
                                             0x2C, 0x30, 0x34, 0x38, 0x3C, 0x44, 0x48, 0x50, 0x90, 0xE4};
        require(std::count(std::begin(known), std::end(known), o) == 1, "read of an unknown register", o);
        return o == 0x0C ? events : reg[o];
    }
    void wr16(uint32_t o, uint16_t v) {
        operation(100);
        const auto only = [&](uint16_t mask) {
            require((v & ~mask) == 0, "unknown bits written", (uint64_t{o} << 16) | v);
        };
        if (o != 0x50 && o != 0x08 && o != 0x0C && o != 0x34) {
            require(!controller_held, "write to a controller in reset", o);
        }
        if (timing.count(o)) {
            require(v == timing.at(o), "timing changed", o);
            require(phase == Phase::Idle, "timing written during a transaction");
            reg[o] = v;
            return;
        }
        switch (o) {
        case 0x08:
            only(0x1F);
            break;
        case 0x0C:
            only(0x1FF);
            events &= static_cast<uint16_t>(~v);
            return;
        case 0x04:
            only(0xFF);
            break;
        case 0x10:
            only(0x33E);
            break;
        case 0x14:
        case 0x44:
            break;
        case 0x18:
            only(0xFF);
            break;
        case 0x34:
            only(3);
            break;
        case 0x38:
            only(1);
            if (v & 1) {
                require(!channel_busy || unstoppable(), "FIFO emptied under a running channel");
                require(phase == Phase::Idle, "FIFO emptied during a transaction");
                fifo.clear();
            }
            return;
        case 0x50:
            only(handshake_resets_allowed ? 0x21 : 0x01);
            if (v & 1) reset_controller();
            controller_held = v != 0;
            return;
        case 0x24:
            start_bus(v);
            return;
        default:
            fail("write to an unknown register", o);
        }
        require(phase == Phase::Idle || o == 0x08 || o == 0x34, "description changed during a transaction",
                o);
        reg[o] = v;
    }
    void reset_controller() {
        require(phase != Phase::Stopping, "the reset cuts off a STOP");
        require(phase == Phase::Idle || !healthy, "reset during a healthy transaction");
        ++controller_resets;
        phase = Phase::Idle;
        bus_at = kNever;
        reg[0x24] = 0;
        if (reset_clears_timing) {
            for (auto [offset, value] : timing)
                reg[offset] = 0;
            reg[0x34] = 0;
        }
    }
    void start_bus(uint16_t v) {
        require(phase == Phase::Idle, "start during a transaction");
        require(events == 0, "start with old events", events);
        require(reg[0x08] == 0x1F, "start with an untried event mask", reg[0x08]);
        require(reg[0x34] == 3, "start without open drain");
        for (auto [offset, value] : timing)
            require(reg[offset] == value, "start without timing", offset);
        const bool two = reg[0x18] == 2;
        require(two || reg[0x18] == 1, "number of parts", reg[0x18]);
        require(reg[0x10] == (two ? 0x33E : 0x32C), "untried control bits", reg[0x10]);
        require(v == (two ? 0x0001 : 0x4001), "untried start bits", v);
        require(!two || (reg[0x04] & 1) == 0, "a joined transaction starts with a send");
        require(reg[0x14] != 0 && (!two || reg[0x44] != 0), "length 0");
        ++transactions;
        reg[0x24] = v;
        phase = Phase::Address;
        part_index = 0;
        healthy = true;
        bus_at = now + byte_ns;
    }

    // --- channel window ---
    uint32_t rd32(uint32_t o) {
        operation(100);
        static constexpr uint32_t known[] = {0x00, 0x04, 0x08, 0x0C, 0x18, 0x1C,
                                             0x20, 0x24, 0x28, 0x54, 0x58};
        require(std::count(std::begin(known), std::end(known), o) == 1, "read of an unknown channel register",
                o);
        return o == 0x08 ? channel_busy : o == 0x0C ? reset_bits : dma[o];
    }
    void wr32(uint32_t o, uint32_t v) {
        operation(100);
        const auto only = [&](uint32_t mask) {
            require((v & ~mask) == 0, "unknown channel bits written", (uint64_t{o} << 32) | v);
        };
        switch (o) {
        case 0x00:
            require(v == 0, "the flags are cleared with 0");
            break;
        case 0x04:
            require(v == 0, "the channel's interrupt stays off");
            break;
        case 0x08:
            require(v == 1, "channel start value", v);
            return start_channel();
        case 0x0C:
            return reset_channel(v);
        case 0x18:
            only(0x215);
            break;
        case 0x1C:
        case 0x20:
            break;
        case 0x24:
        case 0x28:
            only(0xFFFF);
            break;
        case 0x54:
        case 0x58:
            only(0xF);
            break;
        default:
            fail("write to an unknown channel register", o);
        }
        require(!channel_busy || o < 0x08, "description changed under a running channel", o);
        dma[o] = v;
    }
    void start_channel() {
        require(!channel_busy, "start of a busy channel");
        require(reset_bits == 0, "start of a channel in reset");
        require(fifo.empty(), "start with old bytes in the FIFO");
        require((dma[0x18] & 0x14) == 0x14, "channel not set up for I2C");
        require(dma[0x18] == 0x14 || dma[0x18] == 0x15 || dma[0x18] == 0x214, "direction", dma[0x18]);
        require(address(0x1C, 0x54) / 64 != address(0x20, 0x58) / 64, "both ways in one cache line");
        channel_busy = true;
        foreign = finishing = false;
        fetched = stored = 0;
        channel_started = now;
        dma_at = now + kUs;
    }
    void reset_channel(uint32_t v) {
        require((v & ~(handshake_resets_allowed ? 7u : 3u)) == 0, "unknown channel reset", v);
        if ((reset_bits & 2) && !(v & 2)) {
            require(now >= hard_at + 10 * kUs, "hard reset taken back too soon");
        }
        if ((v & 2) && !(reset_bits & 2)) {
            require(gentle_at != 0 && now >= gentle_at + 90 * kUs,
                    "hard reset before the gentle one had its time");
            ++hard_resets;
            hard_at = now;
            if (hard_works) stop_channel();
        }
        gentle_ends = kNever;
        if (v & 1) {
            gentle_at = now;
            if (gentle != Gentle::BitStays) gentle_ends = now + 2 * kUs;
        }
        reset_bits = v;
    }

    // --- time as the class sees it ---
    uint64_t now_us() {
        operation(20);
        return now / kUs;
    }
    void spin_us(uint32_t n) { operation(n * kUs); }
    void sleep_ms(uint32_t n) { operation(n * kMs + random() % 300 * kUs); }
    void barrier() {
        operation(20);
        // What the processor wrote goes out, what the channel stored comes in.
        for (size_t i = 0; i < cpu.size(); ++i) {
            if (cpu[i] != cpu_seen[i]) dev[i] = cpu[i];
            cpu[i] = cpu_seen[i] = dev[i];
        }
    }

    // A transaction that another system began and that is still running.
    void leave_running_receive(uint16_t count) {
        reg[0x04] = 0x55;
        reg[0x10] = 0x32C;
        reg[0x14] = count;
        reg[0x18] = 1;
        events = 0;
        reg[0x08] = 0x1F;
        dma[0x18] = 0x15;
        dma[0x28] = count;
        start_bus(0x4001);
        channel_busy = foreign = true;
        dma_at = now + kUs;
    }
    void leave_mess() {
        events = 0x1FF;
        fifo.assign(kFifoDepth, 0x99);
        dma[0x00] = 3;
        dma[0x04] = 3;
        dma[0x18] = 0x14;
        dma[0x24] = 100;
        channel_busy = foreign = true;
        dma_at = now + kUs;
        reg[0x34] = 0;
    }
};

template <bool Handshake = false> struct Bench {
    Hardware hw;
    Bus<Hardware, Hardware, Hardware, Handshake> bus;

    explicit Bench(uint64_t base = 0x9'8765'4300, bool reset_clears = false)
        : hw(base), bus(hw, hw, hw, Memory{hw.cpu.data(), base, hw.cpu.size()}) {
        hw.reset_clears_timing = reset_clears;
        hw.handshake_resets_allowed = Handshake;
    }

    bool make_idle() {
        hw.ops = 0;
        hw.in_call = true;
        const bool ok = bus.make_idle();
        hw.in_call = false;
        return ok;
    }

    // Runs one errand and checks everything that must hold whatever happened.
    Verdict go(size_t out_count, size_t in_count, bool may_sleep = false, unsigned chip = 0x2A) {
        std::vector<uint8_t> out(out_count), in(in_count);
        for (auto &b : out)
            b = static_cast<uint8_t>(hw.random());
        for (auto &b : in)
            b = static_cast<uint8_t>(hw.random());
        const std::vector<uint8_t> before = in;
        const unsigned transactions = hw.transactions, starts = hw.starts, stops = hw.stops;
        hw.parts.clear();
        hw.ops = 0;
        const uint64_t began = hw.now;
        hw.in_call = true;
        const Verdict v = bus.carry_out({chip, out.data(), out_count, in.data(), in_count, may_sleep});
        hw.in_call = false;
        took_us = (hw.now - began) / kUs;

        require(hw.reg[0x08] == 0, "events still unmasked after the return");
        require(hw.transactions <= transactions + 1, "sent again");
        const size_t wanted = out_count && in_count ? 2 : 1;
        if (v == Verdict::Done) {
            require(hw.parts.size() == wanted && hw.starts == starts + wanted, "one START per part");
            require(hw.stops == stops + 1, "one STOP");
            require((bus.last_events() & 0xF) == 1, "events of a good errand", bus.last_events());
            if (out_count) require(hw.parts.front().bytes == out, "wrong bytes sent");
            if (in_count) require(hw.parts.back().bytes == in, "wrong bytes received");
        } else {
            require(in == before, "`in` changed without Done");
        }
        for (const Part &p : hw.parts) {
            require(p.chip == chip, "wrong chip", p.chip);
            // Also after a failure: whatever the chip did take was meant for it.
            if (!p.receive) {
                require(p.bytes.size() <= out.size() &&
                            std::equal(p.bytes.begin(), p.bytes.end(), out.begin()),
                        "stray bytes sent");
            }
        }
        if (!hw.parts.empty()) require(hw.parts[0].receive == (out_count == 0), "wrong direction");
        return v;
    }
    void expect(Verdict wanted, size_t out_count, size_t in_count, bool may_sleep = false) {
        const Verdict v = go(out_count, in_count, may_sleep);
        require(v == wanted, "verdict", static_cast<uint64_t>(v));
    }
    // After a failure: rest, then a good errand of each kind, late effects included.
    void expect_usable() {
        const uint64_t away = std::exchange(hw.away_at, kNever);
        hw.advance(60 * kMs); // with the old script: what comes late still comes
        hw.script = {};
        expect(Verdict::Done, 3, 0);
        expect(Verdict::Done, 0, 7);
        expect(Verdict::Done, 1, 16);
        hw.away_at = away;
    }

    uint64_t took_us = 0;
};

struct Shape {
    size_t out, in;
};
constexpr Shape kGood[] = {{1, 0},  {2, 0},  {32, 0}, {0, 1},  {0, 7},
                           {0, 21}, {0, 32}, {1, 1},  {1, 16}, {32, 32}};
constexpr Shape kKinds[] = {{12, 0}, {0, 12}, {2, 12}};

template <bool H> void good_errands(bool clears) {
    g_case = "good errands, also across 4 GB and just below 64 GB";
    for (uint64_t base :
         {uint64_t{0x4000'0000}, uint64_t{0x1'2345'6780}, uint64_t{0xFFFF'FFC0}, uint64_t{0xF'FFFF'FF00}}) {
        Bench<H> b(base, clears);
        require(b.make_idle(), "make_idle");
        require(b.make_idle(), "make_idle on an idle bus");
        for (Shape s : kGood) {
            for (bool sleep : {false, true})
                b.expect(Verdict::Done, s.out, s.in, sleep);
        }
        b.hw.byte_ns = 23 * kUs; // 400 kHz
        for (Shape s : kGood)
            b.expect(Verdict::Done, s.out, s.in);
        require(b.hw.controller_resets == 0, "a healthy bus was reset");
    }
    g_case = "the first errand without make_idle";
    Bench<H> b(0x4000'0000, clears);
    b.hw.leave_mess();
    b.expect(Verdict::Done, 1, 4);
}

template <bool H> void failures(bool clears) {
    struct Named {
        const char *name;
        Script script;
        Verdict verdict;
    };
    const Named cases[] = {
        {"nobody has this address", {.fault = Fault::NobodyThere}, Verdict::NoReply},
        {"nobody, with completed",
         {.fault = Fault::NobodyThere, .completed_together = true},
         Verdict::NoReply},
        {"arbitration lost", {.fault = Fault::LostAt, .at = 1}, Verdict::LostBus},
        {"no event ever", {.fault = Fault::Silent, .at = 1}, Verdict::TimedOut},
        {"no event ever, late store",
         {.fault = Fault::Silent, .at = 1, .stores_late = true},
         Verdict::TimedOut},
        {"completed with a bus error", {.extra_events = 0x100}, Verdict::TimedOut},
        {"the chip holds the clock for 5 ms", {.hold_us = 5000}, Verdict::Done},
        {"the channel stores 0.8 ms late", {.store_lag_us = 800}, Verdict::Done},
    };
    for (const Named &c : cases) {
        g_case = c.name;
        for (Gentle g : {Gentle::Works, Gentle::BitStays, Gentle::BitFallsOnly}) {
            for (Shape s : kKinds) {
                for (bool sleep : {false, true}) {
                    Bench<H> b(0x9'8765'4300, clears);
                    b.hw.gentle = g;
                    require(b.make_idle(), "make_idle");
                    b.hw.script = c.script;
                    b.expect(c.verdict, s.out, s.in, sleep);
                    if (c.script.fault == Fault::Silent) {
                        require(b.took_us >= 20'000 && b.took_us < 22'500, "time until TimedOut", b.took_us);
                    }
                    b.expect_usable();
                }
            }
        }
    }
    g_case = "no acknowledge in the middle of a send";
    for (size_t at : {0u, 1u, 5u, 11u}) {
        for (bool together : {false, true}) {
            for (size_t in : {0u, 4u}) {
                Bench<H> b(0x9'8765'4300, clears);
                b.hw.script = {.fault = Fault::NoAckAt, .at = at, .completed_together = together};
                b.expect(Verdict::NoReply, 12, in);
                require((b.bus.last_events() & 2) != 0, "last_events", b.bus.last_events());
                b.expect_usable();
            }
        }
    }
    g_case = "completed, but the channel stays busy";
    for (Shape s : kKinds) {
        Bench<H> b(0x9'8765'4300, clears);
        b.hw.script = {.channel_sticks = true};
        b.expect(s.in ? Verdict::NotStored : Verdict::Done, s.out, s.in);
        b.expect_usable();
    }
    g_case = "completed, but the last byte would be stored 5 ms later";
    for (Shape s : {kKinds[1], kKinds[2]}) {
        Bench<H> b(0x9'8765'4300, clears);
        b.hw.script = {.store_lag_us = 5000};
        b.expect(Verdict::NotStored, s.out, s.in);
        b.expect_usable(); // the model refuses a store after the return
    }
    g_case = "stray byte and old events between two errands";
    for (Shape s : kKinds) {
        Bench<H> b(0x9'8765'4300, clears);
        b.expect(Verdict::Done, s.out, s.in);
        b.hw.fifo.push_back(0x99);
        b.hw.events = 0x1F;
        b.expect(Verdict::Done, s.out, s.in);
    }
}

// The thread loses the processor for 50 ms before any one of its operations.
template <bool H> void thread_away(bool clears) {
    struct Named {
        const char *name;
        Script script;
        Verdict verdict;
    };
    const Named cases[] = {
        {"away for 50 ms, good errand", {}, Verdict::Done},
        {"away for 50 ms, clock held", {.hold_us = 5000}, Verdict::Done},
        {"away for 50 ms, slow store", {.store_lag_us = 300}, Verdict::Done},
        {"away for 50 ms, no reply", {.fault = Fault::NobodyThere}, Verdict::NoReply},
        {"away for 50 ms, silence", {.fault = Fault::Silent, .at = 1}, Verdict::TimedOut},
    };
    for (const Named &c : cases) {
        g_case = c.name;
        for (Shape s : kKinds) {
            for (bool sleep : {false, true}) {
                // A long wait has thousands of equal looks; the ends of it matter.
                for (uint64_t at = 0;; at += (at > 150 && !sleep ? 37 : 1)) {
                    Bench<H> b(0x9'8765'4300, clears);
                    require(b.make_idle(), "make_idle");
                    b.hw.byte_ns = 23 * kUs;
                    b.hw.script = c.script;
                    b.hw.away_at = at;
                    b.expect(c.verdict, s.out, s.in, sleep);
                    const bool past_the_end = b.hw.ops <= at;
                    b.expect_usable();
                    if (past_the_end) break;
                }
            }
        }
    }
}

template <bool H> void coming_to_rest(bool clears) {
    for (Gentle g : {Gentle::Works, Gentle::BitStays, Gentle::BitFallsOnly}) {
        g_case = "old events, a full FIFO and a busy channel";
        Bench<H> b(0x9'8765'4300, clears);
        b.hw.gentle = g;
        b.hw.leave_mess();
        require(b.make_idle(), "make_idle");
        require((b.hw.hard_resets != 0) == (g != Gentle::Works), "hard reset only when needed");
        require(b.hw.events == 0 && b.hw.fifo.empty() && !b.hw.channel_busy && b.hw.reg[0x34] == 3,
                "not at rest");
        require(b.hw.dma[0x04] == 0, "the channel's interrupt is on");
        b.expect(Verdict::Done, 0, 7);
        b.expect_usable();
    }
    g_case = "another system's transaction still runs";
    {
        Bench<H> b(0x9'8765'4300, clears);
        b.hw.leave_running_receive(30);
        require(b.make_idle(), "make_idle"); // the model refuses a reset here
        b.expect_usable();
    }
    g_case = "another system's transaction hangs";
    {
        Bench<H> b(0x9'8765'4300, clears);
        b.hw.script = {.fault = Fault::Silent, .at = 2};
        b.hw.leave_running_receive(30);
        require(b.make_idle(), "make_idle");
        b.expect_usable();
    }
    g_case = "another system left the hard reset set";
    {
        Bench<H> b(0x9'8765'4300, clears);
        b.hw.reset_bits = 2;
        require(b.make_idle(), "make_idle");
        b.expect_usable();
    }
    g_case = "no reset has an effect";
    for (Gentle g : {Gentle::BitStays, Gentle::BitFallsOnly}) {
        Bench<H> b(0x9'8765'4300, clears);
        b.hw.gentle = g;
        b.hw.hard_works = false;
        b.hw.leave_mess();
        require(!b.make_idle(), "make_idle says true");
        for (Shape s : kKinds)
            b.expect(Verdict::TimedOut, s.out, s.in);
        require(b.hw.transactions == 0 && b.bus.last_events() == 0, "started all the same");
        b.hw.hard_works = true; // it comes back later
        b.expect_usable();
    }
    g_case = "the channel hangs for good during an errand";
    {
        Bench<H> b(0x9'8765'4300, clears);
        require(b.make_idle(), "make_idle");
        b.hw.gentle = Gentle::BitStays;
        b.hw.hard_works = false;
        b.hw.script = {.channel_sticks = true};
        b.expect(Verdict::NotStored, 1, 4);
        const unsigned so_far = b.hw.transactions;
        b.expect(Verdict::TimedOut, 1, 4);
        require(b.hw.transactions == so_far, "start with a hanging channel");
    }
}

void malformed() {
    g_case = "malformed errands";
    Bench<> b;
    uint8_t bytes[64] = {};
    const Errand bad[] = {
        {.chip = 0x10},
        {.chip = 0x10, .out = bytes, .in = bytes},
        {.chip = 0x80, .out = bytes, .out_count = 1},
        {.chip = 0x110, .out = bytes, .out_count = 1},
        {.chip = 0x10, .out = bytes, .out_count = 33},
        {.chip = 0x10, .in = bytes, .in_count = 33},
        {.chip = 0x10, .out = bytes, .out_count = 1, .in = bytes, .in_count = 33},
        {.chip = 0x10, .out_count = 1},
        {.chip = 0x10, .in_count = 1},
        {.chip = 0x10, .out = bytes, .out_count = 1, .in_count = 1},
        {.chip = 0x10, .out_count = 1, .in = bytes, .in_count = 1},
    };
    for (const Errand &e : bad) {
        // in_call is false: the model stops the test at the first access.
        require(b.bus.carry_out(e) == Verdict::Malformed, "accepted");
    }
    require(b.hw.ops == 0, "registers touched");
    require(b.go(1, 1, false, 0x7F) == Verdict::Done && b.go(1, 1, false, 0) == Verdict::Done,
            "chips 0 and 0x7F");

    g_case = "unsuitable memory";
    for (Memory m : {Memory{nullptr, 0x1000, 256}, Memory{b.hw.cpu.data(), 0x1020, 256},
                     Memory{b.hw.cpu.data(), 0x1000, 255}, Memory{b.hw.cpu.data(), 0x10'0000'0000, 256}}) {
        Bus<Hardware, Hardware, Hardware> bus(b.hw, b.hw, b.hw, m);
        const unsigned so_far = b.hw.transactions;
        b.hw.in_call = true;
        b.hw.ops = 0;
        require(!bus.make_idle(), "make_idle says true");
        require(bus.carry_out({.chip = 1, .out = bytes, .out_count = 1}) == Verdict::TimedOut, "verdict");
        b.hw.in_call = false;
        require(b.hw.transactions == so_far, "started all the same");
    }
}

template <bool H> void random_errands(bool clears) {
    g_case = "random errands with random faults";
    std::mt19937 dice(clears ? 77 : 78);
    const auto one_in = [&](unsigned n) { return dice() % n == 0; };
    unsigned count[6] = {};
    for (unsigned batch = 0; batch < 20; ++batch) {
        Bench<H> b((uint64_t{dice() % 16} << 32) | (dice() & 0xFFFFFF00u), clears);
        b.hw.random.seed(dice());
        for (unsigned i = 0; i < 500; ++i) {
            const unsigned kind = dice() % 3;
            const size_t out = kind == 1 ? 0 : 1 + dice() % 32, in = kind == 0 ? 0 : 1 + dice() % 32;
            Script s;
            Verdict wanted = Verdict::Done;
            switch (dice() % 12) {
            case 0:
                s.fault = Fault::NobodyThere;
                wanted = Verdict::NoReply;
                break;
            case 1:
                if (out) {
                    s.fault = Fault::NoAckAt;
                    s.at = dice() % out;
                    wanted = Verdict::NoReply;
                }
                break;
            case 2:
                s.fault = Fault::LostAt;
                s.at = dice() % (out ? out : in);
                wanted = Verdict::LostBus;
                break;
            case 3:
                s.fault = Fault::Silent;
                s.at = dice() % (out ? out : in);
                wanted = Verdict::TimedOut;
                break;
            case 4:
                s.channel_sticks = true;
                wanted = in ? Verdict::NotStored : Verdict::Done;
                break;
            default:
                break;
            }
            s.completed_together = one_in(2);
            s.stores_late = one_in(2);
            s.hold_us = one_in(8) ? dice() % 5000 : 0;
            s.store_lag_us = one_in(4) ? dice() % 800 : 3;
            b.hw.script = s;
            b.hw.byte_ns = one_in(2) ? 23 * kUs : 90 * kUs;
            b.hw.gentle = static_cast<Gentle>(one_in(3) ? 1 + dice() % 2 : 0);
            b.hw.away_at = one_in(10) ? dice() % 200 : kNever;
            const Verdict v = b.go(out, in, one_in(2), dice() % 128);
            require(v == wanted, "verdict", static_cast<uint64_t>(v) * 16 + static_cast<uint64_t>(wanted));
            ++count[static_cast<size_t>(v)];
            if (one_in(4)) b.hw.advance(dice() % 60 * kMs);
        }
    }
    for (Verdict v :
         {Verdict::Done, Verdict::NoReply, Verdict::LostBus, Verdict::TimedOut, Verdict::NotStored}) {
        require(count[static_cast<size_t>(v)] > 100, "the dice left out a verdict");
    }
}

template <bool H> void everything() {
    for (bool clears : {false, true}) {
        good_errands<H>(clears);
        failures<H>(clears);
        thread_away<H>(clears);
        coming_to_rest<H>(clears);
        random_errands<H>(clears);
    }
}

} // namespace

int main() {
    malformed();
    everything<kResetHandshakes>();
    everything<!kResetHandshakes>();
    std::printf("twowire: all good\n");
}
