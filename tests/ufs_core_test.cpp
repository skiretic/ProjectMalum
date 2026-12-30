// SPDX-License-Identifier: MIT
/* The UFS controller core against ufs_model.hpp: start, takeover, transfers, faults, and the write protection. */
#define MALUM_UFS_WRITES /* the build for QEMU; ufs_read_only_test.cpp is for the other */
#include <algorithm>

#include "ufs_model.hpp"

#include "ufs_core.hpp"

using namespace malum::ufs;
using ufsmodel::Fault;
using ufsmodel::kBlock;

static int g_failures = 0;
#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

static ufsmodel::Model *g_model;
static std::string g_log;
static std::function<void()>
    g_on_sync; /* runs between building a request and the check before the doorbell */
static bool g_can_restart = true;

struct TestHost {
    uint32_t rd(uint32_t off) { return g_model->rd(off); }
    void wr(uint32_t off, uint32_t v) { g_model->wr(off, v); }
    uint64_t now_us() { return ++g_model->now; }
    void pause(uint32_t us) { g_model->now += us; }
    void nap(uint32_t ms) { g_model->now += ms * 1000ULL; }
    void sync() {
        if (g_on_sync) g_on_sync();
    }
    bool is_ram(uint64_t pa, uint64_t n) const {
        return pa >= g_model->ram_base && n <= ufsmodel::Model::kRamBytes &&
               pa - g_model->ram_base <= ufsmodel::Model::kRamBytes - n;
    }
    bool can_restart() { return g_can_restart; }
    /* the model without a chip around it */
    bool standard() const { return true; }
    uint32_t rd_around(malum::mt6893_flashlink::Area, uint32_t) { std::abort(); }
    void wr_around(malum::mt6893_flashlink::Area, uint32_t, uint32_t) { std::abort(); }
    uint64_t firmware(uint32_t, uint32_t, uint32_t) { std::abort(); }
    uint32_t gear() { return 0; }
    void show(const char *) {}
    void note(const char *t, uint64_t a, uint64_t b) {
        g_log += std::string(t) + " " + std::to_string(a) + " " + std::to_string(b) + "\n";
    }
};
using Core = Controller<TestHost>;

constexpr uint64_t kList = 0x1C0000000ULL, kDesc = kList + 0x1000, kData = kList + 0x100000;

struct Rig {
    ufsmodel::Model m;
    Core c;
    uint8_t inquiry[36];
    explicit Rig(bool running = true) {
        g_model = &m;
        g_log.clear();
        g_on_sync = nullptr;
        g_can_restart = true;
        if (running) m.running();
        c.set_memory({m.at(kList, 4096), kList}, {m.at(kDesc, 32 * 4096), kDesc});
    }
    ~Rig() { g_on_sync = nullptr; }
    bool up() { return c.start() && c.identify(inquiry); }
    void window(uint64_t first, uint64_t last) {
        c.policy.window.first = m.may_first = first;
        c.policy.window.last = m.may_last = last;
        c.policy.window.open = true;
    }
    /* One request with its data at `pa`; returns the slot. */
    int send(bool write, uint64_t lba, uint32_t blocks, uint64_t pa, bool fua = false) {
        const int s = c.acquire();
        if (s < 0) return -1;
        uint32_t left = blocks * kBlock;
        for (uint64_t p = pa; left;) {
            const uint32_t b = std::min<uint32_t>(left, 16384);
            CHECK(c.add_segment(s, p, b));
            p += b;
            left -= b;
        }
        if (c.submit(s, write, fua, lba, blocks)) return s;
        c.release(s);
        return -1;
    }
    int finish(int s) { /* 1 done, 0 failed, -1 never */
        for (uint64_t end = m.now + 200000000ULL; m.now < end; m.now += 1000)
            if (c.poll() >> s & 1u) {
                const bool ok = c.slots[s].ok;
                c.release(s);
                return ok;
            }
        return -1;
    }
    int io(bool write, uint64_t lba, uint32_t blocks, uint64_t pa = kData + 0x10000, bool fua = false) {
        const int s = send(write, lba, blocks, pa, fua);
        return s < 0 ? -2 : finish(s);
    }
    int flush() {
        const int s = c.acquire();
        if (s < 0 || !c.submit_flush(s)) return -2;
        return finish(s);
    }
    bool same(uint64_t lba, uint32_t blocks, uint64_t pa = kData + 0x10000) {
        uint8_t b[kBlock];
        for (uint32_t i = 0; i < blocks; ++i) {
            m.read_block(m.lun[2], lba + i, b);
            if (std::memcmp(b, m.at(pa + i * uint64_t{kBlock}, kBlock), kBlock)) return false;
        }
        return true;
    }
    void clean() {
        CHECK(m.stray == 0);
        if (m.bad) std::fprintf(stderr, "model: %s\n", m.complaint.c_str());
        CHECK(m.bad == 0);
    }
};

static void starts() {
    { /* a link that somebody else started is kept */
        Rig r;
        CHECK(r.up());
        CHECK(r.m.starts == 0 && r.c.policy.unit == 2 && r.c.policy.blocks == 131072 &&
              r.c.policy.unit_writable);
        CHECK(r.c.device_version() == 0x310);
        CHECK(r.c.link_attribute(kPaTxGear) == kPaTxGear);
        CHECK(r.io(false, 77, 256) == 1 && r.same(77, 256));
        r.clean();
    }
    { /* from nothing */
        Rig r(false);
        CHECK(r.up() && r.m.starts == 1 && r.io(false, 0, 1) == 1 && r.same(0, 1));
        r.clean();
    }
    { /* not started, and this machine cannot */
        Rig r(false);
        g_can_restart = false;
        CHECK(!r.up() && r.m.starts == 0 && r.m.commands == 0);
    }
    { /* the former system's last request still ends by itself: wait for it, then take its list away */
        Rig r;
        r.m.list = kData;
        r.m.latency = 400;
        const TransferEntry e = transfer_entry(kData + 0x1000, Direction::None, 0);
        std::memcpy(r.m.at(kData + 5 * 32, 32), &e, 32);
        Upiu nop{};
        nop.byte[3] = 5;
        std::memcpy(r.m.at(kData + 0x1000, 32), &nop, 32);
        r.m.wr(0x58, 1u << 5);
        r.m.latency = 3;
        r.m.ie = 0xFFFF;
        CHECK(r.up() && r.m.starts == 0 && r.m.commands > 1);
        r.clean();
    }
    for (bool restart : {true, false}) { /* it never ends: reset, or give up with the controller off */
        Rig r;
        g_can_restart = restart;
        r.m.doorbell = 1u << 9;
        CHECK(r.up() == restart && r.m.starts == (restart ? 1u : 0u) && (restart || r.m.hce == 0));
        r.clean();
    }
    { /* a device that does not answer, a link that does not come up */
        Rig r;
        r.m.no_nop = r.m.no_link = true;
        CHECK(!r.up());
        Rig q;
        q.m.list_stuck = true;
        CHECK(!q.up());
        Rig p;
        p.m.cap = ~0u;
        CHECK(!p.up());
        Rig o;
        o.m.cap &= ~(1u << 24); /* no 64-bit addresses, and our memory is above 4 GiB */
        CHECK(!o.up());
    }
    { /* a unit attention from the device's start is no surprise */
        Rig r(false);
        r.m.ua_pending = true;
        CHECK(r.up() && !r.c.writes_lost);
        r.clean();
    }
}

static void units() {
    const auto check = [](auto change, bool ok, bool writable = true) {
        Rig r;
        change(r.m);
        CHECK(r.up() == ok);
        if (ok) CHECK(r.c.policy.unit_writable == writable);
        if (!ok) CHECK(r.c.policy.unit == kNoUnit);
    };
    using M = ufsmodel::Model;
    check([](M &m) { m.lun[2].boot = 1; }, false);
    check([](M &m) { m.lun[2].enable = 0; }, false);
    check([](M &m) { m.lun[2].shift = 13; }, false);
    check([](M &m) { m.lun[3] = m.lun[2]; }, false); /* two of the same size */
    check(
        [](M &m) {
            m.lun[3] = m.lun[2];
            m.lun[3].blocks = 100;
        },
        true);
    check([](M &m) { m.lun[2].protect = 1; }, true, false);
    check([](M &m) { m.lun[2].type = 3; }, true, false); /* enhanced memory */
}

static void write_window() {
    Rig r;
    CHECK(r.up());
    const uint64_t pa = kData + 0x10000;
    CHECK(r.io(true, 5000, 1) == -2); /* closed */
    CHECK(r.flush() == -2);
    r.window(4096, 8191);
    std::mt19937_64 rnd(1);
    for (int i = 0; i < 4000; ++i) {
        const uint64_t lba = (rnd() % 3 ? 4096 + rnd() % 4096 : rnd() % 131072) + rnd() % 3 - 1;
        const uint32_t n = static_cast<uint32_t>(rnd() % 256 + 1);
        const bool in = lba >= 4096 && lba + n <= 8192;
        for (uint32_t b = 0; b < n; ++b)
            std::memset(r.m.at(pa + b * uint64_t{kBlock}, kBlock), static_cast<int>(rnd()), kBlock);
        const int got = r.io(true, lba, n);
        CHECK(got == (in ? 1 : -2));
        if (in) CHECK(r.same(lba, n));
    }
    for (auto [lba, n] : {std::pair<uint64_t, uint32_t>{4095, 1},
                          {4095, 2},
                          {8191, 2},
                          {8192, 1},
                          {0, 1},
                          {131071, 1},
                          {131072, 1},
                          {4096, 0},
                          {(1ULL << 32) + 4096, 1},
                          {~0ULL, 1},
                          {4096, 257}})
        CHECK(r.io(true, lba, n) == -2);
    CHECK(r.io(true, 4096, 1) == 1 && r.io(true, 8191, 1) == 1);
    r.c.policy.unit_writable = false;
    CHECK(r.io(true, 4096, 1) == -2);
    r.clean();
}

/* Change each request in memory after the driver built it: the check before the doorbell must see it, or the change
 * must be harmless. The model's own idea of the window decides. */
static void damaged_requests() {
    uint32_t stopped = 0, sent = 0;
    for (uint32_t where = 0; where < 64 * 8; ++where)
        for (bool write : {true, false}) {
            Rig r;
            if (!r.up()) {
                CHECK(!"start");
                return;
            }
            r.window(4096, 8191);
            const uint32_t before = r.m.commands, writes = r.m.writes;
            const uint32_t tag = 0;
            g_on_sync = [&] {
                g_on_sync = nullptr;
                uint8_t *p = where < 256 ? r.m.at(kList + tag * 32, 32) : r.m.at(kDesc + tag * 4096, 32);
                p[where % 256 / 8] ^= static_cast<uint8_t>(1u << (where % 8));
            };
            const int s = r.send(write, write ? 4096 : 100, 1, kData + 0x10000);
            if (s < 0) {
                ++stopped;
                CHECK(r.m.commands == before && r.m.doorbell == 0);
            } else {
                ++sent;
                CHECK(r.finish(s) >= 0);
                CHECK(r.m.writes == writes + (write ? 1u : 0u)); /* a read never became a write */
            }
            r.clean();
        }
    std::printf("damaged requests: %u stopped, %u harmless\n", stopped, sent);
    CHECK(sent < 40 && stopped > 900); /* only the block number inside the window, FUA */
}

/* The same for the segment table, where every bit counts, and tables that were built wrong. */
static void damaged_segments() {
    for (bool write : {true, false})
        for (uint32_t where = 0; where < 3 * 16 * 8; ++where) {
            Rig r;
            CHECK(r.up());
            r.window(4096, 8191);
            const uint32_t before = r.m.commands;
            g_on_sync = [&] {
                g_on_sync = nullptr;
                r.m.at(kDesc + 1024, 48)[where / 8] ^= static_cast<uint8_t>(1u << (where % 8));
            };
            CHECK(r.send(write, write ? 4096 : 100, 12, kData + 0x10000) == -1); /* three segments */
            CHECK(r.m.commands == before && r.m.doorbell == 0 && r.m.writes == 0 && r.c.refused == 1);
            CHECK(r.io(write, write ? 4096 : 100, 12) == 1);
            r.clean();
        }
    for (uint64_t pa : {kList, kList + 3072, kDesc, kDesc + 31 * 4096, kList - 4096,
                        kList + (16u << 20) - 2048, uint64_t{0x11270000}, uint64_t{0}}) {
        Rig r;
        CHECK(r.up());
        const uint32_t before = r.m.commands;
        CHECK(r.send(false, 100, 1, pa) == -1 && r.m.commands == before);
        r.clean();
    }
}

/* Every kind of command, built by hand, against refuse(). */
static void command_list() {
    Policy p;
    p.unit = 2;
    p.blocks = 131072;
    p.unit_writable = true;
    p.window.first = 4096;
    p.window.last = 8191;
    p.window.open = true;
    const uint64_t d = kDesc;
    const auto ok = [&](Upiu u, Direction dir, uint32_t segments) {
        return refuse(transfer_entry(d, dir, segments), u, u.byte[3], d, segments,
                      segments ? get32(u.byte + 12) : 0u, p) == nullptr;
    };
    uint32_t allowed = 0;
    for (uint32_t op = 0; op < 256; ++op)
        for (uint32_t lun = 0; lun < 256; ++lun)
            for (Direction dir : {Direction::None, Direction::ToDevice, Direction::ToHost})
                for (uint32_t bytes : {0u, 8u, 36u, 4096u}) {
                    Upiu u = command_upiu(1, static_cast<uint8_t>(lun), dir, bytes, static_cast<uint8_t>(op));
                    if (op == 0x28 || op == 0x2A) {
                        put32(u.byte + 18, 5000);
                        put16(u.byte + 23, 1);
                    }
                    if (op == 0x12) put16(u.byte + 19, 36);
                    if (ok(u, dir, bytes ? 1 : 0)) {
                        ++allowed;
                        CHECK(lun == 2 && (op == 0 || op == 0x12 || op == 0x25 || op == 0x28 || op == 0x2A ||
                                           op == 0x35));
                        CHECK(dir != Direction::ToDevice || op == 0x2A);
                    }
                }
    CHECK(allowed == 6);
    /* queries: all opcodes and all targets */
    for (bool cold : {false, true}) {
        p.cold_start = cold;
        for (uint32_t op = 0; op < 256; ++op)
            for (uint32_t idn = 0; idn < 256; ++idn)
                for (uint32_t fn : {0x01u, 0x81u}) {
                    Upiu u = query_upiu(1, static_cast<Query>(op), static_cast<uint8_t>(idn), 0);
                    u.byte[5] = static_cast<uint8_t>(fn);
                    const bool read = fn == 1 && (op == 1 || op == 3 || op == 5);
                    const bool init = fn == 0x81 && op == 6 && idn == 1 && cold;
                    CHECK(ok(u, Direction::None, 0) == (read || init));
                    u.byte[23] = 1; /* a value to write */
                    CHECK(!ok(u, Direction::None, 0));
                }
    }
    p.cold_start = false;
    for (uint32_t tc = 0; tc < 256; ++tc) {
        Upiu u{};
        u.byte[0] = static_cast<uint8_t>(tc);
        u.byte[3] = 1;
        CHECK(ok(u, Direction::None, 0) == (tc == 0));
    }
    p.window.open = false; /* no window: no write, no flush */
    CHECK(!ok(read_write_upiu(1, 2, true, false, 5000, 1), Direction::ToDevice, 1));
    CHECK(!ok(command_upiu(1, 2, Direction::None, 0, 0x35), Direction::None, 0));
    CHECK(ok(read_write_upiu(1, 2, false, false, 5000, 1), Direction::ToHost, 1));
    p.unit = kNoUnit; /* nothing known yet */
    for (uint32_t lun = 0; lun < 256;
         ++lun) { /* then units may be asked who they are, but no well-known one */
        CHECK(ok(command_upiu(1, static_cast<uint8_t>(lun), Direction::None, 0, 0), Direction::None, 0) ==
              (lun < 8));
        CHECK(ok(inquiry_upiu(1, static_cast<uint8_t>(lun)), Direction::ToHost, 1) == (lun < 8));
    }
    Upiu nop{};
    nop.byte[3] = 1;
    CHECK(refuse(transfer_entry(d, Direction::None, 1), nop, 1, d, 1, 4096, p) !=
          nullptr); /* data without a use */
    CHECK(refuse(transfer_entry(d, Direction::None, 0), nop, 1, d, 0, 4096, p) != nullptr);
    CHECK(!ok(read_write_upiu(1, 2, false, false, 5000, 1), Direction::ToHost, 1));
    for (uint32_t c = 0; c < 256; ++c)
        for (bool cold : {false, true})
            CHECK(uic_allowed(c, 0, 0, cold) == (c == 1 || c == 3 || (c == 0x16 && cold)));
    /* Attributes: only the local ones of a gear change and of MediaTek's start, only with sensible values. */
    const std::map<uint32_t, std::vector<uint32_t>> settable = {
        {0x155E, {0}},     {0xD0A8, {0}},     {0x1568, {1, 2, 3, 4}}, {0x1583, {1, 2, 3, 4}},
        {0x1560, {1, 2}},  {0x1580, {1, 2}},  {0x1569, {1}},          {0x1584, {1}},
        {0x156A, {2}},     {0x15D4, {1, 3}},  {0x1571, {0x11}},       {0x15B0, {8191}},
        {0x15B1, {65535}}, {0x15B2, {32767}}, {0x15B3, {8191}},       {0x15B4, {65535}},
        {0x15B5, {32767}}, {0xD041, {8191}},  {0xD042, {65535}},      {0xD043, {32767}}};
    for (uint32_t id = 0; id < 65536; ++id)
        for (uint32_t v : {0u, 1u, 2u, 3u, 4u, 5u, 0x11u, 0x55u, 8191u, 32767u, 65535u, ~0u}) {
            const auto it = settable.find(id);
            const bool may = id == 0xD0A1 || id == 0xD0A6 ||
                             (it != settable.end() &&
                              std::find(it->second.begin(), it->second.end(), v) != it->second.end());
            CHECK(uic_allowed(2, id << 16, v, true) == may);
            CHECK(!uic_allowed(2, id << 16, v, false) && !uic_allowed(2, id << 16 | 1, v, true) &&
                  !uic_allowed(4, id << 16, v, true));
        }
    p.unit = 2;
    for (uint32_t f = 0; f < 256; ++f)
        CHECK((refuse(task_entry(static_cast<Task>(f), 2, 3, 31), p) == nullptr) == (f == 1 || f == 0x80));
    CHECK(refuse(task_entry(Task::Abort, 1, 3, 31), p) != nullptr);
}

static void faults() {
    struct Case {
        Fault f;
        int read, write;
        bool lost;
        uint32_t resets;
    };
    for (const Case &k : {Case{Fault::Drop, 1, 1, false, 0},
                          {Fault::ControllerError, 1, 1, false, 0},
                          {Fault::Busy, 1, 1, false, 0},
                          {Fault::Attention, 1, 1, false, 0},
                          {Fault::DeviceReset, 1, 0, true, 0},
                          {Fault::Medium, 0, 0, false, 0},
                          {Fault::Fatal, 1, 0, true, 1},
                          {Fault::LinkLost, 1, 0, true, 1},
                          {Fault::PaInit, 1, 0, true, 1},
                          {Fault::WrongTag, 1, 1, false, 0}})
        for (bool write : {false, true})
            for (bool dirty : {false, true}) {
                Rig r;
                CHECK(r.up());
                r.window(4096, 8191);
                CHECK(r.io(true, 4096, 4) == 1);
                if (!dirty) CHECK(r.flush() == 1);
                uint32_t left = 1;
                r.m.fault = [&](const uint8_t *u) {
                    if (u[0] != 1 || (u[16] != 0x28 && u[16] != 0x2A) || !left) return Fault::None;
                    --left;
                    return k.f;
                };
                const bool lost = dirty && k.lost;
                CHECK(r.io(write, 5000, 8) == (write ? (dirty                  ? k.write
                                                        : k.f == Fault::Medium ? 0
                                                                               : 1)
                                                     : k.read));
                CHECK(r.c.resets == k.resets && r.c.writes_lost == lost);
                r.m.fault = nullptr;
                if (k.f != Fault::Medium) CHECK(r.io(false, 5000, 8) == 1 && r.same(5000, 8));
                CHECK(r.io(true, 5000, 8) ==
                      (lost ? -2 : 1)); /* data was lost: no more writes, no false flush */
                CHECK(r.flush() == (lost ? -2 : 1));
                r.clean();
            }
    for (Fault f : {Fault::Drop, Fault::ControllerError, Fault::Busy, Fault::Attention, Fault::Fatal,
                    Fault::ShortTransfer}) {
        Rig r; /* it never works */
        CHECK(r.up());
        r.m.fault = [&](const uint8_t *u) { return u[0] == 1 && u[16] == 0x28 ? f : Fault::None; };
        CHECK(r.io(false, 1, 1) == 0);
        r.m.fault = nullptr;
        CHECK(r.io(false, 1, 1) == 1 && r.same(1, 1));
        r.clean();
    }
    { /* the abort is not answered, so the tag may not be used again: reset */
        Rig r;
        CHECK(r.up());
        bool once = true;
        r.m.tasks_work = false;
        r.m.fault = [&](const uint8_t *u) {
            return u[16] == 0x28 && std::exchange(once, false) ? Fault::Drop : Fault::None;
        };
        CHECK(r.io(false, 9, 2) == 1 && r.c.resets == 1 && r.same(9, 2));
        r.clean();
    }
    { /* no restart on this machine: all requests fail, and the controller is off before their buffers go back */
        Rig r;
        CHECK(r.up());
        g_can_restart = false;
        r.m.fault = [&](const uint8_t *u) { return u[16] == 0x28 ? Fault::Fatal : Fault::None; };
        const int a = r.send(false, 9, 2, kData + 0x10000), b = r.send(false, 90, 2, kData + 0x20000);
        CHECK(r.finish(a) == 0 && r.m.hce == 0 && r.finish(b) == 0);
        CHECK(r.c.dead && !r.c.stuck && r.c.acquire() == -1);
        r.clean();
    }
    { /* the controller cannot be stopped: the buffers are never given back */
        Rig r;
        CHECK(r.up());
        r.m.fault = [&](const uint8_t *u) { return u[16] == 0x28 ? Fault::Fatal : Fault::None; };
        const int a = r.send(false, 9, 2, kData + 0x10000);
        r.m.hce_stuck = true;
        CHECK(r.finish(a) == -1 && r.c.stuck && r.c.dead);
    }
    { /* it stops once, but not a second time, in the middle of the new start: the requests are not with it any more, so
       * they end with an error, and nothing else is tried */
        Rig r;
        CHECK(r.up());
        r.m.fault = [&](const uint8_t *u) {
            if (u[0] == 0 && r.m.starts == 1) {
                r.m.hce_stuck = true;
                return Fault::Drop;
            }
            return u[16] == 0x28 ? Fault::Fatal : Fault::None;
        };
        CHECK(r.io(false, 9, 2) == 0 && r.c.stuck && r.c.dead && r.m.starts == 1 && r.c.acquire() == -1);
        r.clean();
    }
    { /* a failed flush means that the data may be gone */
        Rig r;
        CHECK(r.up());
        r.window(4096, 8191);
        CHECK(r.io(true, 4096, 4) == 1);
        r.m.fault = [&](const uint8_t *u) { return u[16] == 0x35 ? Fault::Medium : Fault::None; };
        CHECK(r.flush() == 0 && r.c.writes_lost && r.io(true, 4096, 4) == -2);
    }
    { /* a write with forced unit access is safe without a flush */
        Rig r;
        CHECK(r.up());
        r.window(4096, 8191);
        CHECK(r.io(true, 4096, 4, kData + 0x10000, true) == 1 && r.m.lun[2].cache.empty());
        bool once = true;
        r.m.fault = [&](const uint8_t *u) {
            return u[16] == 0x28 && std::exchange(once, false) ? Fault::Fatal : Fault::None;
        };
        CHECK(r.io(false, 1, 1) == 1 && r.c.resets == 1 && !r.c.writes_lost);
    }
}

/* Many requests at once with random faults, then a power cut. What a flush covered must be there, nothing outside the
 * window may have changed, and every read must give what was written last. */
static void storm(uint64_t seed) {
    Rig r(seed & 1);
    CHECK(r.up());
    r.window(4096, 4096 + 1023);
    std::mt19937_64 rnd(seed);
    std::vector<uint32_t> value(1024, 0), safe(1024, 0); /* last finished write, and what must survive */
    struct Op {
        bool write, flush;
        uint32_t at, n, id;
        std::vector<uint32_t> snapshot;
    };
    std::map<int, Op> open;
    r.m.fault = [&](const uint8_t *u) {
        if (u[0] != 1 || (u[16] != 0x28 && u[16] != 0x2A && u[16] != 0x35) || rnd() % 60) return Fault::None;
        constexpr Fault all[] = {Fault::Drop, Fault::ControllerError, Fault::Busy, Fault::Attention,
                                 Fault::WrongTag};
        return seed % 4 == 3 && rnd() % 8 == 0 ? Fault::Fatal : all[rnd() % 5];
    };
    uint32_t id = 0;
    const auto busy = [&](uint32_t at, uint32_t n) {
        for (auto &[s, o] : open)
            if (!o.flush && at < o.at + o.n && o.at < at + n) return true;
        return false;
    };
    const auto pa = [](int s) { return kData + 0x100000 + static_cast<uint64_t>(s) * 0x40000; };
    const auto reap = [&] {
        const uint32_t done = r.c.poll();
        for (int s = 0; s < 32; ++s) {
            if (!(done >> s & 1u)) continue;
            const Op o = open.at(s);
            const bool ok = r.c.slots[s].ok;
            r.c.release(s);
            open.erase(s);
            if (o.flush && ok)
                for (uint32_t i = 0; i < 1024; ++i)
                    safe[i] = std::max(safe[i], o.snapshot[i]);
            if (o.flush || !ok) {
                if (!ok && o.write)
                    for (uint32_t i = 0; i < o.n; ++i)
                        value[o.at + i] = ~0u;
                continue;
            }
            for (uint32_t i = 0; i < o.n; ++i) {
                uint32_t v;
                std::memcpy(&v, r.m.at(pa(s) + i * uint64_t{kBlock} + 8, 4), 4);
                if (o.write)
                    value[o.at + i] = o.id;
                else if (value[o.at + i] && value[o.at + i] != ~0u)
                    CHECK(v == value[o.at + i]);
            }
        }
    };
    for (int step = 0; step < 6000; ++step) {
        r.m.latency = static_cast<uint32_t>(rnd() % 200 + 1);
        r.c.resets = 0; /* else it would give up after a few */
        const uint32_t at = static_cast<uint32_t>(rnd() % 1000), n = static_cast<uint32_t>(rnd() % 20 + 1);
        const uint32_t kind = static_cast<uint32_t>(rnd() % 20);
        if (kind == 0) {
            const int s = r.c.acquire();
            if (s >= 0) {
                std::vector<uint32_t> now = value;
                for (auto &v : now)
                    if (v == ~0u) v = 0;
                if (r.c.submit_flush(s))
                    open[s] = {false, true, 0, 0, 0, now};
                else
                    r.c.release(s);
            }
        } else if (!busy(at, n)) {
            const bool write = kind < 10;
            const int s = r.c.acquire();
            if (s >= 0) {
                ++id;
                if (write)
                    for (uint32_t i = 0; i < n; ++i) {
                        uint8_t *p = r.m.at(pa(s) + i * uint64_t{kBlock}, kBlock);
                        std::memset(p, 0xA5, kBlock);
                        const uint64_t lba = 4096 + at + i;
                        std::memcpy(p, &lba, 8);
                        std::memcpy(p + 8, &id, 4);
                    }
                CHECK(r.c.add_segment(s, pa(s), n * kBlock));
                if (r.c.submit(s, write, false, 4096 + at, n))
                    open[s] = {write, false, at, n, id, {}};
                else {
                    r.c.release(s);
                    CHECK(write && r.c.writes_lost);
                }
            }
        }
        if (rnd() % 3 == 0) reap();
        if (rnd() % 500 == 0) r.m.now += 11000000; /* long enough for a timeout */
    }
    for (int i = 0; i < 100000 && !open.empty(); ++i, r.m.now += 1000)
        reap();
    CHECK(open.empty() && !r.c.stuck);
    if (seed % 4 != 3) CHECK(r.m.max_depth > 8);
    r.m.lose_cache();
    for (uint32_t i = 0; i < 1024; ++i) {
        if (!safe[i]) continue;
        auto it = r.m.lun[2].stable.find(4096 + i);
        CHECK(it != r.m.lun[2].stable.end());
        if (it == r.m.lun[2].stable.end()) continue;
        uint32_t v;
        std::memcpy(&v, it->second.data() + 8, 4);
        CHECK(v >= safe[i]);
    }
    for (auto &[lba, data] : r.m.lun[2].stable)
        CHECK(lba >= 4096 && lba < 5120);
    for (int l : {0, 1, 3, 4, 5, 6, 7})
        CHECK(r.m.lun[l].stable.empty());
    r.clean();
}

int main() {
    starts();
    units();
    write_window();
    command_list();
    damaged_requests();
    damaged_segments();
    faults();
    for (uint64_t seed = 1; seed <= 16; ++seed)
        storm(seed);
    if (g_failures)
        std::fprintf(stderr, "%d failures\n", g_failures);
    else
        std::puts("ufs_core_test: ok");
    return g_failures != 0;
}
