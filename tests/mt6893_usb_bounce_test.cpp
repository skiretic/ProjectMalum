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
        if (++*reinterpret_cast<uint32_t *>(b->bytes + 104) != 1u) /* again: only the same part */
            return offset == prepared_offset(b) && bytes == *reinterpret_cast<uint64_t *>(b->state + 104) ? 0
                                                                                                          : 9;
        b->set(b->state, 96u, offset);
        b->set(b->state, 104u, bytes);
        if (result == 0 && b->state[117] && b->state[125]) { /* as the kernel: both, or no copy buffer */
            copy.length[0] = bytes;
            b->set(b->state, 176u, &copy);
        }
        return result;
    }
    static uint64_t prepared_offset(Command *b) { return *reinterpret_cast<uint64_t *>(b->state + 96); }
    /* genIOVMSegments(): both the original and the copy buffer from the prepared offset on */
    uint64_t device_address(Command *b, uint64_t at) {
        void *copied = *reinterpret_cast<void **>(b->state + 176);
        return address(copied ? copied : *reinterpret_cast<void **>(b->bytes + 72), prepared_offset(b) + at);
    }
    /* The original from the prepared offset on, the copy buffer from its start. */
    int synchronize(void *command, uint32_t options) {
        auto *b = static_cast<Command *>(command);
        for (uint64_t i = 0; i < copy.length[0]; ++i) {
            const uint64_t original =
                address(*reinterpret_cast<void **>(b->bytes + 72), prepared_offset(b) + i);
            if (options == kDirectionOut)
                memory.write(copy.pa[0] + i, memory.read(original));
            else
                memory.write(original, memory.read(copy.pa[0] + i));
        }
        return 0;
    }
    void copy_out(void *command) { synchronize(command, kDirectionOut); }
    void drop(void *md, uint64_t length) { memory.clean(static_cast<Descriptor *>(md)->pa[0], length, true); }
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

/* An 8-byte report at 0x4008, in a buffer that begins `offset` bytes before it. The CPU writes to the bytes before and after it
 * while the device writes `received`. */
static int transfer(bool protect, uint64_t offset, uint32_t received, bool &intact,
                    uint32_t direction = kDirectionIn) {
    static Memory m;
    m = Memory{};
    Kernel k{m};
    Descriptor buffer = {{0x4008u - offset, 0u}, {offset + 0x40u, 0u}, direction};
    Command c(&buffer, offset + 0x40u);
    for (uint32_t i = 0; i < 0x100u; ++i)
        m.write(0x3FC0u + i, 0x11u);
    if (protect)
        CHECK(prepare_command(k, &c, offset, 8u, false) == 0);
    else
        CHECK(k.prepare(&c, offset, 8u, false) == 0);
    CHECK(k.prepared == 1 && k.warned == 0 && c.state[117] == 0u && c.state[125] == 0u);
    const DmaCommand d{&c};
    CHECK((d.copy() != nullptr) == protect);
    if (!protect) m.clean(0x4008u, 8u, true);
    if (protect) CHECK(prepare_command(k, &c, offset, 8u, false) == 0); /* again, as it was */
    const uint64_t target = k.device_address(&c, 0u);
    CHECK(target == (protect ? k.copy.pa[0] : 0x4008u));
    if (protect && direction == 3u) /* as Apple's prepare() does after ours */
        CHECK(synchronize_command(k, &c, kDirectionOut) == 0);

    m.write(0x4007u, 0x22u);
    m.write(0x4010u, 0x33u);
    for (uint32_t i = 0; i < received; ++i)
        m.ram[k.device_address(&c, i)] = static_cast<uint8_t>(0xA0u + i);
    if (protect) {
        (void)m.read(target); /* the cache fetched a line of the copy buffer by itself, too late */
        CHECK(synchronize_command(k, &c, kDirectionIn) == 0);
        CHECK(k.device_address(&c, 0u) == target);
    } else {
        m.clean(target, 8u, true);
    }
    intact = m.read(0x4007u) == 0x22u && m.read(0x4010u) == 0x33u && m.read(0x3FFFu) == 0x11u;
    for (uint32_t i = 0; i < 8u; ++i)
        intact = intact && m.read(0x4008u + i) == (i < received ? 0xA0u + i : 0x11u);
    return 0;
}

static int test_transfer() {
    for (const uint64_t offset : {0u, 8u, 0x1008u}) {
        bool intact = true;
        CHECK(transfer(false, offset, 8u, intact) == 0 && !intact); /* the bug: the model shows it */
        CHECK(transfer(true, offset, 8u, intact) == 0 && intact);
        CHECK(transfer(true, offset, 3u, intact) == 0 && intact); /* short packet: the rest keeps its value */
        CHECK(transfer(true, offset, 8u, intact, 3u) == 0 && intact); /* memory for both directions */
        CHECK(transfer(true, offset, 3u, intact, 3u) == 0 && intact);
    }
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
    Command nested(&in, 0x80u), mapped(&in, 0x80u), own(&in, 0x80u), iterate(&in, 0x80u), failed(&in, 0x80u);
    nested.bytes[104] = 1u; /* already prepared */
    nested.set(nested.state, 104u, uint64_t{0x80u});
    CHECK(prepare_command(k, &nested, 0u, 0u, true) == 0 && !DmaCommand{&nested}.copy());
    mapped.set(mapped.bytes, 64u, &in); /* the kernel then needs the field that would hold the offset */
    CHECK(prepare_command(k, &mapped, 8u, 8u, true) == 0 && !DmaCommand{&mapped}.copy() && k.warned == 1);
    own.set(own.bytes, 136u, &in); /* the USB stack copies this one itself */
    CHECK(prepare_command(k, &own, 8u, 8u, true) == 0 && !DmaCommand{&own}.copy() && k.warned == 1);
    iterate.state[118] = 1u;
    CHECK(prepare_command(k, &iterate, 0u, 0u, true) == 0 && !DmaCommand{&iterate}.copy());
    k.result = 5;
    failed.state[117] = 1u;
    CHECK(prepare_command(k, &failed, 0u, 0u, true) == 5 && failed.state[117] == 1u &&
          failed.state[125] == 0u);
    return 0;
}

/* A command is used again: an old offset does not count for the next transfer, also if the kernel makes the copy buffer. */
static int test_next_transfer() {
    static Memory m;
    Kernel k{m};
    Descriptor in = {{0x4000u, 0u}, {0x100u, 0u}, 1u};
    Command c(&in, 0x100u);
    CHECK(prepare_command(k, &c, 8u, 8u, false) == 0 && Kernel::prepared_offset(&c) == 0u);
    c.bytes[104] = 0u; /* complete() */
    c.set(c.state, 176u, static_cast<void *>(nullptr));
    CHECK(prepare_command(k, &c, 0x40u, 0x40u, false) == 0 && Kernel::prepared_offset(&c) == 0x40u);
    c.set(c.state, 176u, &k.copy);
    CHECK(prepare_command(k, &c, 0x40u, 0x40u, false) == 0 && Kernel::prepared_offset(&c) == 0x40u);
    return 0;
}

int main() {
    if (test_predicate() || test_transfer() || test_left_alone() || test_next_transfer()) return 1;
    std::puts("mt6893 usb copy buffers: ok");
    return 0;
}
