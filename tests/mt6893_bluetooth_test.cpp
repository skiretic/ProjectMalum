// SPDX-License-Identifier: MIT
/* Host test of the MT6893's Bluetooth: the shared start next to Wi-Fi, the serial link's DMA, HCI packets, failures.
 *
 * Hardware facts: sources in drivers/experimental/mt6635/mt6893_bluetooth.hpp and
 * drivers/experimental/mt6893/mt6893_btif.hpp. */
#include "mt6893_bluetooth_radio.hpp"
#include "mt6893_bluetooth_test.hpp"
#include "mt6893_radio_files_model.hpp"

#include <functional>
#include <memory>
#include <random>

using namespace malum::mt6893_bluetooth;
using namespace malum::mt6893_radio;
using model::Buffer;
using model::kVcn33a;
using model::kVcn33b;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n%s", __FILE__, __LINE__, #cond, shown.c_str());            \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static std::string shown;
static Bytes view(const Buffer &b) { return {b.data(), static_cast<uint32_t>(b.size())}; }

struct BtChip : model::ColdChip {
    bool bt_power = true, bt_bus = true, bt_id = true, bt_idle = true, gives_bt = true, clocks = true;
    bool switches_on = true, answers_hci = true, answers_address = true, dma_halts = true;
    bool late_address = false, echo = false;
    unsigned chunk = 1000000; /* how much the firmware takes and gives in one step */
    std::vector<Buffer> heard;
    std::function<void()> on_command;
    Buffer address = Buffer(6);
    bool forgets_address = false;
    Buffer address_answer; /* instead of the usual one */
    std::deque<uint8_t> out;     /* what the firmware still has to say */
    Buffer packet;               /* what it has of the next command */
    std::vector<MemoryImage> images;
    uint64_t bt_idle_at = 0, bt_own_at = 0, flushes = 0;
    unsigned bt_starts = 0;
    bool stale_link = true;
    static constexpr uint32_t kRound = 1u << 16;

    BtChip() {
        regs[0x10001094] = 1u << 18;
        regs[0x100010D8] = regs[0x10001090] = 1u << 31;
        regs[0x18060030] = 4;
    }
    static bool link(uint32_t at) { return (at >= 0x1100C000 && at < 0x1100D000) || (at >= 0x11000D80 && at < 0x11000E80); }
    bool bt_on() { return on && (regs[0x18001874] & 1) && bt_power; }
    bool bt_open() { return bt_on() && !(regs[0x18001610] & 0x99) && !(regs[0x18001614] & 0x99); }
    bool link_clocked() { return !(regs[0x10001094] >> 18 & 1) && !(regs[0x100010D8] >> 31) && !(regs[0x10001090] >> 31); }

    uint32_t rd(uint32_t at) {
        if (link(at)) {
            now += 1;
            if (!link_clocked()) return wrong("serial link without its clocks", at), 0;
            run_link();
            return regs[at];
        }
        if (at == 0x18000114 && allowed(at)) return bt_on() ? 3u << 24 : 0;
        if (at == 0x18000124 && allowed(at)) return bt_on() ? 1u << 24 | 3 : 0;
        if (at >= 0x18812000 && at <= 0x18812010 && allowed(at)) {
            if (!bt_open()) return wrong("Bluetooth's registers behind a closed bus", at), 0;
            return !bt_id ? 0 : at == 0x18812010 ? 0x20010000 : at == 0x18812008 ? 0 : 0x8A00;
        }
        if (at >= 0x18800000 && at < 0x18810000 && !bt_open()) return wrong("Bluetooth's registers behind a closed bus", at), 0;
        if (at == 0x18060030 && bt_own_at && now >= bt_own_at) regs[at] = 0, bt_own_at = 0;
        if (bt_idle_at && now >= bt_idle_at) bt_idle_at = 0, regs[0x1880016C] = 0x1D1E;
        return ColdChip::rd(at);
    }
    void wr(uint32_t at, uint32_t value) {
        const auto gate = [&](uint32_t set, uint32_t clr, uint32_t state, uint32_t mask, bool shared) {
            if (at != set && at != clr) return false;
            if (value != mask) wrong("clock of somebody else", at);
            if (at == set && shared) wrong("stops the clock of the I2C buses", at);
            if (at == set) regs[state] |= mask;
            else if (clocks) regs[state] &= ~mask;
            return true;
        };
        if (gate(0x10001088, 0x1000108C, 0x10001094, 1u << 18, true) || gate(0x100010D0, 0x100010D4, 0x100010D8, 1u << 31, true) ||
            gate(0x10001080, 0x10001084, 0x10001090, 1u << 31, false))
            return;
        if (link(at)) {
            now += 1;
            if (!link_clocked()) return wrong("serial link without its clocks", at);
            if ((at & 0xFF) == 0x0C - 0 + 0x80 || at == kSendDma + 0x0C || at == kReceiveDma + 0x0C) {
                if (at >= 0x1100C000) return void(regs[at] = value);
                if (value && dma_halts) regs[at - 0x0C + 0x08] = 0;
                return;
            }
            const bool running = regs[(at & ~0x7Fu) + 8] & 1;
            if (at < 0x1100C000 && running && ((at & 0x7F) == 0x1C || (at & 0x7F) == 0x24)) wrong("ring moved while it runs", at);
            regs[at] = value;
            return run_link();
        }
        if (at == 0x18060030) {
            if (value == 2 && gives_bt && !bt_own_at) bt_own_at = now + 20000;
            return;
        }
        if (at == 0x18001610 || at == 0x18001614) {
            const uint32_t v = value & 0x11;
            return void(regs[at] = v | (v & 1 ? 8 : 0) | (v & 0x10 ? 0x80 : 0) | (bt_bus ? 0 : 0x88));
        }
        if (at == 0x18000014) {
            const bool run = value & 1 && !(regs[at] & 1);
            regs[at] = value;
            if (!run) return;
            ++bt_starts;
            firmware_is_busy(0);
            if (!bt_open() || !stores.empty() || (regs[0x18003008] >> 20 & 3) != 3) wrong("Bluetooth's processor started too early", at);
            for (const MemoryImage &i : images)
                if (std::memcmp(&firmware_memory[i.offset], i.body.data, i.body.count)) wrong("Bluetooth's firmware missing", i.offset);
            if (bt_idle) bt_idle_at = now + 20000;
            return;
        }
        if (at == 0x18001874) regs[0x1880016C] = 0, bt_idle_at = bt_own_at = 0, regs[0x18060030] = 4; /* the firmware's */
        if (at >= 0x18800000 && at < 0x18810000 && !bt_open()) return wrong("Bluetooth's registers behind a closed bus", at);
        ColdChip::wr(at, value);
    }
    void discard_cache(uint32_t at, uint32_t bytes) {
        if (at == kSendRing && bytes == 2 * kLinkRing) stale_link = false;
        ColdChip::discard_cache(at, bytes);
    }

    static uint32_t apart(uint32_t from, uint32_t to) {
        return ((from ^ to) & kRound ? kLinkRing : 0) + (to & 0xFFFF) - (from & 0xFFFF);
    }
    static uint32_t next(uint32_t at) { return (at & 0xFFFF) + 1 < kLinkRing ? at + 1 : (at & kRound) ^ kRound; }
    void run_link() {
        uint32_t &s_run = regs[kSendDma + 8], &w = regs[kSendDma + 0x2C], &r = regs[kSendDma + 0x30], &flush = regs[kSendDma + 0x14];
        const bool link_on = (regs[0x1100C04C] & 3) == 3;
        if ((s_run & 1) && link_on) {
            if (regs[kSendDma + 0x1C] != kSendRing || regs[kSendDma + 0x24] != kLinkRing || stale_link) wrong("send ring", kSendDma);
            if (!stores.empty()) wrong("send without a barrier", kSendDma);
            uint32_t n = apart(r, w);
            if (n > kLinkRing) wrong("send positions", kSendDma), n = 0;
            if (!(flush & 1)) n &= ~7u;
            for (uint32_t i = 0; i < n && i < chunk; ++i) {
                take(memory[kSendRing + (r & 0xFFFF) - kDmaMemory]);
                r = next(r);
            }
            if (r == w && flush) flush = 0, ++flushes;
        }
        regs[kSendDma + 0x3C] = apart(r, w);
        uint32_t &rw = regs[kReceiveDma + 0x2C], &rr = regs[kReceiveDma + 0x30];
        if ((regs[kReceiveDma + 8] & 1) && link_on) {
            if (regs[kReceiveDma + 0x1C] != kReceiveRing || stale_link) wrong("receive ring", kReceiveDma);
            for (uint32_t i = 0; i < chunk && !out.empty() && apart(rr, rw) < kLinkRing; ++i) {
                memory[kReceiveRing + (rw & 0xFFFF) - kDmaMemory] = out.front();
                out.pop_front();
                rw = next(rw);
            }
        }
    }
    void say(const Buffer &b) { out.insert(out.end(), b.begin(), b.end()); }
    void take(uint8_t byte) {
        if (regs[0x18060030] & 4) wrong("bytes while the firmware is the owner", kSendDma);
        packet.push_back(byte);
        const size_t header = packet[0] == 2 ? 5 : 4;
        if (packet[0] < 1 || packet[0] > 3) return wrong("a packet of no kind", packet[0]), packet.clear();
        if (packet.size() < header) return;
        const size_t whole = header + (packet[0] == 2 ? packet[3] + packet[4] * 256u : packet[3]);
        if (packet.size() < whole) return;
        const Buffer p = packet;
        packet.clear();
        heard.push_back(p);
        if (on_command) on_command();
        if (p[0] != 1) {
            if (echo) say(p);
            return;
        }
        if (!answers_hci) return;
        if (p[1] == 0x6F) {
            if (switches_on) say({4, 0xE4, 5, 2, 6, 1, 0, 0});
            else say({4, 0xE4, 5, 2, 6, 1, 0, 1});
        } else if (p[1] == 0x1A && !answers_address) {
            late_address = true;
        } else {
            say({4, 0x0F, 4, 0, 1, p[1], p[2]}); /* "being worked on" comes first */
            if (p[1] == 3 && p[2] == 0x0C && forgets_address) address = Buffer(6);
            if (p[1] == 0x1A && p[2] == 0xFC) address.assign(p.begin() + 4, p.end());
            if (p[1] == 9 && p[2] == 0x10) {
                Buffer b{4, 0x0E, 10, 1, 9, 0x10, 0};
                b.insert(b.end(), address.begin(), address.end());
                say(b);
            } else if (p[1] == 1 && p[2] == 0x10) say({4, 0x0E, 12, 1, 1, 0x10, 0, 12, 0, 0, 12, 70, 0, 0, 0});
            else if (p[1] == 0x1A && !address_answer.empty()) say(address_answer);
            else say({4, 0x0E, 4, 1, p[1], p[2], 0});
        }
    }
};

struct Machine {
    Buffer bytes;
    Package package;
    malum::mt6893_bluetooth::Files files{};
    malum::mt6893_wifi::WifiFiles wifi_files;
    BtChip chip;
    Power<BtChip> power{chip};
    std::unique_ptr<Bluetooth<BtChip>> bt = std::make_unique<Bluetooth<BtChip>>(chip, power);
    std::unique_ptr<malum::mt6893_wifi::Mcu<BtChip>> mcu = std::make_unique<malum::mt6893_wifi::Mcu<BtChip>>(chip);
    malum::mt6893_wifi::WifiStart<BtChip> wifi{chip, power, *mcu};
    std::vector<Buffer> got;

    Machine() {
        auto list = model::good_files();
        list.push_back({File::BluetoothMcu, model::rom(0xF0000000, 2001, 3)});
        list.push_back({File::BluetoothMain, model::rom(0xF0100000, 9003, 4)});
        list.push_back({File::BluetoothAddress, {1, 2, 3, 4, 5, 6}});
        bytes = model::package(list);
        (void)package.open(view(bytes));
        (void)files.open(package);
        (void)wifi_files.open(package);
        chip.images = {files.mcu, files.main};
        chip.patch = wifi_files.patch;
        chip.expected.assign(wifi_files.main.regions, wifi_files.main.regions + wifi_files.main.count);
        chip.roms = {wifi_files.mcu_rom, wifi_files.rom};
        chip.capability = model::Chip::default_capability();
    }
    bool start() {
        return bt->start(files, [](void *g, Bytes p) { static_cast<std::vector<Buffer> *>(g)->emplace_back(p.data, p.data + p.count); }, &got);
    }
};

static int starts() {
    Machine m;
    for (int i = 0; i < 20; ++i) {
        m.chip.heard.clear();
        const bool ok = m.start();
        shown = m.chip.text;
        CHECK(ok && !m.chip.bad && m.chip.heard.size() == 3 && m.got.empty());
        CHECK((m.chip.heard[2] == Buffer{1, 0x1A, 0xFC, 6, 1, 2, 3, 4, 5, 6}));
        CHECK(m.bt->stop() && m.chip.all_off() && !m.chip.bad && m.chip.regs[0x10001090] >> 31 && !(m.chip.regs[0x100010D8] >> 31));
    }
    /* Next to Wi-Fi, in every order. */
    for (int order = 0; order < 4; ++order) {
        Machine n;
        CHECK(order & 1 ? n.start() && n.wifi.start(n.wifi_files, false) : n.wifi.start(n.wifi_files, false) && n.start());
        CHECK(n.chip.regs[0x18052834] == 9 && n.chip.permitted(kVcn33a) && n.chip.permitted(kVcn33b));
        CHECK(order & 2 ? n.bt->stop() : n.wifi.stop());
        CHECK(n.chip.on && !n.chip.all_off() && n.chip.regs[0x18052834] == (order & 2 ? 8u : 1u) && n.chip.permitted(kVcn33a));
        if (order & 2) {
            CHECK((n.chip.regs[0x18001610] & n.chip.regs[0x18001614] & 0x99) == 0x99); /* the bus to it is closed */
            uint8_t answer[256];
            CHECK(n.mcu->ask(malum::mt6893_wifi::Command::Capability, false, {nullptr, 0}, malum::mt6893_wifi::EventId::Capability, answer, 256) > 0);
        } else {
            CHECK(n.bt->send(view({1, 9, 0x10, 0})));
            n.chip.ms(1);
            CHECK(n.bt->service() && n.got.size() == 2 && n.got[1][4] == 9);
        }
        shown = n.chip.text;
        CHECK((order & 2 ? n.wifi.stop() : n.bt->stop()) && n.chip.all_off() && !n.chip.bad);
    }
    return 0;
}

/* As leftovers() in mt6893_radio_start_test.cpp, for this radio, with Wi-Fi's share of the power on. */
static int leftovers() {
    Machine m;
    const auto plls = [&] { return m.chip.regs[0x18003008] >> 20 & 3; };
    CHECK(m.power.switch_on(Radio::Wifi));
    m.chip.busy_semaphore = 20;
    m.chip.busy_us = 9000;
    CHECK(m.start() && plls() == 0 && m.chip.regs[0x1800F000] == 0x32C8001C && m.bt->stop());
    m.chip.busy_us = 20000;
    CHECK(m.start() && plls() == 3 && m.chip.text.find("start clocks STAY ON") != std::string::npos);
    m.chip.busy_semaphore = -1;
    m.chip.ms(20);
    m.chip.regs[0x18052830] |= 1u << 5;
    m.chip.regs[0x18001900] |= 2;
    CHECK(m.bt->stop() && plls() == 0 && !m.chip.regs[0x18052830] && !(m.chip.regs[0x18001900] & 2) && m.chip.on && !m.chip.bad);
    CHECK(m.power.switch_off(Radio::Wifi) && m.start());
    m.chip.dead_after = 0;
    CHECK(!m.bt->stop() && !m.chip.all_off());
    m.chip.dead_after = -1;
    CHECK(m.bt->stop() && m.chip.all_off() && !m.chip.bad);
    return 0;
}

static int failures() {
    const auto fails = [](auto change, const char *message) {
        Machine m;
        change(m);
        const uint64_t began = m.chip.now_us();
        const bool ok = m.start();
        shown = m.chip.text;
        /* bluetoothd gives up 30 s after it opened the port, and the port tries twice. */
        CHECK(m.chip.now_us() - began < 8000000u);
        CHECK(!ok && m.chip.text.find(message) != std::string::npos && !m.chip.bad && m.chip.all_off() && !m.bt->service());
        return 0;
    };
#define FAILS(change, message)                                                                               \
    if (fails([](Machine & m) { change; }, message)) return 1
    FAILS(m.chip.bt_power = false, "Bluetooth power");
    FAILS(m.chip.bt_bus = false, "Bluetooth bus");
    FAILS(m.chip.bt_id = false, "Bluetooth ids: 0 0 0");
    FAILS(m.chip.bt_idle = false, "0x1880016c reads 0, wanted 0x1d1e");
    FAILS(m.chip.bt_idle = false, "idle loop");
    FAILS(m.chip.clocks = false, "does not start");
    FAILS(m.chip.gives_bt = false, "ownership");
    FAILS(m.chip.switches_on = false, "does not switch Bluetooth on");
    FAILS(m.chip.answers_hci = false, "does not switch Bluetooth on");
    {
        Machine m; /* memory that may still be written is said, not hidden */
        CHECK(m.start());
        m.chip.dma_halts = false;
        CHECK(!m.bt->stop() && m.chip.text.find("DOES NOT STOP") != std::string::npos);
    }
    {
        Machine m; /* an address that is answered long after */
        m.chip.answers_address = false;
        CHECK(m.start() && m.chip.late_address);
        m.chip.say({4, 0x0E, 4, 1, 0x1A, 0xFC, 0});
        m.chip.say({4, 0x0E, 4, 1, 3, 0x0C, 0});
        m.chip.ms(1);
        CHECK(m.bt->service() && m.got.size() == 1 && m.got[0][4] == 3);
        m.chip.say({9, 9, 9}); /* and bytes that are nothing */
        m.chip.ms(1);
        CHECK(!m.bt->service());
        CHECK(m.bt->stop() && m.start() && m.bt->stop() && !m.chip.bad);
    }
    uint8_t out[6];
    Buffer long_form(440);
    std::copy_n(Buffer{6, 5, 4, 3, 2, 1}.begin(), 6, long_form.begin());
    CHECK(parse_address(view(long_form), out) && out[0] == 1 && out[5] == 6);
    CHECK(!parse_address(view(Buffer(6)), out) && !parse_address(view(Buffer(6, 0xFF)), out) && !parse_address(view(Buffer(7, 2)), out));
    CHECK(!parse_address(view({2, 2, 2, 2, 2, 3}), out));
    return 0;
}

/* Packets of all sizes, both ways, with a chip that is slower or faster than we are. */
static int traffic() {
    std::mt19937 random(3);
    for (const unsigned chunk : {1u, 7u, 100u, 5000u}) {
        Machine m;
        CHECK(m.start());
        m.chip.echo = true;
        m.chip.chunk = chunk;
        m.chip.heard.clear();
        std::vector<Buffer> given;
        const unsigned count = chunk == 1 ? 150 : 1500;
        for (unsigned idle = 0; m.got.size() < count && idle < 200000; ++idle) {
            if (given.size() < count) {
                const unsigned n = random() % 5 ? random() % 40 : random() % 1024;
                Buffer p{2, 1, 0x20, static_cast<uint8_t>(n), static_cast<uint8_t>(n >> 8)};
                while (p.size() < n + 5) p.push_back(static_cast<uint8_t>(random()));
                if (m.bt->send(view(p))) given.push_back(p);
            }
            if (random() % 3 == 0) CHECK(m.bt->service());
        }
        shown = m.chip.text;
        CHECK(m.chip.heard == given && m.got == given && !m.chip.bad);
        /* Full: nothing of a packet that does not fit is sent. */
        m.chip.chunk = 0;
        const Buffer big = [] { Buffer b(1029, 5); b[0] = 2, b[3] = 0, b[4] = 4; return b; }();
        unsigned sent = 0;
        while (m.bt->send(view(big))) ++sent;
        CHECK(sent >= 6 && sent <= 7);
        m.chip.chunk = 5000;
        m.got.clear();
        for (int i = 0; i < 200; ++i) CHECK(m.bt->service());
        CHECK(m.got.size() == sent && m.got.back() == big && !m.chip.bad);
    }
    PacketReader reader;
    const auto ignore = [](void *, Bytes) {};
    CHECK(!reader.feed(view({2, 0, 0, 0xFF, 0xFF}), ignore, nullptr) && !reader.feed(view({4}), ignore, nullptr));
    reader.reset();
    CHECK(reader.feed(view({4, 1, 0, 3, 1, 2, 1, 7}), ignore, nullptr));
    return 0;
}

static int kext_test() {
    Machine m;
    m.chip.left_by_linux();
    auto test = std::make_unique<StartTest<BtChip>>(m.chip);
    const bool ok = test->run(m.files, 3);
    shown = m.chip.text;
    CHECK(ok && m.chip.bt_starts == 3 && !m.chip.bad && m.chip.all_off());
    CHECK(shown.find("Bluetooth version 12, manufacturer 70\n") != std::string::npos && shown.find("PASSED, 3 of 3") != std::string::npos);
    CHECK(shown.find("address: ours, after a reset: ours\n") != std::string::npos && shown.find("1:2:3") == std::string::npos);
    /* Every answer of the start three times, word by word, and nowhere the address 1 to 6. */
    size_t copies = 0;
    for (size_t at = 0; (at = shown.find("Bluetooth says, 8 bytes: 0205e404 00000106 00000000 00000000, checksum of 8 0x", at)) != std::string::npos; ++at) ++copies;
    CHECK(copies == 3 * 3 * 2); /* on and off, three rounds */
    for (const char *const part : {"0403", "0304", "0102", "0201"}) CHECK(shown.find(part) == std::string::npos);
    {
        Machine f; /* an answer that repeats the address, and one that is no packet */
        f.chip.address_answer = {4, 0x0E, 10, 1, 0x1A, 0xFC, 0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6};
        auto repeats = std::make_unique<StartTest<BtChip>>(f.chip);
        CHECK(repeats->run(f.files, 1) && f.chip.text.find("13 bytes: 010a0e04 0000fc1a 00000000") != std::string::npos);
        CHECK(f.chip.text.find("a1") == std::string::npos && f.chip.text.find("a2") == std::string::npos);
        Machine g;
        g.chip.on_command = [&] { g.chip.say({0x77, 0x66}); };
        auto noise = std::make_unique<StartTest<BtChip>>(g.chip);
        const bool passed = noise->run(g.files, 1);
        shown = g.chip.text;
        CHECK(!passed && shown.find("sends no packet, 10 bytes: e4046677") != std::string::npos && g.chip.all_off());
    }
    {
        Machine f;
        f.chip.forgets_address = true;
        auto forgets = std::make_unique<StartTest<BtChip>>(f.chip);
        CHECK(forgets->run(f.files, 1) && f.chip.text.find("address: ours, after a reset: NOT ours") != std::string::npos);
    }
    Machine n;
    n.chip.bt_idle = false;
    auto fails = std::make_unique<StartTest<BtChip>>(n.chip);
    CHECK(!fails->run(n.files, 3) && n.chip.bt_starts == 1 && n.chip.all_off() && n.chip.text.find("FAILED, 0 of 3") != std::string::npos);
    return 0;
}

/* As in the kext: behind HciRadio, next to Wi-Fi. */
struct SharedPower {
    Machine &m;
    int held = 0;
    bool clean = false;
    Power<BtChip> &power() { return m.power; }
    void lock() { if (held++) m.chip.wrong("lock taken twice", 0); }
    void unlock() { --held; }
    int turns = 0;
    void wait_for_turn() { if (held) m.chip.wrong("waits with the lock", 0); ++turns; }
    bool prepare() { return held == 1 && (clean = clean || switch_off_linux(m.chip, m.power)); }
};
static int device() {
    Machine m;
    m.chip.left_by_linux();
    SharedPower shared{m};
    HciDevice<BtChip, SharedPower> radio(m.chip, shared, m.files);
    const malum::bt::RadioEvents events{&m.got, [](void *g, const uint8_t *d, uint32_t n) { static_cast<std::vector<Buffer> *>(g)->emplace_back(d, d + n); }, [](void *) {}};
    const Buffer ask{1, 9, 0x10, 0};
    for (int i = 0; i < 3; ++i) {
        CHECK(radio.start(events) && radio.send(ask.data(), 4));
        m.chip.ms(1);
        m.got.clear();
        CHECK(radio.service() && m.got.size() == 2 && m.got[1][4] == 9 && !shared.held);
        radio.stop();
        CHECK(m.chip.all_off() && !radio.service() && !radio.send(ask.data(), 4));
    }
    CHECK(shared.turns == 3);
    /* One look does not hand on more than the port has room for. */
    CHECK(radio.start(events));
    for (int i = 0; i < 40; ++i) m.chip.say([] { Buffer b(1029, 7); b[0] = 2, b[3] = 0, b[4] = 4; return b; }());
    size_t most = 0, packets = 0;
    for (int i = 0; i < 200; ++i) {
        m.got.clear();
        CHECK(radio.service());
        size_t bytes = 0;
        for (const Buffer &b : m.got) bytes += b.size();
        most = std::max(most, bytes), packets += m.got.size();
    }
    /* The firmware's own messages stay here, and what looks a little like them does not. */
    m.got.clear();
    for (const Buffer &b : {Buffer{4, 0xE4, 1, 0}, Buffer{4, 0xFF, 2, 1, 2}, Buffer{2, 0xFF, 5, 1, 0, 9}, Buffer{2, 0xFE, 5, 1, 0, 9}, Buffer{2, 0x6F, 0xFC, 1, 0, 9},
                            Buffer{2, 0xFF, 0x25, 1, 0, 9}, Buffer{4, 0x0F, 4, 0, 1, 5, 4}})
        m.chip.say([&] { return b; }());
    for (int i = 0; i < 20; ++i) CHECK(radio.service());
    CHECK(m.got.size() == 2 && m.got[0][2] == 0x25 && m.got[1][1] == 0x0F);
    CHECK(packets == 40 && most > 2000 && most <= malum::bt::kMaxServiceBytes);
    /* The end: the DMA stops, the clock that the worker may be using goes on, and nothing starts again. */
    CHECK(radio.quiesce() && !(m.chip.regs[kReceiveDma + 8] & 1) && !(m.chip.regs[kSendDma + 8] & 1) && m.chip.link_clocked());
    CHECK(!radio.service() && !radio.send(ask.data(), 4));
    radio.stop();
    CHECK(!radio.start(events) && m.chip.all_off() && !m.chip.bad);
    {
        Machine n; /* the end in the middle of a start */
        SharedPower s{n};
        HciDevice<BtChip, SharedPower> r(n.chip, s, n.files);
        int answer = -1;
        n.chip.on_command = [&] { if (answer < 0) answer = r.quiesce(); };
        CHECK(!r.start(events) && answer == 0 && n.chip.all_off());
    }
    {
        Machine n; /* DMA that does not stop is not called quiet */
        SharedPower s{n};
        HciDevice<BtChip, SharedPower> r(n.chip, s, n.files);
        CHECK(r.start(events));
        n.chip.dma_halts = false;
        CHECK(!r.quiesce());
    }
    return 0;
}

static int real(const std::string &directory) {
    std::vector<std::pair<File, Buffer>> list;
    const std::pair<File, const char *> names[] = {{File::BluetoothMcu, "soc3_0_ram_mcu_1a_1_hdr.bin"},
                                                   {File::BluetoothMain, "soc3_0_ram_bt_1a_1_hdr.bin"},
                                                   {File::BluetoothAddress, "BT_Addr"}};
    for (const auto &[kind, name] : names) {
        std::FILE *f = std::fopen((directory + "/" + name).c_str(), "rb");
        CHECK(f);
        Buffer b(1 << 21);
        b.resize(std::fread(b.data(), 1, b.size(), f));
        std::fclose(f);
        list.push_back({kind, b});
    }
    const Buffer all = model::package(list);
    Package p;
    malum::mt6893_bluetooth::Files files;
    CHECK(p.open(view(all)));
    const char *const wrong = files.open(p);
    shown = wrong ? wrong : "";
    CHECK(!wrong && files.mcu.body.count == 165328 && files.main.body.count == 671768);
    std::printf("real files: complete\n");
    return 0;
}

int main(int argc, char **argv) { return starts() || leftovers() || failures() || traffic() || kext_test() || device() || (argc > 1 && real(argv[1])); }
