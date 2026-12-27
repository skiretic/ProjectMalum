// SPDX-License-Identifier: MIT
/* Host test: the packets in macOS's H4 stream, the answers to vendor commands, and the simulated controller. */
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bt_link_stats.hpp"
#include "bt_packets.hpp"
#include "bt_sim_controller.hpp"

using namespace malum::bt;
using Bytes = std::vector<uint8_t>;

namespace {

int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

uint64_t g_now;
std::vector<Bytes> g_received;
std::vector<std::string> g_said;

struct Host {
    sim::Controller radio{};
    explicit Host(sim::Faults faults = {}) {
        g_received.clear();
        radio.set_up([] { return g_now; },
                     [](uint8_t *to, uint32_t n) {
                         for (uint32_t i = 0; i < n; ++i)
                             to[i] = static_cast<uint8_t>(0x30 + i);
                     },
                     [](uint16_t, uint8_t) {}, [](const char *what, uint32_t) { g_said.emplace_back(what); },
                     faults);
    }
    bool start() {
        return radio.start({this,
                            [](void *, const uint8_t *data, uint32_t n) {
                                // What the controller sends is well-formed: the right length, for events and data.
                                CHECK(n >= 3 &&
                                      (data[0] == 4 ? n == 3u + data[2]
                                                    : data[0] == 2 && n == 5u + (data[3] | data[4] << 8)));
                                g_received.emplace_back(data, data + n);
                            },
                            [](void *) {}});
    }
    // The events that a command leads to at once.
    std::vector<Bytes> ask(uint16_t opcode, Bytes parameters = {}) {
        Bytes p{1, static_cast<uint8_t>(opcode), static_cast<uint8_t>(opcode >> 8),
                static_cast<uint8_t>(parameters.size())};
        p.insert(p.end(), parameters.begin(), parameters.end());
        CHECK(packet_bytes(p.data(), static_cast<uint32_t>(p.size())) == p.size());
        g_received.clear();
        CHECK(radio.send(p.data(), static_cast<uint32_t>(p.size())) && radio.service());
        return g_received;
    }
    // The return parameters behind status 0.
    Bytes values(uint16_t opcode, Bytes parameters = {}) {
        const auto events = ask(opcode, parameters);
        if (events.size() != 1 || events[0].size() < 7 || events[0][1] != 0x0e ||
            (events[0][4] | events[0][5] << 8) != opcode || events[0][6]) {
            CHECK(!"command complete");
            return {};
        }
        return {events[0].begin() + 7, events[0].end()};
    }
    bool pass(uint64_t us) {
        g_now += us;
        return radio.service();
    }
};

void test_packets() {
    const uint8_t command[]{1, 0x03, 0x0c, 2}, data[]{2, 1, 0, 0xfb, 0}, voice[]{3, 1, 0, 60};
    CHECK(packet_bytes(command, 0) == 0 && packet_bytes(command, 3) == 0 && packet_bytes(command, 4) == 6);
    CHECK(packet_bytes(data, 4) == 0 && packet_bytes(data, 5) == 256);
    CHECK(packet_bytes(voice, 3) == 0 && packet_bytes(voice, 4) == 64);
    const uint8_t longest[]{2, 1, 0, 0, 4}, longer[]{2, 1, 0, 1, 4};
    CHECK(packet_bytes(longest, 5) == kMaxPacketBytes && packet_bytes(longer, 5) == kBadPacket);
    for (const uint8_t type : {0, 4, 5, 6, 255})
        CHECK(packet_bytes(&type, 1) == kBadPacket);
}

void test_vendor() {
    uint8_t out[kVendorAnswerMax];
    const uint8_t chip[]{1, 0x79, 0xfc, 0}, other[]{1, 0x4e, 0xfd, 1, 0}, last_standard[]{1, 0xff, 0xfb, 0};
    const uint8_t acl[]{2, 0x79, 0xfc, 0, 0};
    CHECK(vendor_command(chip) && vendor_command(other) && !vendor_command(last_standard) &&
          !vendor_command(acl));
    const uint8_t chip_answer[]{4, 0x0e, 10, 1, 0x79, 0xfc, 0, 0x5c, 0, 0, 0, 0, 0};
    CHECK(vendor_answer(chip, out) == sizeof(chip_answer) &&
          !std::memcmp(out, chip_answer, sizeof(chip_answer)));
    const uint8_t unknown[]{4, 0x0e, 4, 1, 0x4e, 0xfd, 1};
    CHECK(vendor_answer(other, out) == sizeof(unknown) && !std::memcmp(out, unknown, sizeof(unknown)));
}

void test_stats() {
    LinkStats s{};
    const auto got = [&](Bytes p, uint64_t now) { s.got(p.data(), static_cast<uint32_t>(p.size()), now); };
    got({4, 0x0e, 11, 1, 5, 0x10, 0, 0xfd, 3, 64, 8, 0, 8, 0}, 1);
    CHECK(s.buffers == 8 && s.buffer_bytes == 1021);
    got({4, 3, 11, 0, 0x32, 0, 1, 2, 3, 4, 5, 6, 1, 0}, 1);
    got({4, 3, 11, 4, 0x32, 0, 1, 2, 3, 4, 5, 6, 1, 0}, 1); // Failed: no link.
    got({4, 3, 11, 0, 0x33, 0, 1, 2, 3, 4, 5, 6, 0, 0}, 1); // Voice: another kind of link.
    CHECK(s.links == 1);
    const Bytes data{2, 0x32, 0x20, 1, 2};
    for (uint64_t t : {1000u, 11000u, 41000u})
        s.sent(data.data(), t);
    CHECK(s.sent_packets == 3 && s.sent_bytes == 3 * 513 && s.in_flight == 3 && s.longest_gap == 30000);
    got({4, 0x13, 5, 1, 0x32, 0, 2, 0}, 51000);
    CHECK(s.in_flight == 1 && s.taken_packets == 2 && s.longest_wait == 50000 && s.most_in_flight == 3);
    got({4, 0x13, 5, 1, 0x32, 0, 9, 0}, 52000); // More than there were.
    CHECK(s.in_flight == 0 && s.longest_wait == 50000);
    got({4, 0x13, 5, 200, 0x32, 0, 1, 0}, 52000); // Lies about its length.
    got({4, 0x13, 0}, 52000);
    s.sent(data.data(), 5000000); // After a pause, which is no gap.
    CHECK(s.longest_gap == 30000 && s.in_flight == 1);
    got({4, 5, 4, 0, 0x32, 0, 8}, 5000001);
    CHECK(s.links == 0 && s.ended == 1 && s.last_reason == 8 && s.in_flight == 0);
    s.reported();
    CHECK(!s.longest_wait && !s.longest_gap && s.sent_packets == 4);

    RestartLimit limit{};
    limit.up(0);
    CHECK(limit.again(1000) && limit.again(2000) && limit.again(3000) && !limit.again(4000));
    limit = {};
    for (uint64_t t = 0; t < 10; ++t) { // One that works for a while in between may die often.
        limit.up(t * 100000000);
        CHECK(limit.again(t * 100000000 + 60000000));
    }
}

void test_settled() {
    uint8_t out[kSettledBytes];
    const auto settled = [&](Bytes e) { return settle_refusal(e.data(), static_cast<uint32_t>(e.size()), out); };
    for (const uint8_t low : {0x5b, 0x2c, 0x3c}) { // As the device sent them, and in the other form.
        CHECK(settled({4, 0x0f, 4, 1, 5, low, 0x0c}) && !std::memcmp(out, Bytes({4, 0x0e, 4, 5, low, 0x0c, 0}).data(), 7));
        CHECK(settled({4, 0x0e, 4, 3, low, 0x0c, 1}) && !std::memcmp(out, Bytes({4, 0x0e, 4, 3, low, 0x0c, 0}).data(), 7));
    }
    CHECK(!settled({4, 0x0f, 4, 1, 1, 0x56, 0x0c}) && !settled({4, 0x0f, 4, 0x0c, 1, 0x5b, 0x0c}));
    CHECK(!settled({4, 0x0e, 4, 1, 0x5b, 0x0c, 0}) && !settled({4, 0x0f, 4, 1, 1, 0x5b, 0x04}) && !settled({4, 0x0f, 0}));
    CHECK(!settled({2, 0x0f, 4, 1, 1, 0x5b, 0x0c}));
    Host host;
    CHECK(host.start());
    const auto refusal = host.ask(0x0c5b, {0});
    CHECK(refusal.size() == 1 && settled(refusal[0]));
    // Read Local Supported Commands: three more, and nothing else is changed.
    const auto answer = host.ask(0x1002);
    uint8_t list[kCommandListBytes];
    CHECK(answer.size() == 1 && answer[0].size() == kCommandListBytes);
    CHECK(name_settings(answer[0].data(), kCommandListBytes, list));
    Bytes wanted = answer[0];
    CHECK(!(wanted[7 + 10] & 2) && !(wanted[7 + 11] & 0x40) && !(wanted[7 + 18] & 8));
    wanted[7 + 10] |= 2, wanted[7 + 11] |= 0x40, wanted[7 + 18] |= 8;
    CHECK(!std::memcmp(list, wanted.data(), kCommandListBytes));
    Bytes failed = answer[0];
    failed[6] = 1;
    CHECK(!name_settings(failed.data(), kCommandListBytes, list) && !name_settings(answer[0].data(), 70, list));
}

void test_commands() {
    Host host;
    const uint8_t reset[]{1, 3, 0x0c, 0};
    CHECK(!host.radio.send(reset, 4) && !host.radio.service()); // Not started.
    CHECK(host.start());
    CHECK(host.values(0x0c03).empty());
    CHECK(host.values(0x1001).size() == 8 && host.values(0x1002).size() == 64);
    CHECK(host.values(0x1009) == Bytes(sim::kOwnAddress, sim::kOwnAddress + 6));
    CHECK(host.values(0x1005) == Bytes({0xfd, 3, 64, 8, 0, 8, 0}) &&
          host.values(0x2002) == Bytes({251, 0, 8}));
    Host newer({0, false, false, nullptr, true});
    CHECK(newer.start() && newer.values(0x2003) == Bytes({0xfd, 0x7d, 1, 0xfc, 0, 0, 0, 0}));
    CHECK(newer.values(0x2060) == Bytes({251, 0, 8, 0, 0, 0}) && newer.values(0x203a) == Bytes({251, 0}));
    CHECK(newer.ask(0x2042, {0, 0, 0, 0, 0, 0})[0][6] == 0 && host.ask(0x2060)[0][6] == 1);
    CHECK(host.start());
    Bytes name(248);
    std::memcpy(name.data(), "malum", 5);
    CHECK(host.values(0x0c13, name).empty() && host.values(0x0c14) == name);
    CHECK(host.values(0x0c56, {1}).empty() && host.values(0x0c55) == Bytes({1}));
    CHECK(host.values(0x1004, {1}) == Bytes({1, 2, 1, 0, 0, 0, 0, 0, 0, 0}));
    CHECK(host.values(0x0c03).empty() && host.values(0x0c55) == Bytes({0})); // Reset forgets.
    // FIPS 197, appendix B, in HCI's byte order.
    const Bytes key{0x3c, 0x4f, 0xcf, 0x09, 0x88, 0x15, 0xf7, 0xab,
                    0xa6, 0xd2, 0xae, 0x28, 0x16, 0x15, 0x7e, 0x2b};
    const Bytes text{0x34, 0x07, 0x37, 0xe0, 0xa2, 0x98, 0x31, 0x31,
                     0x8d, 0x30, 0x5a, 0x88, 0xa8, 0xf6, 0x43, 0x32};
    const Bytes cipher{0x32, 0x0b, 0x6a, 0x19, 0x97, 0x85, 0x11, 0xdc,
                       0xfb, 0x09, 0xdc, 0x02, 0x1d, 0x84, 0x25, 0x39};
    Bytes both = key;
    both.insert(both.end(), text.begin(), text.end());
    CHECK(host.values(0x2017, both) == cipher);
    CHECK(host.values(0x2018).size() == 8);
    const auto unknown = host.ask(0x0ffe);
    CHECK(unknown.size() == 1 && unknown[0] == Bytes({4, 0x0e, 4, 1, 0xfe, 0x0f, 1}));
    CHECK(host.ask(0x0c35, {0}).empty());
}

bool contains(const Bytes &where, const char *what) {
    return std::string(where.begin(), where.end()).find(what) != std::string::npos;
}

void test_inquiry() {
    Host host;
    CHECK(host.start());
    CHECK(host.values(0x0c45, {2}).empty());
    auto events = host.ask(0x0401, {0x33, 0x8b, 0x9e, 4, 0});
    CHECK(events.size() == 1 && events[0] == Bytes({4, 0x0f, 4, 0, 1, 1, 4}));
    g_received.clear();
    CHECK(host.pass(1000000) && g_received.size() == 1 && g_received[0].size() == 258);
    CHECK(g_received[0][1] == 0x2f && contains(g_received[0], sim::kClassicName));
    CHECK(host.pass(1000000) && g_received.size() == 1); // Once.
    CHECK(host.pass(4000000) && g_received.size() == 2 && g_received[1] == Bytes({4, 1, 1, 0}));
    Bytes who(sim::kClassicAddress, sim::kClassicAddress + 6);
    who.insert(who.end(), {1, 0, 0, 0});
    events = host.ask(0x0419, who);
    CHECK(events.size() == 2 && events[1][1] == 7 && !events[1][3] && contains(events[1], sim::kClassicName));
    // Nobody answers a connection.
    Bytes connect{9, 9, 9, 9, 9, 9};
    connect.insert(connect.end(), {0x18, 0xcc, 1, 0, 0, 0, 0});
    CHECK(host.ask(0x0405, connect).size() == 1);
    g_received.clear();
    CHECK(host.pass(6000000) && g_received.size() == 1 && g_received[0][1] == 3 && g_received[0][3] == 4);
}

void test_low_energy() {
    Host host;
    CHECK(host.start());
    CHECK(host.values(0x200b, {1, 0x30, 0, 0x30, 0, 0, 0}).empty() && host.values(0x200c, {1, 0}).empty());
    g_received.clear();
    CHECK(host.pass(200000) && g_received.size() == 2);
    const auto &report = g_received[0];
    CHECK(report[1] == 0x3e && report[3] == 2 && contains(report, sim::kLowEnergyName));
    CHECK(report.size() == 15u + report[13] && g_received[1].size() == 15 && g_received[1][5] == 4);
    CHECK(host.pass(100000) && g_received.size() == 2 && host.pass(500000) && g_received.size() == 4);
    CHECK(host.values(0x200c, {1, 1}).empty()); // With the duplicate filter: once.
    g_received.clear();
    CHECK(host.pass(600000) && host.pass(600000) && g_received.size() == 2);
    CHECK(host.values(0x200c, {0, 0}).empty() && !host.radio.scanning());
}

// ---- macOS's part of a link

uint16_t get16(const Bytes &b, size_t at) {
    return static_cast<uint16_t>(b.at(at) | b.at(at + 1) << 8);
}

struct Link {
    Host &host;
    uint16_t handle;
    uint32_t piece;                                  // Bytes in one packet to the controller.
    std::vector<std::pair<uint16_t, Bytes>> inbox{}; // Channel and content of whole L2CAP packets.
    std::vector<Bytes> events{};
    Bytes partial{};
    unsigned sent = 0, finished = 0; // Packets to the controller, and those it reported as done.

    void take() {
        for (const auto &p : g_received) {
            if (p[0] == 4) {
                if (p[1] == 0x13) finished += get16(p, 6);
                events.push_back(p);
                continue;
            }
            CHECK((get16(p, 1) & 0xfff) == handle);
            if (get16(p, 1) >> 12 == 2) partial.clear();
            partial.insert(partial.end(), p.begin() + 5, p.end());
            if (partial.size() < 4 || partial.size() < 4u + get16(partial, 0)) continue;
            CHECK(partial.size() == 4u + get16(partial, 0));
            // Keys belong on an encrypted link, and macOS has to have heard that it is one.
            if (get16(partial, 2) == 6 && partial.size() > 4 && (partial[4] == 6 || partial[4] == 7))
                CHECK(event(8) && !(*event(8))[3]);
            inbox.emplace_back(get16(partial, 2), Bytes(partial.begin() + 4, partial.end()));
            partial.clear();
        }
        g_received.clear();
    }
    void run(uint64_t us) {
        for (uint64_t t = 0; t <= us; t += 50000) {
            CHECK(host.pass(50000));
            take();
        }
    }
    void command(uint16_t opcode, const Bytes &parameters) {
        host.ask(opcode, parameters);
        take();
        run(100000);
    }
    void send(uint16_t channel, const Bytes &content) {
        Bytes whole{static_cast<uint8_t>(content.size()), static_cast<uint8_t>(content.size() >> 8),
                    static_cast<uint8_t>(channel), static_cast<uint8_t>(channel >> 8)};
        whole.insert(whole.end(), content.begin(), content.end());
        for (size_t at = 0; at < whole.size(); at += piece) {
            const size_t n = std::min<size_t>(piece, whole.size() - at);
            Bytes p{2, static_cast<uint8_t>(handle), static_cast<uint8_t>(handle >> 8 | (at ? 0x10 : 0)),
                    static_cast<uint8_t>(n), static_cast<uint8_t>(n >> 8)};
            p.insert(p.end(), whole.begin() + at, whole.begin() + at + n);
            CHECK(host.radio.send(p.data(), static_cast<uint32_t>(p.size())));
            ++sent;
        }
        run(50000);
    }
    // The next packet on a channel; empty if there is none.
    Bytes next(uint16_t channel) {
        for (auto i = inbox.begin(); i != inbox.end(); ++i)
            if (i->first == channel) {
                const Bytes b = i->second;
                inbox.erase(i);
                return b;
            }
        return {};
    }
    const Bytes *event(uint8_t code) const {
        for (const auto &e : events)
            if (e[1] == code) return &e;
        return nullptr;
    }
};

const Bytes kKeyboard(sim::kClassicAddress, sim::kClassicAddress + 6);
Bytes join(Bytes a, const Bytes &b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// Opens a channel as macOS does and answers the device's own settings. Returns the device's channel, or 0.
uint16_t open_channel(Link &link, uint16_t service, uint16_t ours, uint16_t mtu) {
    const auto two = [](uint16_t v) { return Bytes{static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8)}; };
    link.send(1, join(Bytes{2, 7, 4, 0}, join(two(service), two(ours))));
    const Bytes answer = link.next(1);
    if (answer.size() != 12 || answer[0] != 3 || get16(answer, 8)) return 0;
    const uint16_t theirs = get16(answer, 4);
    CHECK(get16(answer, 6) == ours);
    const Bytes asked = link.next(1); // Its settings.
    CHECK(asked.size() == 12 && asked[0] == 4 && get16(asked, 4) == ours);
    link.send(1, join(Bytes{5, asked.at(1), 6, 0}, join(two(theirs), Bytes{0, 0, 0, 0})));
    link.send(1, join(Bytes{4, 8, 8, 0}, join(two(theirs), join(Bytes{0, 0, 1, 2}, two(mtu)))));
    const Bytes agreed = link.next(1);
    CHECK(agreed.size() == 10 && agreed[0] == 5 && get16(agreed, 4) == ours && !get16(agreed, 8));
    return theirs;
}

void pair_keyboard(Link &link) {
    link.command(0x0411, {1, 0});
    CHECK(link.event(0x17)); // It asks for a stored key.
    link.command(0x040c, kKeyboard);
    CHECK(link.event(0x31));
    link.command(0x042b, join(kKeyboard, {1, 0, 4}));
    CHECK(link.event(0x32) && link.event(0x33));
    link.command(0x042c, kKeyboard);
    const auto *key = link.event(0x18), *done = link.event(6);
    // Confirmed once more: refused, and nothing happens twice.
    const auto count = link.events.size();
    const auto again = link.host.ask(0x042c, kKeyboard);
    CHECK(again.size() == 1 && again[0][6] == 0x0c && link.events.size() == count);
    g_received.clear();
    CHECK(key && !std::memcmp(key->data() + 9, sim::kLinkKey, 16) && done && !(*done)[3]);
}

void listen(Link &link) {
    const uint16_t control = open_channel(link, 0x11, 0x50, 672),
                   interrupt = open_channel(link, 0x13, 0x51, 672);
    CHECK(control && interrupt && link.host.radio.keyboard().listening());
    link.send(control, {0x71});
    CHECK(link.next(0x50) == Bytes({0})); // Report protocol: accepted.
}

std::string typed(Link &link) {
    std::string text;
    for (Bytes r = link.next(0x51); !r.empty(); r = link.next(0x51)) {
        CHECK(r.size() == 10 && r[0] == 0xa1 && r[1] == 1);
        if (r[4]) text += static_cast<char>('a' + r[4] - 4);
    }
    return text;
}

void test_keyboard() {
    Host host;
    CHECK(host.start() && host.values(0x0c56, {1}).empty());
    Link link{host, sim::kClassicHandle, sim::kClassicBytes};
    link.command(0x0405, join(kKeyboard, {0x18, 0xcc, 1, 0, 0, 0, 0}));
    link.run(500000);
    CHECK(link.event(3) && !(*link.event(3))[3]);
    CHECK(!open_channel(link, 0x11, 0x50, 672)); // Not without encryption.
    CHECK(!open_channel(link, 0x77, 0x50, 672)); // No such service.
    // The records, in one piece and in many: the same bytes.
    const uint16_t records = open_channel(link, 1, 0x4f, 672);
    const auto fetch = [&](uint16_t most) {
        Bytes all, more{0};
        for (unsigned i = 0; i < 40; ++i) {
            Bytes ask{0x35,
                      3,
                      0x19,
                      0x11,
                      0x24,
                      static_cast<uint8_t>(most >> 8),
                      static_cast<uint8_t>(most),
                      0x35,
                      5,
                      0x0a,
                      0,
                      0,
                      0xff,
                      0xff};
            ask = join(ask, more);
            link.send(records, join(Bytes{6, 0, 1, 0, static_cast<uint8_t>(ask.size())}, ask));
            const Bytes a = link.next(0x4f);
            if (a.size() < 8 || a[0] != 7) {
                CHECK(!"records");
                break;
            }
            const size_t n = a[5] << 8 | a[6];
            CHECK(n <= most);
            all.insert(all.end(), a.begin() + 7, a.begin() + 7 + n);
            more = Bytes(a.begin() + 7 + n, a.end());
            if (more == Bytes{0}) break;
        }
        return all;
    };
    const Bytes whole = fetch(0xffff);
    CHECK(whole.size() > 200 && whole[0] == 0x36 && whole.size() == 3u + (whole[1] << 8 | whole[2]));
    CHECK(fetch(48) == whole && contains(whole, sim::kClassicName));
    link.command(0x0413, {1, 0, 1}); // Encryption before pairing: refused.
    CHECK(link.event(8) && (*link.event(8))[3] == 6);
    link.events.clear();
    pair_keyboard(link);
    link.command(0x0413, {1, 0, 1});
    CHECK(link.event(8) && !(*link.event(8))[3] && (*link.event(8))[6] == 1);
    listen(link);
    CHECK(typed(link).empty());
    link.run(5000000);
    CHECK(typed(link) == sim::kTyped);
    link.run(9000000);
    CHECK(typed(link).empty()); // Once.
    CHECK(link.finished == link.sent);
    link.events.clear();
    link.command(0x0406, {1, 0, 0x13});
    CHECK(link.event(5) && (*link.event(5))[6] == 0x16 && !host.radio.overruns());
}

// After a restart of macOS: the keyboard calls, macOS has the key.
void test_keyboard_returns() {
    for (const bool right : {true, false}) {
        Host host;
        CHECK(host.start() && host.values(0x0c56, {1}).empty() && host.values(0x0c1a, {2}).empty());
        Link link{host, sim::kClassicHandle, sim::kClassicBytes};
        link.run(7000000);
        CHECK(link.event(4) && !link.event(3));
        link.command(0x0409, join(kKeyboard, {0}));
        // It asks for its first channel at once; macOS lets it wait and checks the key.
        const Bytes call = link.next(1);
        CHECK(call.size() == 8 && call[0] == 2 && get16(call, 4) == 0x11);
        link.send(1, join(join(Bytes{3, call[1], 8, 0, 0x70, 0}, {call[6], call[7]}), {1, 0, 2, 0}));
        link.run(1000000);
        CHECK(link.next(1).empty());
        link.command(0x0411, {1, 0});
        Bytes key(sim::kLinkKey, sim::kLinkKey + 16);
        key[3] = static_cast<uint8_t>(key[3] ^ !right);
        link.command(0x040b, join(kKeyboard, key));
        CHECK(link.event(6) && ((*link.event(6))[3] == 0) == right);
        link.command(0x0413, {1, 0, 1});
        if (!right) continue;
        link.send(1, join(join(Bytes{3, call[1], 8, 0, 0x70, 0}, {call[6], call[7]}), {0, 0, 0, 0}));
        const Bytes asked = link.next(1);
        CHECK(asked.size() == 12 && asked[0] == 4 && get16(asked, 4) == 0x70);
    }
    Host host; // A macOS that does not know it: three calls, then quiet.
    CHECK(host.start() && host.values(0x0c1a, {2}).empty());
    Link link{host, sim::kClassicHandle, sim::kClassicBytes};
    unsigned calls = 0;
    for (unsigned i = 0; i < 100; ++i) {
        link.events.clear();
        link.run(1000000);
        if (!link.event(4)) continue;
        ++calls;
        link.command(0x040a, join(kKeyboard, {0x0f}));
        CHECK(link.event(3) && (*link.event(3))[3] == 0x0f);
    }
    CHECK(calls == 3);
}

// Vol 3 Part H 2.2.3 and 2.2.4, written from the specification's formulas, most significant byte first as printed there.
using Block = std::array<uint8_t, 16>;
Block aes(const Block &key, const Block &in) {
    uint8_t k[16], b[16], o[16];
    std::reverse_copy(key.begin(), key.end(), k);
    std::reverse_copy(in.begin(), in.end(), b);
    sim::aes_little_endian(k, b, o);
    Block out;
    std::reverse_copy(o, o + 16, out.begin());
    return out;
}
Block c1(const Block &k, const Block &r, const Bytes &pres, const Bytes &preq, uint8_t rat, uint8_t iat,
         const Bytes &ia, const Bytes &ra) {
    const Bytes p1 = join(join(pres, preq), {rat, iat}), p2 = join(join({0, 0, 0, 0}, ia), ra);
    Block a;
    for (unsigned i = 0; i < 16; ++i)
        a[i] = r[i] ^ p1[i];
    a = aes(k, a);
    for (unsigned i = 0; i < 16; ++i)
        a[i] ^= p2[i];
    return aes(k, a);
}
Block s1(const Block &k, const Block &r1, const Block &r2) {
    Block r;
    std::copy(r1.begin() + 8, r1.end(), r.begin());
    std::copy(r2.begin() + 8, r2.end(), r.begin() + 8);
    return aes(k, r);
}
Bytes reversed(Bytes b) {
    std::reverse(b.begin(), b.end());
    return b;
}
template <class T> Bytes low_first(const T &block) {
    return reversed(Bytes(block.begin(), block.end()));
}

void test_pairing_arithmetic() { // The specification's samples, appendix D.
    const Block r{0x57, 0x83, 0xd5, 0x21, 0x56, 0xad, 0x6f, 0x0e,
                  0x63, 0x88, 0x27, 0x4e, 0xc6, 0x70, 0x2e, 0xe0};
    const Block confirm{0x1e, 0x1e, 0x3f, 0xef, 0x87, 0x89, 0x88, 0xea,
                        0xd2, 0xa7, 0x4d, 0xc5, 0xbe, 0xf1, 0x3b, 0x86};
    CHECK(c1({}, r, {5, 0, 8, 0, 0, 3, 2}, {7, 7, 0x10, 0, 0, 1, 1}, 0, 1,
             {0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6}, {0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6}) == confirm);
    const Block r1{0,    0x0f, 0x0e, 0x0d, 0x0c, 0x0b, 0x0a, 0x09,
                   0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    const Block r2{1, 2, 3, 4, 5, 6, 7, 8, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0};
    const Block key{0x9a, 0x1f, 0xe1, 0xf0, 0xe8, 0xb0, 0xf4, 0x9b,
                    0x5b, 0x42, 0x16, 0xae, 0x79, 0x6d, 0xa0, 0x62};
    CHECK(s1({}, r1, r2) == key);
}

const Bytes kSensorAddress(sim::kLowEnergyAddress, sim::kLowEnergyAddress + 6);

void connect_sensor(Link &link, uint8_t own_type) {
    link.command(0x200d, join(join(Bytes{0x60, 0, 0x30, 0, 0, 1}, kSensorAddress),
                              {own_type, 24, 0, 40, 0, 0, 0, 0xf4, 1, 0, 0, 0, 0}));
    link.run(400000);
    const auto *up = link.event(0x3e);
    CHECK(up && (*up)[3] == 1 && !(*up)[4] && get16(*up, 5) == sim::kLowEnergyHandle);
}

void test_sensor() {
    for (const uint8_t own_type : {0, 1}) {
        Host host;
        const Bytes random_address{0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
        CHECK(host.start() && host.values(0x2005, random_address).empty());
        Link link{host, sim::kLowEnergyHandle, 9}; // In small pieces.
        connect_sensor(link, own_type);
        const auto ask = [&](const Bytes &request) {
            link.send(4, request);
            return link.next(4);
        };
        CHECK(ask({2, 0xb9, 0}).at(0) == 3);
        const Bytes services = ask({0x10, 1, 0, 0xff, 0xff, 0, 0x28});
        CHECK(services.at(0) == 0x11 && services.at(1) == 6 && services.size() == 2 + 4 * 6);
        CHECK(ask({0x10, 14, 0, 0xff, 0xff, 0, 0x28}) == Bytes({1, 0x10, 14, 0, 0x0a}));
        CHECK(ask({8, 7, 0, 10, 0, 3, 0x28}) == Bytes({9, 7, 8, 0, 0x12, 9, 0, 0x19, 0x2a}));
        CHECK(ask({4, 10, 0, 10, 0}) == Bytes({5, 1, 10, 0, 2, 0x29}));
        CHECK(contains(ask({0x0a, 3, 0}), sim::kLowEnergyName));
        CHECK(ask({0x0a, 9, 0}) == Bytes({1, 0x0a, 9, 0, 5})); // The level: pair first.
        CHECK(ask({0x0a, 99, 0}) == Bytes({1, 0x0a, 99, 0, 1}));
        CHECK(ask({0x20, 1, 0, 2, 0}) == Bytes({1, 0x20, 0, 0, 6}));
        // Pair the old way, without a code.
        const Bytes request{1, 4, 0, 1, 16, 1, 1};
        link.send(6, request);
        const Bytes response = link.next(6);
        CHECK(response.size() == 7 && response[0] == 2 && !(response[3] & 8));
        Block ours;
        for (unsigned i = 0; i < 16; ++i)
            ours[i] = static_cast<uint8_t>(0xc0 + 3 * i);
        const Bytes ia = reversed(own_type ? random_address : Bytes(sim::kOwnAddress, sim::kOwnAddress + 6));
        const auto confirm = [&](const Block &random) {
            return low_first(c1({}, random, reversed(response), reversed(request), 1, own_type, ia,
                                reversed(kSensorAddress)));
        };
        link.send(6, join({3}, confirm(ours)));
        const Bytes promise = link.next(6);
        CHECK(promise.size() == 17 && promise[0] == 3);
        link.send(6, join({4}, low_first(ours)));
        const Bytes opened = link.next(6);
        CHECK(opened.size() == 17 && opened[0] == 4);
        Block theirs{};
        if (opened.size() == 17) std::reverse_copy(opened.begin() + 1, opened.end(), theirs.begin());
        CHECK(Bytes(promise.begin() + 1, promise.end()) == confirm(theirs));
        const Bytes zero(10);
        link.command(0x2019, join(join({0x40, 0}, zero), low_first(s1({}, theirs, ours))));
        CHECK(link.event(8) && !(*link.event(8))[3] && host.radio.sensor().encrypted());
        const Bytes key = link.next(6), which = link.next(6);
        CHECK(key.size() == 17 && key[0] == 6 && which.size() == 11 && which[0] == 7);
        CHECK(ask({0x0a, 9, 0}) == Bytes({0x0b, 87}));
        CHECK(ask({0x12, 10, 0, 1, 0}) == Bytes({0x13}));
        link.run(11000000);
        CHECK(link.next(4) == Bytes({0x1b, 9, 0, 86}) && link.next(4) == Bytes({0x1b, 9, 0, 85}));
        // Again, with the stored key; then with a wrong one.
        link.command(0x0406, {0x40, 0, 0x13});
        for (const bool right : {true, false}) {
            link.events.clear();
            connect_sensor(link, own_type);
            link.events.clear();
            Bytes stored(key.begin() + 1, key.end());
            stored[5] = static_cast<uint8_t>(stored[5] ^ !right);
            link.command(0x2019, join(join(Bytes{0x40, 0}, Bytes(which.begin() + 3, which.end())),
                                      join(Bytes{which[1], which[2]}, stored)));
            CHECK(link.event(8) && ((*link.event(8))[3] == 0) == right);
            CHECK((ask({0x0a, 9, 0}).at(0) == 0x0b) == right);
            link.command(0x0406, {0x40, 0, 0x13});
        }
        CHECK(!host.radio.overruns() && link.finished == link.sent);
    }
}

void test_wrong_pairing_and_bad_data() {
    Host host;
    CHECK(host.start());
    Link link{host, sim::kLowEnergyHandle, 251};
    connect_sensor(link, 0);
    link.send(6, {1, 4, 0, 1, 16, 1, 1});
    link.next(6);
    link.send(6, join({3}, Bytes(16, 7)));
    link.next(6);
    link.send(6, join({4}, Bytes(16, 9))); // Not what was promised.
    CHECK(link.next(6) == Bytes({5, 4}));
    // Nonsense must not be answered as if it were good, nor leave the simulation's memory (address sanitizer).
    uint32_t x = 1;
    for (unsigned i = 0; i < 20000; ++i) {
        const auto r = [&] { return static_cast<uint8_t>((x = x * 1103515245u + 12345u) >> 16); };
        const unsigned n = r() % 40;
        Bytes p{2, static_cast<uint8_t>(r() & 1 ? 0x40 : 1), static_cast<uint8_t>(r() & 0x30),
                static_cast<uint8_t>(n), 0};
        for (unsigned k = 0; k < n; ++k)
            p.push_back(r() & 3 ? r() % 20 : r());
        if (n >= 4 && r() & 7) p[5] = static_cast<uint8_t>(n - 4), p[6] = 0, p[7] = r() % 8, p[8] = 0;
        (void)host.radio.send(p.data(), static_cast<uint32_t>(p.size()));
        CHECK(host.pass(1000));
    }
    // More than the buffers hold: noticed.
    const uint32_t before = host.radio.overruns();
    const uint8_t small[]{2, 0x40, 0, 5, 0, 1, 0, 4, 0, 0x1e};
    for (unsigned i = 0; i < 9; ++i)
        CHECK(host.radio.send(small, sizeof(small)));
    CHECK(host.radio.overruns() == before + 1);
}

void test_faults() {
    Host dies({3000000, false, false, nullptr, false});
    CHECK(dies.start() && dies.pass(1000000) && !dies.pass(3000000));
    const uint8_t reset[]{1, 3, 0x0c, 0};
    CHECK(!dies.radio.send(reset, 4) && !dies.radio.service());
    dies.radio.stop();
    CHECK(dies.start() && dies.values(0x0c03).empty() && dies.pass(9000000) && dies.radio.starts() == 2);
    Host never({0, true, false, nullptr, false});
    CHECK(!never.start());
    Host stays({3000000, false, true, nullptr, false});
    CHECK(stays.start() && !stays.pass(4000000));
    stays.radio.stop();
    CHECK(!stays.start());
    // More commands than there is room for answers: refused, not lost.
    Host host;
    CHECK(host.start());
    const uint8_t name[]{1, 0x14, 0x0c, 0};
    unsigned taken = 0;
    while (host.radio.send(name, 4))
        ++taken;
    g_received.clear();
    CHECK(taken > 8 && host.radio.service() && g_received.size() == taken && host.radio.send(name, 4));
}

} // namespace

int main() {
    test_packets();
    test_vendor();
    test_stats();
    test_settled();
    test_commands();
    test_inquiry();
    test_low_energy();
    test_keyboard();
    test_keyboard_returns();
    test_pairing_arithmetic();
    test_sensor();
    test_wrong_pairing_and_bad_data();
    test_faults();
    if (g_failures) return 1;
    std::puts("bluetooth packets and simulated controller: OK");
    return 0;
}
