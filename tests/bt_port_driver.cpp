// SPDX-License-Identifier: MIT
/* Host test: the packets in macOS's H4 stream, the answers to vendor commands, and the simulated controller. */
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

struct Host {
    sim::Controller radio{};
    explicit Host(sim::Faults faults = {}) {
        g_received.clear();
        radio.set_up([] { return g_now; },
                     [](uint8_t *to, uint32_t n) {
                         for (uint32_t i = 0; i < n; ++i)
                             to[i] = static_cast<uint8_t>(0x30 + i);
                     },
                     [](uint16_t, uint8_t) {}, faults);
    }
    bool start() {
        return radio.start({this,
                            [](void *, const uint8_t *data, uint32_t n) {
                                // What the controller sends is well-formed: an event with the right length.
                                CHECK(n >= 3 && data[0] == 4 && n == 3u + data[2]);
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
    Bytes connect(sim::kClassicAddress, sim::kClassicAddress + 6);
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

void test_faults() {
    Host dies({3000000, false, false, nullptr});
    CHECK(dies.start() && dies.pass(1000000) && !dies.pass(3000000));
    const uint8_t reset[]{1, 3, 0x0c, 0};
    CHECK(!dies.radio.send(reset, 4) && !dies.radio.service());
    dies.radio.stop();
    CHECK(dies.start() && dies.values(0x0c03).empty() && dies.pass(9000000) && dies.radio.starts() == 2);
    Host never({0, true, false, nullptr});
    CHECK(!never.start());
    Host stays({3000000, false, true, nullptr});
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
    test_commands();
    test_inquiry();
    test_low_energy();
    test_faults();
    if (g_failures) return 1;
    std::puts("bluetooth packets and simulated controller: OK");
    return 0;
}
