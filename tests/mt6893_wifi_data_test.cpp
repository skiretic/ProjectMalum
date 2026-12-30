// SPDX-License-Identifier: MIT
/* Host test of the MT6893's data path: sending with tokens against the chip model, and everything that a received frame
 * goes through until macOS gets it. */
#include "mt6893_air.hpp"
#include "mt6893_wifi_mcu.hpp"
#include "mt6893_wifi_receive.hpp"
#include "mt6893_wifi_transmit.hpp"

#include <memory>
#include <random>

using namespace malum::mt6893_wifi;
using model::Buffer;
using model::Chip;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static Bytes view(const Buffer &b) { return {b.data(), static_cast<uint32_t>(b.size())}; }

static const uint8_t *const kOwn = model::kOwn, *const kAp = model::kAp, *const kPeer = model::kPeer, *const kAll = model::kAll;
using model::Air;
using model::ethernet;
using model::llc;
using model::received;

/* --- sending --- */

static int transmit() {
    for (const unsigned version : {2u, 3u}) {
        Chip chip;
        chip.report_version = version;
        chip.regs[kWifiOwn] = 0;
        chip.regs[kSleepStatus] = 0;
        chip.regs[kWakeWifi] = 1;
        for (uint32_t dma : kDmaEngines) chip.regs[dma + kDmaControl] = 0;
        auto mcu = std::make_unique<Mcu<Chip>>(chip);
        CHECK(mcu->rings().start(false) && !chip.bad);
        auto sender = std::make_unique<Sender<Chip>>(chip, mcu->rings());
        sender->reset();
        mcu->listen({sender.get(), nullptr, nullptr,
                     [](void *s, Bytes report) { static_cast<Sender<Chip> *>(s)->returned(report); }});

        std::mt19937 random(version);
        const auto frame = [&](unsigned n) {
            Buffer f(kAp, kAp + 6);
            f.insert(f.end(), kOwn, kOwn + 6);
            f.insert(f.end(), {8, 0, 0x45, 0xB8});
            while (f.size() < n) f.push_back(static_cast<uint8_t>(random()));
            return f;
        };
        /* 3000 frames, taken by the chip in pieces of random size: each arrives once, whole and in order. */
        std::vector<Buffer> given;
        while (given.size() < 3000) {
            const Buffer f = frame(16 + random() % 1499);
            const Sent r = sender->send({5, traffic_class(view(f)), false, true, false, false, 0}, view(f));
            CHECK(r != Sent::No);
            if (r == Sent::Yes) given.push_back(f);
            if (r == Sent::Full || random() % 8 == 0) chip.transmit(1 + random() % 60), mcu->service(8);
        }
        while (!chip.sending.empty()) chip.transmit(50), chip.ms(1), mcu->service(8);
        chip.ms(1);
        mcu->service(8);
        CHECK(!chip.bad && chip.sent.size() == given.size() && sender->pending() == 0 && !sender->strange());
        for (size_t i = 0; i < given.size(); ++i) CHECK(chip.sent[i].second == given[i]);
        const Buffer &head = chip.sent[0].first;
        CHECK(le32(&head[0]) >> 25 == 2 && (le32(&head[0]) >> 16 & 0x7F) == 10); /* video: DSCP 46 is class 5 */
        CHECK(le32(&head[4]) == (5u | 1u << 10 | 1u << 15 | 5u << 20 | 1u << 31) && le32(&head[8]) == 0);
        CHECK(le32(&head[12]) == (2u | 30u << 11) && le32(&head[20]) == 0 && le32(&head[28]) == 0);

        /* Full: data waits, the handshake still finds room. */
        const Buffer f = frame(100);
        unsigned n = 0;
        while (sender->send({5, 0, false, true, false, false, 0}, view(f)) == Sent::Yes) CHECK(++n < 1000);
        CHECK(n > 200 && sender->send({5, 7, false, false, true, true, 9}, view(f)) == Sent::Yes);
        CHECK(!sender->stuck());
        while (!chip.sending.empty()) chip.transmit(100);
        const Buffer last = chip.sent.back().first;
        CHECK(le32(&last[8]) == 1u << 31 && le32(&last[12]) == (30u << 11 | 1u << 28) && le32(&last[20]) == (9u | 1u << 9));
        CHECK(le32(&last[24]) == 0x4Bu << 16 && le32(&last[28]) == 0x18u << 11);
        chip.ms(1);
        mcu->service(64);
        CHECK(sender->pending() == 0);
        /* A token twice, and one that never existed, change nothing. */
        Buffer twice(12);
        model::put32(twice, 0, 12 | 1u << 16);
        model::put32(twice, 4, 2u << 16);
        for (uint32_t token : {3u, 300u}) {
            model::put32(twice, 8, token);
            sender->returned(view(twice));
        }
        CHECK(sender->pending() == 0 && sender->strange() == 2);
        /* A frame that does not come back. */
        chip.returns_tokens = false;
        CHECK(sender->send({5, 0, false, false, false, false, 0}, view(f)) == Sent::Yes);
        chip.transmit(1);
        chip.ms(4000);
        mcu->service(8);
        CHECK(!sender->stuck());
        chip.ms(1500);
        CHECK(sender->stuck());
        CHECK(sender->send({5, 0, false, false, false, false, 0}, view(frame(1515))) == Sent::No);
        CHECK(mcu->rings().stop() && sender->send({5, 0, false, false, false, false, 0}, view(f)) == Sent::No && !chip.bad);
    }
    /* Reports that make no sense. */
    unsigned taken = 0;
    const auto count = [&](uint16_t) { ++taken; };
    for (uint32_t version = 0; version < 8; ++version) {
        Buffer b(12);
        model::put32(b, 0, 12 | 2u << 16); /* two tokens, room for one */
        model::put32(b, 4, version << 16);
        CHECK(!decode_sent(view(b), count));
    }
    CHECK(taken == 2 && !decode_sent({nullptr, 0}, count));
    Buffer v3(16, 0xFF); /* no token in it at all */
    model::put32(v3, 0, 16 | 1u << 16);
    model::put32(v3, 4, 3u << 16);
    CHECK(!decode_sent(view(v3), count) && taken == 2);
    return 0;
}

/* --- receiving --- */

struct Net {
    std::unique_ptr<Receiver> r = std::make_unique<Receiver>();
    std::vector<Buffer> got;
    uint64_t now = 1000000;
    explicit Net(bool open = false) {
        r->begin(kOwn, kAp, open, [](void *g, Bytes f) { static_cast<std::vector<Buffer> *>(g)->emplace_back(f.data, f.data + f.count); }, &got);
        if (!open) r->pairwise_key(true), r->group_key(1, true, 100);
    }
    void give(const Air &a, const Buffer &body) {
        const Buffer b = received(a, body);
        Event e{};
        Frame f{};
        if (decode(view(b), e, f) == Received::Frame) r->receive(f, now);
    }
    void data(uint32_t sequence, uint64_t number, uint8_t mark, bool retry = false) {
        Air a;
        a.sequence = sequence & 0xFFF, a.number = number, a.retry = retry;
        give(a, llc(0x0800, {mark}));
    }
    std::string marks() {
        std::string s;
        for (const Buffer &f : got) s += static_cast<char>(f.back());
        got.clear();
        return s;
    }
};

static int conversion() {
    Net n;
    Air a;
    a.number = 1;
    n.give(a, llc(0x0800, {1, 2, 3}));
    CHECK(n.got.size() == 1 && n.got[0] == ethernet(kOwn, kPeer, 0x0800, {1, 2, 3}));
    a.sequence = 1, a.number = 2;
    n.give(a, {0x42, 0x42, 3, 9}); /* no SNAP: a length instead of a type */
    CHECK(n.got.size() == 2 && n.got[1] == ethernet(kOwn, kPeer, 4, {0x42, 0x42, 3, 9}));
    a.sequence = 2, a.number = 3, a.ethernet = true;
    n.give(a, ethernet(kOwn, kPeer, 0x86DD, {5}));
    CHECK(n.got.size() == 3 && n.got[2] == ethernet(kOwn, kPeer, 0x86DD, {5}));
    /* A copy for us of a frame to a group: encrypted with our own key, so not a group frame. */
    a.sequence = 3, a.number = 4;
    n.give(a, ethernet(kAll, kPeer, 0x0806, {6}));
    CHECK(n.got.size() == 4 && !n.r->drops().plain);

    /* An aggregate, still in one piece: two frames with filler between them. */
    a = {}, a.sequence = 4, a.number = 5, a.aggregate = true;
    Buffer body = ethernet(kOwn, kPeer, 11, llc(0x0800, {1, 2, 3}));
    body.resize(28);
    const Buffer second = ethernet(kOwn, kPeer, 9, llc(0x0800, {4}));
    body.insert(body.end(), second.begin(), second.end());
    n.give(a, body);
    CHECK(n.got.size() == 6 && n.got[4] == ethernet(kOwn, kPeer, 0x0800, {1, 2, 3}) && n.got[5].back() == 4);
    n.got.clear();
    /* The same, taken apart by the chip: both forms. */
    for (const bool eth : {false, true}) {
        Net m;
        for (const unsigned part : {3u, 2u, 1u}) {
            Air p;
            p.sequence = 7, p.number = 9, p.part = part, p.ethernet = eth, p.aggregate = !eth;
            const uint8_t mark = static_cast<uint8_t>('0' + part);
            m.give(p, eth ? ethernet(kOwn, kPeer, 0x0800, {mark}) : ethernet(kOwn, kPeer, 9, llc(0x0800, {mark})));
        }
        CHECK(m.marks() == "321");
        Air stray;
        stray.sequence = 8, stray.number = 10, stray.part = 1, stray.ethernet = true;
        m.give(stray, ethernet(kOwn, kPeer, 0x0800, {'x'}));
        CHECK(m.marks().empty());
    }
    /* A normal frame turned into an aggregate by an attacker: it would begin with LLC. */
    a.sequence = 5, a.number = 6;
    n.give(a, llc(0x0800, Buffer(60, 1)));
    CHECK(n.got.empty());
    /* Better made: the content of the packet is a second part that looks right. */
    Buffer forged = llc(0x0800, {0, 0, 0, 0, 0, 2, 1, 1});
    const Buffer inner = ethernet(kOwn, kPeer, 9, llc(0x0800, {'!'}));
    forged.insert(forged.end(), inner.begin(), inner.end());
    a.sequence = 6, a.number = 7;
    n.give(a, forged);
    CHECK(n.got.empty());
    /* Our own address as the source, another receiver, another sender, the wrong direction. */
    for (int i = 0; i < 3; ++i) {
        Air b;
        b.sequence = 20 + i, b.number = 20 + i;
        if (i == 0) b.source = kOwn;
        if (i == 1) b.receiver = kPeer;
        if (i == 2) b.sender = kPeer;
        n.give(b, llc(0x0800, {1}));
    }
    CHECK(n.got.empty() && n.r->drops().foreign == 3);
    /* Too long, too short. */
    a = {}, a.sequence = 30, a.number = 30;
    n.give(a, llc(0x0800, Buffer(1501)));
    a.sequence = 33, a.number = 31;
    n.give(a, llc(0x0800, Buffer(3500)));
    a.sequence = 34;
    a.sequence = 35, a.number = 32;
    n.give(a, {1});
    CHECK(n.got.empty());
    a.sequence = 36, a.number = 33;
    n.give(a, llc(0x0800, Buffer(1500)));
    CHECK(n.got.size() == 1 && n.got[0].size() == 1514);
    return 0;
}

static int protection() {
    const Buffer eapol = llc(0x888E, {2, 3, 0, 0});
    Net n;
    n.r->pairwise_key(false);
    Air plain;
    plain.encrypted = false;
    n.give(plain, eapol);
    CHECK(n.got.size() == 1); /* the handshake, before there is a key */
    plain.sequence = 1;
    n.give(plain, llc(0x0800, {1}));
    CHECK(n.got.size() == 1 && n.r->drops().plain == 1);
    plain.sequence = 2, plain.more = true;
    n.give(plain, eapol); /* never in fragments */
    CHECK(n.got.size() == 1 && n.r->drops().plain == 2);
    plain.more = false;
    n.r->pairwise_key(true);
    for (const bool mismatch : {false, true}) { /* with a key nothing passes unencrypted, not even that */
        ++plain.sequence;
        plain.mismatch = mismatch;
        n.give(plain, eapol);
        n.give(plain, llc(0x0800, {1}));
    }
    CHECK(n.got.size() == 1);
    n.got.clear();

    n.data(10, 5, 'a');
    n.data(11, 5, 'b'); /* the same packet number: a replay */
    n.data(12, 4, 'c');
    n.data(13, 6, 'd');
    CHECK(n.marks() == "ad" && n.r->drops().replayed == 2);
    n.data(13, 6, 'd', true);
    CHECK(n.marks().empty() && n.r->drops().twice == 1);
    n.r->pairwise_key(true); /* a new key counts from the start */
    n.data(14, 1, 'e');
    CHECK(n.marks() == "e");

    /* Group frames: key 1 stood at 100. */
    Air g;
    g.receiver = kAll, g.qos = false, g.key = 1, g.number = 100, g.sequence = 1;
    n.give(g, llc(0x0806, {'x'}));
    g.number = 101, g.sequence = 2;
    n.give(g, llc(0x0806, {'y'}));
    g.number = 102, g.key = 2, g.sequence = 3; /* no such key */
    n.give(g, llc(0x0806, {'z'}));
    CHECK(n.marks() == "y");
    n.r->group_key(2, true, 0); /* a new one, the old one still counts for a moment */
    g.number = 1, g.sequence = 4;
    n.give(g, llc(0x0806, {'n'}));
    g.key = 1, g.number = 103, g.sequence = 5;
    n.give(g, llc(0x0806, {'o'}));
    CHECK(n.marks() == "no");

    Net open(true);
    Air o;
    o.encrypted = false;
    open.give(o, llc(0x0800, {'p'}));
    o.encrypted = true, o.sequence = 1;
    open.give(o, llc(0x0800, {'q'}));
    CHECK(open.marks() == "p");
    return 0;
}

static int fragments() {
    const Buffer whole = llc(0x0800, Buffer(1200, 7));
    const auto send = [&](Net &n, unsigned skip, auto change) {
        for (unsigned i = 0; i < 3; ++i) {
            if (i == skip) continue;
            Air a;
            a.sequence = 40, a.fragment = i, a.more = i < 2, a.number = 50 + i;
            change(a, i);
            n.give(a, Buffer(whole.begin() + i * 400, i == 2 ? whole.end() : whole.begin() + (i + 1) * 400));
        }
    };
    const auto same_as = [](Air &, unsigned) {};
    Net n;
    send(n, 9, same_as);
    CHECK(n.got.size() == 1 && n.got[0] == ethernet(kOwn, kPeer, 0x0800, Buffer(1200, 7)));
    for (int way = 0; way < 6; ++way) {
        Net m;
        send(m, way == 0 ? 1 : 9, [&](Air &a, unsigned i) {
            if (way == 1 && i == 1) a.number = 60;           /* a gap in the numbers */
            if (way == 2 && i == 1) a.key = 1;               /* another key */
            if (way == 3 && i == 1) a.encrypted = false;     /* a plain one in between */
            if (way == 4 && i == 2) a.sequence = 41;         /* the end of another frame */
            if (way == 5) a.receiver = kAll, a.key = 1, a.number += 100;
        });
        CHECK(m.got.empty());
    }
    Net k; /* a new key in the middle */
    Air a;
    a.sequence = 1, a.more = true, a.number = 1;
    k.give(a, Buffer(whole.begin(), whole.begin() + 400));
    k.r->pairwise_key(true);
    a.more = false, a.fragment = 1, a.number = 2;
    k.give(a, Buffer(400));
    CHECK(k.got.empty());
    Net big; /* longer than any frame may be */
    for (unsigned i = 0; i < 9; ++i) {
        a.sequence = 2, a.fragment = i, a.more = i < 8, a.number = 10 + i;
        big.give(a, Buffer(400, 0xAA));
    }
    CHECK(big.got.empty());
    return 0;
}

static int order() {
    Net n;
    n.r->agree(0, 4090, 8);
    n.data(4090, 1, 'a');
    n.data(4092, 3, 'c');
    n.data(4093, 4, 'd');
    CHECK(n.marks() == "a");
    n.data(4091, 2, 'b');
    CHECK(n.marks() == "bcd");
    n.data(4093, 4, 'd', true); /* late, twice, and around the end of the numbers */
    n.data(4095, 6, 'f');
    n.data(4095, 6, 'f', true);
    n.data(0, 7, 'g');
    CHECK(n.marks().empty() && n.r->drops().late == 1 && n.r->drops().twice == 1);
    n.data(4094, 5, 'e');
    CHECK(n.marks() == "efg");
    /* A gap ends after a while, and not before. */
    n.data(3, 10, 'j');
    n.now += 90000;
    n.r->tick(n.now);
    CHECK(n.marks().empty());
    n.now += 20000;
    n.r->tick(n.now);
    CHECK(n.marks() == "j");
    n.data(2, 9, 'i'); /* too late now */
    CHECK(n.marks().empty());
    /* Beyond the window: it moves. */
    n.data(5, 12, 'l');
    n.data(12, 19, 's');
    CHECK(n.marks() == "l");
    n.data(200, 30, 'z');
    CHECK(n.marks() == "s");
    n.r->move(0, 200);
    CHECK(n.marks() == "z");
    n.r->move(0, 150); /* backwards: ignored */
    n.data(203, 33, '3');
    n.data(202, 32, '2');
    n.r->disagree(0); /* hands over what waits, in order */
    CHECK(n.marks() == "23");
    /* A replay inside a window, with a number of its own on the outside. */
    n.r->agree(0, 300, 64);
    n.data(300, 40, 'A');
    n.data(301, 40, 'B');
    n.data(302, 41, 'C');
    CHECK(n.marks() == "AC");
    /* An aggregate in parts waits until it is whole. */
    n.r->agree(0, 400, 64);
    Air p;
    p.ethernet = true, p.sequence = 401, p.number = 51, p.part = 3;
    n.give(p, ethernet(kOwn, kPeer, 0x0800, {'2'}));
    p.part = 1;
    n.give(p, ethernet(kOwn, kPeer, 0x0800, {'3'}));
    n.data(402, 52, '4');
    CHECK(n.marks().empty());
    n.data(400, 50, '1');
    CHECK(n.marks() == "1234");
    return 0;
}

/* All parts of an aggregate were one packet: one with another number was mixed in. */
static int mixed_parts() {
    for (const bool window : {false, true}) {
        Net n;
        if (window) n.r->agree(0, 5, 64);
        Air p;
        p.ethernet = true, p.sequence = 5, p.number = 9, p.part = 3;
        n.give(p, ethernet(kOwn, kPeer, 0x0800, {'1'}));
        p.part = 2, p.number = 10;
        n.give(p, ethernet(kOwn, kPeer, 0x0800, {'2'}));
        p.part = 1, p.number = 9;
        n.give(p, ethernet(kOwn, kPeer, 0x0800, {'3'}));
        CHECK(n.marks() == "13" && n.r->drops().replayed == 1);
    }
    return 0;
}

/* Random order, losses and repeats within what a sender may do: each frame at most once, in order, and none that arrived
 * in time is missing. Then random bytes: only that nothing is written or read out of place. */
static int storm() {
    std::mt19937 random(7);
    for (int round = 0; round < 60; ++round) {
        Net n;
        const uint32_t start = random() & 0xFFF, count = 3000;
        n.r->agree(0, start, 64);
        std::vector<bool> lost(count);
        std::vector<uint32_t> waiting;
        uint32_t next = 0, base = 0;
        size_t arrived = 0;
        std::vector<bool> here(count);
        while (base < count) {
            while (next < count && next < base + 64) waiting.push_back(next++);
            const size_t i = random() % waiting.size();
            const uint32_t s = waiting[i];
            Air a;
            a.sequence = (start + s) & 0xFFF, a.number = s + 1;
            const bool drop = random() % 50 == 0;
            if (drop) lost[s] = true;
            else n.give(a, llc(0x0800, {static_cast<uint8_t>(s), static_cast<uint8_t>(s >> 8)})), ++arrived;
            here[s] = true;
            if (random() % 10 == 0 && !drop) n.give(a, llc(0x0800, {static_cast<uint8_t>(s), static_cast<uint8_t>(s >> 8)}));
            waiting.erase(waiting.begin() + static_cast<long>(i));
            while (base < count && here[base]) ++base;
        }
        n.now += 1000000;
        for (int i = 0; i < 100; ++i) n.r->tick(n.now += 200000);
        CHECK(n.got.size() == arrived);
        uint32_t want = 0;
        for (const Buffer &f : n.got) {
            while (lost[want]) ++want;
            CHECK(f[14] + f[15] * 256u == want);
            ++want;
        }
    }
    Net n;
    n.r->agree(3, 0, 64);
    for (int i = 0; i < 300000; ++i) {
        Buffer b(24 + random() % 400);
        for (uint8_t &v : b) v = static_cast<uint8_t>(random());
        model::put32(b, 0, static_cast<uint32_t>(b.size()) | (random() % 4 ? 2u : random() % 32) << 27);
        if (random() % 4) model::put32(b, 4, (le32(&b[4]) & 0xF160FFFF) | 4u << 16);
        if (random() % 2) model::put32(b, 8, le32(&b[8]) & ~(3u << 23));
        Event e{};
        Frame f{};
        const Received what = decode(view(b), e, f);
        if (what == Received::Frame) {
            CHECK(f.data.data >= b.data() && f.data.count && f.data.data + f.data.count <= b.data() + b.size());
            if (f.data.count >= 26 && !f.ethernet) { /* near enough to a real one to get far */
                uint8_t *p = const_cast<uint8_t *>(f.data.data);
                p[0] = 0x88, p[1] = static_cast<uint8_t>((p[1] & 0xFC) | 2);
                copy(p + 4, kOwn, 6), copy(p + 10, kAp, 6);
            }
            n.r->receive(f, n.now += random() % 3000);
            n.r->tick(n.now);
        }
        (void)decode_sent(view(b), [](uint16_t) {});
    }
    for (const Buffer &f : n.got) CHECK(f.size() >= 14 && f.size() <= 1514);
    return 0;
}

int main() { return transmit() || conversion() || protection() || fragments() || order() || mixed_parts() || storm(); }
