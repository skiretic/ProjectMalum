// SPDX-License-Identifier: MIT
/* The UFS driver as it is built for the device, without MALUM_UFS_WRITES: nothing but reads can reach the doorbell, even
 * with everything else in the driver set to allow writes. Which requests change a device is decided here, not with the
 * driver's own lists. */
#ifdef MALUM_UFS_WRITES
#error "this test is for the read-only build"
#endif
#include "ufs_model.hpp"

#include "ufs_core.hpp"

using namespace malum::ufs;
static int g_failures = 0;
#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

/* JESD220E: the requests without any effect on stored data, settings or the boot unit. */
static bool harmless(const uint8_t *u, uint32_t direction) {
    if (direction == 1) return false;
    if (u[0] == 0x00) return true;
    if (u[0] == 0x16) return u[5] == 0x01 && (u[12] == 0x01 || u[12] == 0x03 || u[12] == 0x05);
    if (u[0] != 0x01 || (u[1] & 0x20) || u[2] > 7) return false;
    return u[16] == 0x00 || u[16] == 0x12 || u[16] == 0x25 || u[16] == 0x28;
}

static Policy everything_open() {
    Policy p;
    p.unit = 2;
    p.blocks = 1ULL << 32;
    p.unit_writable = p.cold_start = true;
    p.window.first = 0;
    p.window.last = (1ULL << 32) - 1;
    p.window.open = true;
    return p;
}

static void guard() {
    std::mt19937_64 rnd(1);
    const uint64_t d = 0x1C0001000ULL;
    uint64_t passed = 0, writes = 0;
    Policy open = everything_open(), unknown = open;
    unknown.unit = kNoUnit;
    const Direction dirs[] = {Direction::None, Direction::ToDevice, Direction::ToHost};
    for (uint32_t round = 0; round < 12000000; ++round) {
        Upiu u{};
        Direction dir = dirs[rnd() % 3];
        switch (rnd() % 6) {
        case 0:
            u = read_write_upiu(1, 2, rnd() % 2, rnd() % 2, static_cast<uint32_t>(rnd()), 1 + rnd() % 256);
            break;
        case 1:
            u = query_upiu(1, static_cast<Query>(rnd() % 256), static_cast<uint8_t>(rnd()),
                           static_cast<uint8_t>(rnd()));
            break;
        case 2:
            u = command_upiu(1, static_cast<uint8_t>(rnd() % 3 ? 2 : rnd()), dir, rnd() % 2 ? 4096 : 0,
                             static_cast<uint8_t>(rnd()));
            break;
        case 3:
            u = inquiry_upiu(1, 2);
            break;
        case 4:
            u.byte[0] = static_cast<uint8_t>(rnd());
            u.byte[3] = 1;
            break;
        default:
            for (auto &b : u.byte)
                b = static_cast<uint8_t>(rnd());
            u.byte[3] = 1;
        }
        if (u.byte[0] == 0x16 && rnd() % 2) u.byte[5] = rnd() % 2 ? 0x81 : 0x01;
        for (uint64_t n = rnd() % 3; n; --n)
            u.byte[rnd() % 32] ^= static_cast<uint8_t>(1u << (rnd() % 8));
        const uint32_t bytes = get32(u.byte + 12), segments = rnd() % 2;
        if (rnd() % 4)
            dir = u.byte[1] & 0x20   ? Direction::ToDevice
                  : u.byte[1] & 0x40 ? Direction::ToHost
                                     : Direction::None;
        TransferEntry e = transfer_entry(d, dir, segments);
        if (rnd() % 8 == 0) e.word[rnd() % 8] ^= 1u << (rnd() % 32);
        const bool ok = !refuse(e, u, 1, d, segments, segments ? bytes : 0, rnd() % 8 ? open : unknown);
        const bool changes = !harmless(u.byte, e.word[0] >> 25 & 3u);
        CHECK(!(ok && changes));
        passed += ok;
        writes += u.byte[0] == 1 && u.byte[16] == 0x2A;
    }
    std::printf("read-only guard: %llu of 12000000 passed, all reads; %llu WRITE(10) refused\n",
                static_cast<unsigned long long>(passed), static_cast<unsigned long long>(writes));
    CHECK(passed > 100000 && writes > 100000);
    CHECK(refuse(transfer_entry(d, Direction::None, 0), command_upiu(1, 2, Direction::None, 0, 0x35), 1, d, 0,
                 0, open));
    CHECK(
        refuse(transfer_entry(d, Direction::None, 0), query_upiu(1, Query::SetFlag, 1, 0), 1, d, 0, 0, open));
    for (uint32_t c = 0; c < 256; ++c)
        for (uint32_t id = 0; id < 65536; ++id)
            CHECK(uic_allowed(c, id << 16, id % 5, true) == (c == 1 || c == 3));
    CHECK(!cold_start_allowed(true));
}

static ufsmodel::Model *g_model;
struct TestHost {
    uint32_t rd(uint32_t off) { return g_model->rd(off); }
    void wr(uint32_t off, uint32_t v) { g_model->wr(off, v); }
    uint64_t now_us() { return ++g_model->now; }
    void pause(uint32_t us) { g_model->now += us; }
    void nap(uint32_t ms) { g_model->now += ms * 1000ULL; }
    void sync() {}
    bool is_ram(uint64_t, uint64_t) const { return true; }
    bool can_restart() { return true; } /* even then */
    bool reset() { return true; }
    uint32_t gear() { return 0; }
    template <class L> bool before_link(L &) { return true; }
    template <class L> void after_link(L &) {}
    void note(const char *, uint64_t, uint64_t) {}
};

static void core() {
    constexpr uint64_t base = 0x1C0000000ULL;
    ufsmodel::Model m;
    g_model = &m;
    m.running();
    Controller<TestHost> c;
    uint8_t inquiry[36];
    c.set_memory({m.at(base, 4096), base}, {m.at(base + 4096, 32 * 4096), base + 4096});
    CHECK(c.start() && c.identify(inquiry) && m.starts == 0);
    c.policy.window = everything_open().window; /* as if every check above the guard had failed */
    c.policy.cold_start = true;
    CHECK(c.policy.may_write(5000, 1));
    for (bool write : {true, false}) {
        const int s = c.acquire();
        CHECK(c.add_segment(s, base + 0x100000, 4096));
        const uint32_t before = m.commands, refused = c.refused;
        const bool sent = c.submit(s, write, false, 5000, 1);
        CHECK(sent == !write && c.refused == refused + (write ? 1 : 0));
        while (sent && !(c.poll() >> s & 1u)) {
        }
        CHECK(m.commands == before + (write ? 0 : 1) && m.doorbell == 0);
        c.release(s);
    }
    CHECK(!c.submit_flush(c.acquire()) && m.flushes == 0);
    m.is |= 1u << 16; /* a fatal error: the link cannot be started again, and no flag is set on the way */
    (void)c.poll();
    CHECK(c.dead && !m.init_flag && m.hce == 0 && m.starts == 0);
    CHECK(m.writes == 0 && m.stray == 0 && m.bad == 0);
    for (const auto &l : m.lun)
        CHECK(l.cache.empty() && l.stable.empty());
}

int main() {
    guard();
    core();
    if (!g_failures) std::puts("ufs_read_only_test: ok");
    return g_failures != 0;
}
