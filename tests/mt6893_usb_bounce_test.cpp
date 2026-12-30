// SPDX-License-Identifier: MIT
/* Host test of mt6893_usb_bounce.hpp: USB input next to other data, against a model of a write-back cache that the
 * device does not snoop, and of the parts of IODMACommand that the code relies on. */
#include <cstdio>
#include <cstring>
#include <map>

#include "mt6893_usb_bounce.hpp"

using namespace malum::mt6893_usb;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

/* RAM as the device sees it, and lines that the CPU has loaded or written. */
struct Memory {
    struct Line {
        uint8_t data[kCacheLine];
        bool dirty;
    };
    uint8_t ram[0x20000] = {};
    std::map<uint64_t, Line> lines;
    Line &load(uint64_t pa) {
        const uint64_t base = pa & ~(kCacheLine - 1u);
        auto [it, added] = lines.try_emplace(base);
        if (added) std::memcpy(it->second.data, ram + base, kCacheLine), it->second.dirty = false;
        return it->second;
    }
    uint8_t read(uint64_t pa) { return load(pa).data[pa % kCacheLine]; }
    void write(uint64_t pa, uint8_t v) {
        Line &l = load(pa);
        l.data[pa % kCacheLine] = v;
        l.dirty = true;
    }
    void clean(uint64_t pa, uint64_t length, bool invalidate) {
        for (uint64_t p = pa & ~(kCacheLine - 1u); p < pa + length; p += kCacheLine) {
            const auto it = lines.find(p);
            if (it == lines.end()) continue;
            if (it->second.dirty) std::memcpy(ram + p, it->second.data, kCacheLine);
            it->second.dirty = false;
            if (invalidate) lines.erase(it);
        }
    }
};

struct Descriptor { /* one or two runs of physical memory */
    uint64_t pa[2], length[2];
    uint32_t direction;
};

struct Command {
    alignas(8) uint8_t bytes[160] = {}, state[320] = {};
    template <typename T> void set(uint8_t *base, uint32_t at, T v) { std::memcpy(base + at, &v, sizeof(v)); }
    Command(Descriptor *md, uint64_t length) {
        set(bytes, 72u, md);
        set(bytes, 112u, &state[0]);
        set(state, 64u, length);
    }
};

struct Kernel {
    Memory &memory;
    Descriptor copy = {{0x10000u, 0u}, {0u, 0u}, 0u}; /* page of its own */
    int prepared = 0, warned = 0, result = 0;

    uint32_t direction(void *md) { return static_cast<Descriptor *>(md)->direction; }
    uint64_t walk(void *md, uint64_t at, uint64_t &segment) {
        const auto *d = static_cast<Descriptor *>(md);
        const int i = at < d->length[0] ? 0 : 1;
        if (i == 1) at -= d->length[0];
        segment = d->length[i] - at;
        return d->pa[i] + at;
    }
    uint64_t address(void *md, uint64_t at) {
        uint64_t segment;
        return walk(md, at, segment);
    }
    int prepare(void *command, uint64_t offset, uint64_t length, bool) {
        auto *b = static_cast<Command *>(command);
        ++prepared;
        const uint64_t bytes = length ? length : *reinterpret_cast<uint64_t *>(b->state + 64);
        ++*reinterpret_cast<uint32_t *>(b->bytes + 104);
        b->set(b->state, 96u, offset);
        b->set(b->state, 104u, bytes);
        if (result == 0 && b->state[117] && b->state[125]) { /* as the kernel: both, or no copy buffer */
            copy.length[0] = bytes;
            b->set(b->state, 176u, &copy);
        }
        return result;
    }
    void copy_out(void *command) {
        auto *b = static_cast<Command *>(command);
        for (uint64_t i = 0; i < copy.length[0]; ++i)
            memory.write(copy.pa[0] + i, memory.read(address(*reinterpret_cast<void **>(b->bytes + 72), i)));
    }
    void store(void *md, uint64_t length) {
        memory.clean(static_cast<Descriptor *>(md)->pa[0], length, false);
    }
    void unprotected(uint64_t, uint64_t) { ++warned; }
};

static int test_predicate() {
    const auto shares = [](Descriptor d, uint64_t offset, uint64_t length) {
        Memory unused;
        Kernel k{unused};
        return shares_cache_line([&](uint64_t at, uint64_t &s) { return k.walk(&d, at, s); }, offset, length);
    };
    const Descriptor line = {{0x4000u, 0u}, {0x200u, 0u}, 1u};
    CHECK(!shares(line, 0u, 0x200u) && !shares(line, 0x40u, 0x40u) && !shares(line, 0u, 0u));
    CHECK(shares(line, 0u, 8u));       /* start aligned, end not */
    CHECK(shares(line, 0u, 0x1FFu));   /* only the last line */
    CHECK(shares(line, 8u, 0x38u));    /* only the first line */
    CHECK(shares(line, 0x20u, 0x40u)); /* both, although the length is a whole line */
    CHECK(!shares({{0x4FC0u, 0x9000u}, {0x40u, 0x40u}, 1u}, 0u, 0x80u));
    CHECK(shares({{0x4FC0u, 0x9000u}, {0x40u, 0x40u}, 1u}, 0u, 0x48u)); /* only the second run */
    CHECK(shares({{0x4FE0u, 0x9000u}, {0x20u, 0x20u}, 1u}, 0u, 0x40u)); /* split in the middle of lines */
    return 0;
}

/* One 8-byte report at 0x4008. The CPU writes to the bytes before and after it while the device writes `received`. */
static int transfer(bool protect, uint32_t received, bool &intact) {
    static Memory m;
    m = Memory{};
    Kernel k{m};
    Descriptor report = {{0x4008u, 0u}, {8u, 0u}, kDirectionIn};
    Command c(&report, 8u);
    for (uint32_t i = 0; i < 64u; ++i)
        m.write(0x4000u + i, 0x11u);
    if (protect)
        CHECK(prepare_command(k, &c, 0u, 0u, false) == 0);
    else
        CHECK(k.prepare(&c, 0u, 0u, false) == 0);
    CHECK(k.prepared == 1 && c.state[117] == 0u && c.state[125] == 0u);
    const DmaCommand d{&c};
    CHECK((d.copy() != nullptr) == protect);
    auto *target = protect ? &k.copy : &report;
    m.clean(target->pa[0], 8u, true);

    m.write(0x4007u, 0x22u);
    m.write(0x4010u, 0x33u);
    for (uint32_t i = 0; i < received; ++i)
        m.ram[target->pa[0] + i] = static_cast<uint8_t>(0xA0u + i);
    if (protect)
        (void)m.read(target->pa[0]); /* the cache fetched a line of the copy buffer by itself, too late */

    m.clean(target->pa[0], 8u, true);
    if (protect)
        for (uint32_t i = 0; i < 8u; ++i)
            m.write(report.pa[0] + i, m.read(target->pa[0] + i));
    intact = m.read(0x4007u) == 0x22u && m.read(0x4010u) == 0x33u;
    for (uint32_t i = 0; i < 8u; ++i)
        intact = intact && m.read(0x4008u + i) == (i < received ? 0xA0u + i : 0x11u);
    return 0;
}

static int test_transfer() {
    bool intact = true;
    CHECK(transfer(false, 8u, intact) == 0 && !intact); /* the bug: the model shows it */
    CHECK(transfer(true, 8u, intact) == 0 && intact);
    CHECK(transfer(true, 3u, intact) == 0 && intact); /* short packet: the rest keeps its value */
    return 0;
}

static int test_left_alone() {
    static Memory m;
    Descriptor aligned = {{0x4000u, 0u}, {0x40u, 0u}, 1u}, out = {{0x4008u, 0u}, {8u, 0u}, 2u};
    Descriptor in = {{0x4008u, 0u}, {0x80u, 0u}, 1u};
    for (Descriptor *md : {&aligned, &out}) {
        Kernel k{m};
        Command c(md, md->length[0]);
        CHECK(prepare_command(k, &c, 0u, 0u, true) == 0 && k.prepared == 1 && !DmaCommand{&c}.copy());
    }
    Kernel k{m};
    Command nested(&in, 0x80u), part(&in, 0x80u), iterate(&in, 0x80u), failed(&in, 0x80u);
    nested.bytes[104] = 1u; /* already prepared */
    CHECK(prepare_command(k, &nested, 0u, 0u, true) == 0 && !DmaCommand{&nested}.copy());
    CHECK(prepare_command(k, &part, 8u, 8u, true) == 0 && !DmaCommand{&part}.copy() && k.warned == 1);
    iterate.state[118] = 1u;
    CHECK(prepare_command(k, &iterate, 0u, 0u, true) == 0 && !DmaCommand{&iterate}.copy());
    k.result = 5;
    failed.state[117] = 1u;
    CHECK(prepare_command(k, &failed, 0u, 0u, true) == 5 && failed.state[117] == 1u &&
          failed.state[125] == 0u);
    return 0;
}

int main() {
    if (test_predicate() || test_transfer() || test_left_alone()) return 1;
    std::puts("mt6893 usb copy buffers: ok");
    return 0;
}
