// SPDX-License-Identifier: MIT
/* The UFS driver as it is built for the device, without MALUM_UFS_WRITES: nothing but reads can reach the doorbell, even
 * with everything else in the driver set to allow writes. Which requests change a device is decided here, not with the
 * driver's own lists. With MALUM_UFS_LINK_START (ufs_link_start_test.cpp) the one exception is fDeviceInit during a cold
 * start. */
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

#ifdef MALUM_UFS_LINK_START
constexpr bool kStarts = true;
#else
constexpr bool kStarts = false;
#endif
constexpr const char *kName = kStarts ? "link-start" : "read-only";

/* Set flag, fDeviceInit, index and selector 0, and nothing in any other field. */
static bool device_init(const uint8_t *u, uint32_t direction) {
    uint8_t want[32] = {};
    want[0] = 0x16;
    want[3] = u[3];
    want[5] = 0x81;
    want[12] = 0x06;
    want[13] = 0x01;
    return direction == 0 && !std::memcmp(u, want, 32);
}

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
    uint64_t passed = 0, writes = 0, inits = 0;
    Policy open = everything_open(), unknown = open, warm = open;
    unknown.unit = kNoUnit;
    warm.cold_start = false;
    const Policy *policies[] = {&open, &open, &open, &unknown, &warm};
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
        if (rnd() % 200 == 0) { /* fDeviceInit, now and then with one wrong bit */
            u = query_upiu(1, Query::SetFlag, 1, 0);
            if (rnd() % 2) u.byte[rnd() % 32] ^= static_cast<uint8_t>(1u << (rnd() % 8));
        }
        const Policy &p = *policies[rnd() % 5];
        const uint32_t way = e.word[0] >> 25 & 3u;
        const bool ok = !refuse(e, u, 1, d, segments, segments ? bytes : 0, p);
        const bool init = device_init(u.byte, way);
        CHECK(!ok || harmless(u.byte, way) || (kStarts && p.cold_start && init));
        inits += ok && init;
        passed += ok;
        writes += u.byte[0] == 1 && u.byte[16] == 0x2A;
    }
    std::printf("%s guard: %llu of 12000000 passed, all reads but %llu fDeviceInit; %llu WRITE(10) refused\n",
                kName, static_cast<unsigned long long>(passed), static_cast<unsigned long long>(inits),
                static_cast<unsigned long long>(writes));
    CHECK(kStarts ? inits > 1000 : inits == 0);
    CHECK(passed > 100000 && writes > 100000);
    CHECK(refuse(transfer_entry(d, Direction::None, 0), command_upiu(1, 2, Direction::None, 0, 0x35), 1, d, 0,
                 0, open));
    /* Every query with every target: write descriptor, write attribute, set, clear and toggle flag among them. */
    for (const Policy *p : {&open, &warm})
        for (uint32_t op = 0; op < 256; ++op)
            for (uint32_t idn = 0; idn < 256; ++idn)
                for (uint32_t index : {0u, 1u})
                    for (uint32_t function : {0x01u, 0x81u}) {
                        Upiu u = query_upiu(1, static_cast<Query>(op), static_cast<uint8_t>(idn),
                                            static_cast<uint8_t>(index));
                        u.byte[5] = static_cast<uint8_t>(function);
                        const bool read = function == 0x01 && (op == 1 || op == 3 || op == 5);
                        const bool init =
                            kStarts && p->cold_start && function == 0x81 && op == 6 && idn == 1 && index == 0;
                        CHECK(!refuse(transfer_entry(d, Direction::None, 0), u, 1, d, 0, 0, *p) ==
                              (read || init));
                    }
    /* Every SCSI command, with data in each direction. */
    for (uint32_t op = 0; op < 256; ++op)
        for (Direction dir : dirs) {
            Upiu u = command_upiu(1, 2, dir, dir == Direction::None ? 0 : 4096, static_cast<uint8_t>(op));
            put16(u.byte + 23, 1);
            const bool ok = !refuse(transfer_entry(d, dir, dir != Direction::None), u, 1, d,
                                    dir != Direction::None, dir == Direction::None ? 0 : 4096, open);
            CHECK(!ok || (op == 0x28 && dir == Direction::ToHost));
        }
    for (uint32_t c = 0; c < 256; ++c)
        for (uint32_t id = 0; id < 65536; ++id)
            for (uint32_t value : {0u, 1u, 2u, 3u, 0x11u, 8191u, 32767u, 65535u}) {
                const bool get = c == 1 || c == 3;
                /* Gear, lanes, termination, series, adapt, mode, timeouts, LCC, and four of MediaTek's. */
                const bool link = id == 0x155E || id == 0x1560 || id == 0x1568 || id == 0x1569 ||
                                  id == 0x156A || id == 0x1571 || id == 0x1580 || id == 0x1583 ||
                                  id == 0x1584 || id == 0x15D4 || (id >= 0x15B0 && id <= 0x15B5) ||
                                  (id >= 0xD041 && id <= 0xD043) || id == 0xD0A1 || id == 0xD0A6 ||
                                  id == 0xD0A8;
                CHECK(uic_allowed(c, id << 16, value, false) == get);
                const bool ok = uic_allowed(c, id << 16, value, true);
                CHECK(!ok || get || (kStarts && (c == 0x16 || (c == 2 && link))));
                CHECK(ok || !get);
            }
    CHECK(cold_start_allowed(true) == kStarts && !cold_start_allowed(false));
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
    /* the model without a chip around it */
    bool standard() const { return true; }
    uint32_t rd_around(malum::mt6893_flashlink::Area, uint32_t) { std::abort(); }
    void wr_around(malum::mt6893_flashlink::Area, uint32_t, uint32_t) { std::abort(); }
    uint64_t firmware(uint32_t, uint32_t, uint32_t) { std::abort(); }
    uint32_t gear() { return 0; }
    void show(const char *) {}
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
    m.is |= 1u << 16; /* a fatal error: the link cannot be started again, and no flag is set on the way,
                          * but in the link-start build */
    (void)c.poll();
    if (kStarts) {
        CHECK(!c.dead && m.initialised && !m.init_flag && m.starts == 1 && !c.policy.cold_start);
        const int s = c.acquire(); /* and still no write */
        CHECK(c.add_segment(s, base + 0x100000, 4096) && !c.submit(s, true, false, 5000, 1));
        CHECK(!c.submit_flush(s) && m.flushes == 0);
    } else {
        CHECK(c.dead && !m.init_flag && m.hce == 0 && m.starts == 0);
    }
    CHECK(m.writes == 0 && m.stray == 0 && m.bad == 0);
    for (const auto &l : m.lun)
        CHECK(l.cache.empty() && l.stable.empty());
}

int main() {
    guard();
    core();
    if (!g_failures) std::printf("%s build: ok\n", kName);
    return g_failures != 0;
}
