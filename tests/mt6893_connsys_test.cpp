// SPDX-License-Identifier: MIT
/* Host test of the MT6893 radio code against mt6893_connsys_model.hpp. */
#include "mt6893_connsys_model.hpp"
#include "mt6893_wifi_takeover.hpp"

using namespace malum::mt6893_wifi;
using model::Buffer;
using model::Chip;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n%s", __FILE__, __LINE__, #cond, chip.text.c_str());        \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static bool has(const Chip &chip, const char *text) { return chip.text.find(text) != std::string::npos; }

static void fill(Chip &chip) {
    chip.capability = Chip::default_capability();
    for (uint8_t i = 0; i < 5; ++i) chip.left_over.push_back(Chip::event(0x13, 0, Buffer(8)));
    for (uint8_t i = 0; i < 90; ++i) { /* 30 access points, each heard three times */
        const uint8_t bssid[6] = {0x12, 0x34, 0x56, 0x78, 0x9A, static_cast<uint8_t>(i % 30)};
        const uint8_t channel = i % 30 < 10 ? 6 : 36;
        chip.on_air.push_back(Chip::air(channel == 6 ? 7 : channel, static_cast<uint8_t>(100 + i % 7),
                                        Chip::beacon(bssid, channel), i & 1 ? 7 : 2));
    }
}

static bool silent(Chip &chip) { /* DMA stopped, interrupts off */
    for (uint32_t dma : kDmaEngines)
        if (chip.regs[dma + kDmaControl] & 0xF || chip.regs[dma + kDmaInterruptEnable]) return false;
    return true;
}

static int experiment() {
    {
        Chip chip; /* everything works */
        fill(chip);
        Takeover<Chip> t(chip);
        CHECK(t.run(Depth::Scan) && !chip.bad && silent(chip));
        CHECK(t.heard().count == 30 && t.heard().beacons == 90);
        CHECK(has(chip, "channel 6: 10 access points, best signal -57 dBm\n"));
        CHECK(has(chip, "channel 36: 20 access points") && !has(chip, "channel 7:"));
        CHECK(has(chip, "left over from Linux: 5 events") && has(chip, "end: PASSED"));
        for (const char *secret : {"SECR", "12:34", "AA:BB", "aabb", "123456"}) CHECK(!has(chip, secret));
        CHECK(chip.commands.size() == 4); /* capability, on, scan, off */
        CHECK(chip.commands[1][64 + 1] == 1 && chip.commands[1][64 + 4] == 2 && chip.commands[3][64 + 1] == 0);
    }
    for (unsigned d = 1; d <= 3; ++d) { /* the steps before stop where they should */
        Chip chip;
        fill(chip);
        Takeover<Chip> t(chip);
        CHECK(t.run(static_cast<Depth>(d)) && !chip.bad && chip.commands.size() == (d == 3 ? 1u : 0u));
        CHECK(d == 1 ? (chip.regs[kDma0 + kDmaControl] & 5) == 5 && !chip.owned() : silent(chip));
    }
    { /* each way of being off: not one access to the subsystem */
        for (int i = 0; i < 4; ++i) {
            Chip chip;
            chip.on = false;
            if (i == 0) chip.regs[kPowerStatus] = 0;
            if (i == 1) chip.regs[kBusSleepRx] = 4;
            if (i == 2) chip.regs[kBusSleepTx] = 1 << 13;
            if (i == 3) chip.regs[kHostClock] = 0;
            Takeover<Chip> t(chip);
            CHECK(!t.run(Depth::Scan) && !chip.bad && has(chip, "off or closed"));
        }
    }
    const auto fails = [](auto change, const char *message, bool quiet, unsigned commands) {
        Chip chip;
        fill(chip);
        change(chip);
        Takeover<Chip> t(chip);
        CHECK(!t.run(Depth::Scan) && !chip.bad && has(chip, message) && chip.commands.size() == commands);
        CHECK(!quiet || silent(chip));
        return 0;
    };
    if (fails([](Chip &c) { c.wakes = false; }, "does not wake up", false, 0)) return 1;
    if (fails([](Chip &c) { c.regs[kInfraId] = 5; }, "unknown subsystem", false, 0)) return 1;
    if (fails([](Chip &c) { c.gives_own = false; }, "does not give up the chip", false, 0)) return 1;
    if (fails([](Chip &c) { c.dma_stops = false; }, "STILL BUSY", false, 0)) return 1;
    if (fails([](Chip &c) { c.regs[kWifiReady] = 1; }, "no running firmware", true, 0)) return 1;
    if (fails([](Chip &c) { c.writable = false; }, "DMA memory: wrote", true, 0)) return 1;
    if (fails([](Chip &c) { c.answers = false; }, "the chip fetched it", true, 1)) return 1;
    if (fails([](Chip &c) { c.fetches = false; }, "the chip did not fetch it", true, 0)) return 1;
    if (fails([](Chip &c) { c.ends_scan = false; }, "NO END after 15", true, 5)) return 1;
    if (fails([](Chip &c) { c.crashes = true; }, "REPORTED A CRASH", true, 5)) return 1;
    if (fails([](Chip &c) { c.on_air.clear(); }, "0 beacons", true, 4)) return 1;
    if (fails([](Chip &c) { c.capability.resize(9); }, "make no sense", true, 1)) return 1;
    return 0;
}

static int rings() {
    Chip chip;
    chip.capability = Chip::default_capability();
    Subsystem<Chip> subsystem(chip);
    Mcu<Chip> mcu(chip);
    CHECK(subsystem.look() && subsystem.wake() && subsystem.own() && subsystem.stop_dma() && mcu.rings().start(true));
    CHECK(chip.regs[kDma0 + kDmaInterruptEnable] == 0xF && chip.regs[kDma1 + kDmaInterruptEnable] == 0x2C200151);
    /* The windows as the vendor's driver writes them. */
    CHECK(chip.regs[kDma0 + 0x680] == 4 && chip.regs[kDma0 + 0x69C] == 0x01C00004 && chip.regs[kDma1 + 0x688] == 0x02800004);
    CHECK(chip.regs[kDma1 + 0x600] == 0x02C00004 && chip.regs[kDma1 + 0x614] == 0x03000004);
    CHECK(chip.regs[kDma1 + 0x620] == 0x04400004 && chip.regs[kDma1 + 0x64C] == 0x06800004);
    CHECK(chip.regs[kDma1 + kDmaControl] == (0x5820D075u | kOmitRxInfo) && chip.regs[kDma0 + kDmaControl] == 0x5020D075u);
    /* Many times around every ring in use. */
    uint8_t answer[256];
    for (unsigned i = 0; i < 1000; ++i)
        CHECK(mcu.ask(Command::Capability, false, {nullptr, 0}, EventId::Capability, answer, sizeof(answer)) > 0);
    CHECK(!chip.bad && mcu.counts().events == 2000 && mcu.counts().bad == 0);
    /* The command ring fills up, and works again afterwards. */
    chip.fetches = false;
    unsigned sent = 0;
    while (mcu.send(Command::Capability, false, {nullptr, 0})) ++sent;
    CHECK(sent == 63 && mcu.rings().tx_pending(TxRing::Commands) == 63);
    chip.fetches = true;
    chip.ms(1);
    CHECK(mcu.send(Command::Capability, false, {nullptr, 0}));
    while (mcu.service(1000)) {}
    /* A buffer in two pieces is dropped, the next one arrives. */
    const uint32_t dropped = mcu.rings().rx_dropped();
    const uint32_t at = kDma1 + kDmaRxRing;
    const auto finish = [&](uint32_t bits) {
        const uint32_t d = chip.regs[at] + chip.rx_chip[at] * 16 - kDmaMemory, v = 64u << 16 | kDone | bits;
        chip.barrier();
        std::memcpy(&chip.memory[d + 4], &v, 4);
        chip.rx_chip[at] = (chip.rx_chip[at] + 1) % 128;
    };
    finish(0);
    finish(kLastSegment);
    CHECK(mcu.service(8) == 0 && mcu.rings().rx_dropped() == dropped + 2);
    CHECK(mcu.ask(Command::Capability, false, {nullptr, 0}, EventId::Capability, answer, sizeof(answer)) > 0);
    CHECK(mcu.ask(Command::Capability, false, {nullptr, 0}, EventId::Capability, answer, 8) < 0); /* no room */
    CHECK(mcu.rings().stop() && silent(chip) && !chip.bad);
    CHECK(!mcu.send(Command::Capability, false, {nullptr, 0}));
    return 0;
}

static int encodings() {
    Chip chip;
    uint8_t out[kScanRequestBytes];
    const Bytes name = {reinterpret_cast<const uint8_t *>("abc"), 3};
    CHECK(encode_scan(out, {3, kListenTo, kListenCount, &name, 1, false, 0x1234}));
    CHECK(out[0] == 3 && out[2] == 1 && out[3] == 8 && out[4] == 1 && out[5] == 2 && out[7] == 1);
    CHECK(out[8] == 3 && out[12] == 'a' && out[154] == 0x34 && out[155] == 0x12);
    CHECK(out[158] == 4 && out[159] == 32 && out[160] == 1 && out[161] == 1 && out[222] == 2 && out[223] == 140);
    CHECK(out[826] == 6 && out[828] == 0x34 && out[830] == 2 && out[831] == 144 && out[841] == 165);
    CHECK(!encode_scan(out, {3, kListenTo, 65, nullptr, 0, false, 0}));
    CHECK(!encode_scan(out, {3, kListenTo, 0, nullptr, 0, false, 0}));

    /* Every prefix of good buffers, and noise in each byte, in heap memory of the exact size. */
    const uint8_t bssid[6] = {2, 3, 4, 5, 6, 7};
    const Buffer good[] = {Chip::event(0xEC, 1, Chip::default_capability()), Chip::air(6, 120, Chip::beacon(bssid, 6))};
    unsigned beacons = 0, able = 0;
    const auto feed = [&](const Buffer &b) {
        Event event{};
        Frame frame{};
        Beacon beacon{};
        Capability capability{};
        const Received what = decode({b.data(), static_cast<uint32_t>(b.size())}, event, frame);
        if (what == Received::Event) able += decode_capability(event.payload, capability);
        if (what == Received::Frame) beacons += decode_beacon(frame, beacon);
    };
    for (const Buffer &b : good) {
        feed(b);
        for (size_t n = 0; n < b.size(); ++n) {
            Buffer cut(b.begin(), b.begin() + static_cast<long>(n));
            if (n >= 2) cut[0] = static_cast<uint8_t>(n), cut[1] = static_cast<uint8_t>(n >> 8);
            cut.shrink_to_fit();
            feed(cut);
        }
        uint32_t x = 1;
        for (unsigned i = 0; i < 200000; ++i) {
            Buffer noisy = b;
            for (unsigned k = 0; k < 3; ++k) {
                x = x * 1664525u + 1013904223u;
                noisy[(x >> 8) % noisy.size()] = static_cast<uint8_t>(x >> 24);
            }
            feed(noisy);
        }
    }
    CHECK(beacons > 1 && able > 1);
    return 0;
}

int main() { return experiment() || rings() || encodings(); }
