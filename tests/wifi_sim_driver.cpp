// SPDX-License-Identifier: MIT
/* The simulated radio with the driver's own join, handshake and key code on top, against a clock that moves with every
 * look at it and with every sleep. */
#include "vma2_kpi.hpp"
#include "wifi_native_sae_join.hpp"
#include "mt6893_wifi_mac.hpp"
#include "wifi_sim_radio.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

using namespace malum::wifi_native;
using namespace malum::wifi_native::native;
using malum::now_usec;
using sim::Security;

#define CHECK(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        std::abort(); \
    } \
} while (false)

namespace {

bool password_key(ByteView password, ByteView ssid, uint8_t (&out)[32]) {
    native::JoinSecret secret{};
    secret.set(password.bytes, static_cast<unsigned>(password.count), true);
    if (!secret.make_wpa2_key(ssid)) return false;
    memcpy(out, secret.bytes, sizeof(out));
    return true;
}

using Bytes = std::vector<uint8_t>;
using State = RadioLink::Station;
uint64_t clock_ns = 1000000000, random_state = 1;
constexpr uint64_t kSecond = 1000000000;

ByteView view(const Bytes &bytes) { return {bytes.data(), bytes.size()}; }

Bytes unhex(const char *digits) {
    Bytes out;
    for (; digits[0] && digits[1]; digits += 2)
        out.push_back(static_cast<uint8_t>(std::stoul(std::string(digits, 2), nullptr, 16)));
    return out;
}

// What the worker in wifi_native_boot.cpp does with a radio, without Apple's objects.
struct Station {
    RadioDevice &device;
    RadioLink &radio;
    uint8_t own[6]{};
    LinkCounters counters{};
    Wpa2Supplicant wpa2;
    SaeJoin sae;
    PendingEapolReply pending{};
    InstalledKey keys{};
    StationBss bss;
    Bytes early;
    std::vector<Bytes> received;
    bool sae_link = false, accepted = false, stop_scan = false;
    unsigned group_messages = 0;

    explicit Station(RadioDevice &d) : device(d), radio(d.link()) { CHECK(start()); }
    ~Station() { device.dispose(); }

    bool start() {
        const RadioEvents events{this, on_frame, on_authentication, [](void *) { CHECK(false); }, on_scan, &counters};
        return device.start(events, own);
    }
    static void on_frame(void *context, ByteView frame) {
        auto &self = *static_cast<Station *>(context);
        if (!eapol_frame(frame)) {
            self.received.emplace_back(frame.bytes, frame.bytes + frame.count);
        } else if (self.wpa2.armed()) {
            self.eapol(frame);
        } else if (self.sae_link) {
            self.early.assign(frame.bytes, frame.bytes + frame.count);
        }
    }
    void eapol(ByteView frame) {
        Wpa2Supplicant::Result result{};
        wpa2.process_eapol(frame, aes128_decrypt_block, result);
        using Action = Wpa2Supplicant::Action;
        group_messages += result.action == Action::InstallGtkAndSendG2;
        if (result.action != Action::None && result.action != Action::MicMismatch)
            (void)stage_pending_eapol(pending, result);
    }
    static void on_authentication(void *context, RadioLink::Authentication what, ByteView frame) {
        static_cast<Station *>(context)->sae.event(what, frame);
    }
    static bool on_scan(void *context) {
        auto &self = *static_cast<Station *>(context);
        self.keys_and_replies();
        CHECK(self.device.rest(Pace::Active, false));
        return !self.stop_scan;
    }

    void keys_and_replies() {
        if (!pending.active) return;
        const auto state = radio.station();
        if (state == State::Idle || state == State::Failed || service_pending_eapol(pending, keys, radio, now_usec()).done)
            erase_secret(&pending, sizeof(pending));
    }
    bool pass() {
        if (!radio.service()) return false;
        if (sae_link) {
            if (sae.service(radio, bss, kpi_read_random, now_usec()) == SaeJoin::Result::Accepted) accepted = true;
            if (accepted && !wpa2.armed() && radio.station() == State::Associated) {
                uint8_t ies[kRsnIeMax + kRsnxeMax], rsnxe[kRsnxeMax];
                unsigned extension = 0;
                const unsigned rsn = radio.association_rsn(ies, rsnxe, extension);
                CHECK(rsn == 28 + 16 && valid_ies({ies, rsn}) && rsn_personal({ies, rsn}, true));
                std::memcpy(ies + rsn, rsnxe, extension);
                CHECK(wpa2.arm_sae(sae.pmk(), bss, own, {ies, rsn + extension}, now_usec()));
                if (!early.empty()) eapol(view(early));
            }
        }
        keys_and_replies();
        CHECK(device.rest(Pace::Active, false));
        return true;
    }

    bool join(const char *name, const char *password, NetworkSearch search = {}) {
        const auto *network = sim::find_network(sim::text(name));
        const auto security = network ? network->security : Security::Open;
        wpa2.reset(), sae.reset();
        pending = {}, keys = {}, early.clear(), received.clear();
        sae_link = security == Security::Wpa3, accepted = false;
        uint8_t pmk[32]{};
        if (security == Security::Wpa2) CHECK(password_key(sim::text(password), sim::text(name), pmk));
        // As macOS writes it: no group management cipher for WPA2, no PMKID for WPA3.
        const auto rsn = sim::rsn_element(security);
        const NetworkKey key = security == Security::Open ? NetworkKey{}
                               : sae_link ? NetworkKey{sim::text(password).bytes, static_cast<unsigned>(sim::text(password).count), true}
                                          : NetworkKey{pmk, 32, false};
        if (!join_network(radio, sim::text(name), rsn, security == Security::Open, sae_link, key, search, bss))
            return false;
        CHECK(radio.station() == State::Joining && same_bytes(radio.bssid(), bss.bssid, 6));
        if (security == Security::Wpa2) CHECK(wpa2.arm(pmk, bss.bssid, own, radio.last_assoc_rsn(), now_usec()));
        if (sae_link) CHECK(sae.arm(sim::text(password), sim::text(name), own, now_usec()));
        return true;
    }
    // Runs until the join or the link ends; returns the seconds it took.
    double settle(State wanted, unsigned limit_s) {
        const uint64_t began = clock_ns;
        while (radio.station() != wanted) {
            CHECK(clock_ns - began < limit_s * kSecond);
            CHECK(wanted == State::Failed || radio.station() != State::Failed);
            CHECK(pass());
        }
        return static_cast<double>(clock_ns - began) / kSecond;
    }
    void run(double seconds) {
        const uint64_t until = clock_ns + static_cast<uint64_t>(seconds * kSecond);
        while (clock_ns < until)
            CHECK(pass());
    }

    Bytes frame(uint16_t type, const Bytes &payload, bool broadcast = false) {
        Bytes out(bss.bssid, bss.bssid + 6);
        if (broadcast) out.assign(6, 0xff);
        out.insert(out.end(), own, own + 6);
        out.insert(out.end(), {static_cast<uint8_t>(type >> 8), static_cast<uint8_t>(type)});
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    }
    Bytes arp() {
        Bytes request{0, 1, 8, 0, 6, 4, 0, 1};
        request.insert(request.end(), own, own + 6);
        request.insert(request.end(), {10, 77, 0, 2, 0, 0, 0, 0, 0, 0, 10, 77, 0, 1});
        return frame(0x0806, request, true);
    }
    // Asks for the host's address and expects the answer.
    void exchange() {
        received.clear();
        CHECK(radio.send_data(view(arp())) == RadioLink::Tx::Sent);
        run(0.02);
        CHECK(received.size() == 1 && received[0].size() == 42 && received[0][21] == 2);
        CHECK(std::memcmp(received[0].data(), own, 6) == 0);
        CHECK(std::memcmp(received[0].data() + 22, bss.bssid, 6) == 0);
        CHECK(std::memcmp(received[0].data() + 28, sim::kSimHostIp, 4) == 0);
    }
};

uint16_t sum(const uint8_t *bytes, size_t count) {
    uint32_t total = 0;
    for (size_t i = 0; i < count; ++i)
        total += i & 1 ? bytes[i] : bytes[i] << 8;
    while (total >> 16)
        total = (total & 0xffff) + (total >> 16);
    return static_cast<uint16_t>(total);
}

void test_known_answers() {
    uint8_t key[32];
    // IEEE 802.11-2020, J.4.2.
    const auto expected = unhex("f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e");
    CHECK(password_key(sim::text("password"), sim::text("IEEE"), key) && Bytes(key, key + 32) == expected);
    // The key itself, written out. Not a password: too short, or 64 characters that are no hex digits.
    malum::mem_zero(key, sizeof(key));
    CHECK(password_key(sim::text("F42C6FC52DF0EBEF9EBB4B90B38A5F902e83fe1b135a70e23aed762e9710a12e"),
                   sim::text("IEEE"), key) &&
          Bytes(key, key + 32) == expected);
    CHECK(!password_key(sim::text("seven77"), sim::text("IEEE"), key));
    CHECK(!password_key(sim::text("g42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e"),
                    sim::text("IEEE"), key));
    // RFC 3394, 4.1, and back with the driver's own function.
    const auto kek = unhex("000102030405060708090a0b0c0d0e0f"),
               plain = unhex("00112233445566778899aabbccddeeff");
    Bytes wrapped(24), back(24);
    sim::aes_key_wrap(kek.data(), plain.data(), plain.size(), wrapped.data());
    CHECK(wrapped == unhex("1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5"));
    size_t bytes = 0;
    CHECK(Wpa2Supplicant::aes_key_unwrap(kek.data(), wrapped.data(), 24, back.data(), bytes,
                                         aes128_decrypt_block));
    CHECK(bytes == 16 && std::memcmp(back.data(), plain.data(), 16) == 0);
    for (unsigned i = 0; i < sim::kNetworkCount; ++i) {
        uint8_t ies[sim::kBeaconMax];
        const unsigned count = sim::beacon_elements(sim::kNetworks[i], true, ies);
        CHECK(count <= sizeof(ies) && valid_ies({ies, count}));
        const auto rsn = find_ie({ies, count}, 48);
        const auto security = sim::kNetworks[i].security;
        CHECK((rsn.count != 0) == (security != Security::Open));
        if (rsn.count) CHECK(rsn_personal(rsn, security == Security::Wpa3));
    }
}

void test_scan(Station &station) {
    struct Found {
        std::multiset<std::string> names;
        std::set<unsigned> channels;
    } found;
    const auto report = [](void *context, const ScanBss &bss) {
        auto &all = *static_cast<Found *>(context);
        all.names.emplace(reinterpret_cast<const char *>(bss.ssid.bytes), bss.ssid.count);
        all.channels.insert(bss.control_channel);
        CHECK(valid_ies(bss.information_elements) && bss.rssi < 0);
    };
    ScanCompletion done{};
    const uint64_t began = clock_ns;
    CHECK(station.radio.scan(report, &found, &done, nullptr) && done.received && !done.stopped);
    CHECK(clock_ns - began < 10 * kSecond && clock_ns - began > kSecond);
    CHECK(found.names.size() == sim::kNetworkCount && found.names.count("Malum WPA2") == 2);
    CHECK(found.names.count("") == 1 && !found.names.count("Malum Hidden"));
    CHECK((found.channels == std::set<unsigned>{1, 6, 11, 36, 149}));

    // By name, on one channel.
    found = {};
    const uint16_t channel = 0x1006;
    const ByteView name = sim::text("Malum Hidden");
    const ScanTarget target{true, &channel, 1, &name, 1};
    CHECK(station.radio.scan(report, &found, &done, &target));
    CHECK((found.names == std::multiset<std::string>{"Malum Hidden", "Malum WPA2"}));

    station.stop_scan = true;
    CHECK(!station.radio.scan(report, &found, &done, nullptr) && done.stopped && !done.received);
    station.stop_scan = false;
    CHECK(station.radio.set_radio_power(false) && !station.radio.scan(report, &found, &done, nullptr));
    CHECK(station.radio.set_radio_power(true));

    FirmwareScanChannels us, de;
    station.radio.read_channels(us);
    CHECK(station.radio.set_country("DE"));
    station.radio.read_channels(de);
    CHECK(us.count == 36 && de.count == us.count + 2 && de.country[0] == 'D');
    CHECK(station.radio.set_country("US"));
}

void test_open(Station &station) {
    CHECK(station.join("Malum Open", nullptr));
    CHECK(station.radio.send_data(view(station.arp())) == RadioLink::Tx::Failed); // Not before the association.
    CHECK(station.settle(State::Connected, 2) < 0.2);
    station.exchange();

    Bytes ip{0x45, 0, 0, 61, 0, 1, 0, 0, 64, 1, 0, 0, 10, 77, 0, 2, 10, 77, 0, 1, 8, 0, 0, 0, 0, 7, 0, 1};
    ip.resize(61, 0xa5);
    station.received.clear();
    CHECK(station.radio.send_data(view(station.frame(0x0800, ip))) == RadioLink::Tx::Sent);
    station.run(0.02);
    CHECK(station.received.size() == 1 && station.received[0].size() == 75);
    const auto *pong = station.received[0].data() + 14;
    CHECK(sum(pong, 20) == 0xffff && sum(pong + 20, 41) == 0xffff && pong[20] == 0 && pong[25] == 7);

    Bytes dhcp(20 + 8 + 236, 0);
    dhcp[0] = 0x45, dhcp[9] = 17, dhcp[23] = 67, dhcp[28] = 1, dhcp[29] = 1, dhcp[30] = 6;
    std::memcpy(&dhcp[28 + 28], station.own, 6);
    for (const uint8_t type : {uint8_t{1}, uint8_t{3}}) {
        Bytes message = dhcp;
        message.insert(message.end(), {0x63, 0x82, 0x53, 0x63, 53, 1, type, 255});
        message[2] = static_cast<uint8_t>(message.size() >> 8), message[3] = static_cast<uint8_t>(message.size());
        station.received.clear();
        CHECK(station.radio.send_data(view(station.frame(0x0800, message, true))) == RadioLink::Tx::Sent);
        station.run(0.02);
        CHECK(station.received.size() == 1);
        const auto &answer = station.received[0];
        CHECK(sum(&answer[14], 20) == 0xffff && std::memcmp(&answer[42 + 16], sim::kSimStationIp, 4) == 0);
        CHECK(answer[42 + 236 + 6] == (type == 1 ? 2 : 5) && answer.back() == 255);
        CHECK(answer.size() == 14u + answer[16] * 256u + answer[17]);
    }

    int16_t dbm = 0;
    uint32_t mbps = 0;
    FirmwareTotals totals{};
    CHECK(station.radio.read_rssi(dbm) && dbm == -48 && station.radio.read_rate(mbps) && mbps == 144);
    station.run(10);
    CHECK(station.radio.read_totals(totals) && totals.tx == 4 && totals.beacons > 90 && totals.beacons < 110);
    CHECK(!station.radio.set_cur_etheraddr(station.own)); // Not during a link.
    CHECK(station.radio.disconnect() && station.radio.station() == State::Idle && !station.radio.read_rssi(dbm));
}

void test_personal(Station &station, const char *name, unsigned expected_bssid) {
    CHECK(station.join(name, sim::kPassword));
    CHECK(station.bss.bssid[5] == expected_bssid); // The stronger one.
    CHECK(station.settle(State::Connected, 5) < 1.5);
    station.exchange();
    // Two new group keys, and broadcasts before, between and after them.
    station.received.clear();
    station.run(75);
    CHECK(station.group_messages >= 2 && sim::read_faults(station.device).rekeys == 2);
    CHECK(station.received.size() >= 12);
    station.exchange();
    const auto faults = sim::read_faults(station.device);
    CHECK(!faults.undecryptable && !faults.bad_mics && !faults.dropped);

    // The simulation notices a wrong key: nothing comes back any more.
    const uint8_t wrong[16]{1};
    station.received.clear();
    CHECK(station.radio.set_ccmp_key(true, 0, wrong, nullptr));
    CHECK(station.radio.send_data(view(station.arp())) == RadioLink::Tx::Sent);
    station.run(0.02);
    CHECK(station.received.empty() && sim::read_faults(station.device).undecryptable == 1);
    CHECK(station.radio.disconnect());
    station.group_messages = 0;
}

void test_hidden(Station &station) {
    const JoinScan listen{nullptr, 0, false}, ask{nullptr, 0, true};
    NetworkSearch search;
    search.scans = &listen;
    search.scan_count = 1;
    CHECK(!station.join("Malum Hidden", sim::kPassword, search));
    search.scans = &ask;
    CHECK(station.join("Malum Hidden", sim::kPassword, search));
    station.settle(State::Connected, 5);
    station.exchange();
}

void test_failures(Station &station) {
    CHECK(!station.join("Malum Nowhere", nullptr));

    // The access point says nothing about a wrong WPA2 password, asks four times and gives up.
    CHECK(station.join("Malum WPA2", "not the password"));
    const double wpa2 = station.settle(State::Failed, 10);
    CHECK(wpa2 > 2 && wpa2 < 5);
    CHECK(station.radio.last_disconnect_reason() == 15 && station.radio.last_disconnect_deauth());
    CHECK(sim::read_faults(station.device).bad_mics >= 4);

    CHECK(station.join("Malum WPA3", "not the password"));
    station.settle(State::Failed, 10);
    CHECK(station.radio.last_disconnect_reason() == 15);

    CHECK(station.join("Malum Silent", sim::kPassword));
    const double silent = station.settle(State::Failed, 10);
    CHECK(silent > 2.5 && silent < 4 && station.radio.last_disconnect_reason() == 1);

    CHECK(station.join("Malum Full", nullptr));
    CHECK(station.settle(State::Failed, 10) < 0.2 && !station.radio.last_disconnect_deauth());

    CHECK(station.join("Malum Vanishing", sim::kPassword));
    station.settle(State::Connected, 5);
    station.exchange();
    const double gone = station.settle(State::Failed, 20);
    CHECK(gone > 9 && gone < 12);
    CHECK(!station.join("Malum Vanishing", sim::kPassword)); // Out of range for a while.
    station.run(15);
    CHECK(station.join("Malum Vanishing", sim::kPassword));
    station.settle(State::Connected, 5);

    // The radio breaks. It works again after stop() and start(), and joins.
    CHECK(station.join("Malum Breaking", nullptr));
    station.settle(State::Connected, 5);
    const uint64_t began = clock_ns;
    while (station.pass())
        CHECK(clock_ns - began < 10 * kSecond);
    CHECK(!station.radio.service() && !station.radio.join({sim::text("Malum Open"), {}, station.bss, true, false, false}));
    station.device.stop();
    CHECK(station.start() && station.radio.station() == State::Idle);
    CHECK(station.join("Malum Open", nullptr));
    station.settle(State::Connected, 5);
    station.exchange();
}

void test_pressure(Station &station) {
    // A full radio says so and loses nothing that it took.
    CHECK(station.join("Malum Open", nullptr));
    station.settle(State::Connected, 5);
    station.received.clear();
    unsigned sent = 0;
    while (station.radio.send_data(view(station.arp())) == RadioLink::Tx::Sent)
        CHECK(++sent < 1000);
    CHECK(sent >= 32 && station.radio.send_data(view(station.arp())) == RadioLink::Tx::Blocked);
    station.run(0.1);
    CHECK(station.received.size() == sent && !sim::read_faults(station.device).dropped);
}

} // namespace

extern "C" {
void malum_darwin_iolog_tramp(const char *format, const uint64_t *args, size_t count) {
    uint64_t a[6]{};
    std::copy_n(args, std::min<size_t>(count, 6), a);
    if (std::getenv("VERBOSE")) std::printf(format, a[0], a[1], a[2], a[3], a[4], a[5]);
}
void kpi_IOSleep(uint32_t ms) { clock_ns += ms * 1000000ull; }
void kpi_clock_get_uptime(uint64_t *time) { *time = clock_ns += 1000; }
void kpi_absolutetime_to_nanoseconds(uint64_t time, uint64_t *ns) { *ns = time; }
void *kpi_IOMallocData(size_t bytes) { return std::malloc(bytes); }
void kpi_IOFreeData(void *memory, size_t) { std::free(memory); }
void kpi_read_random(void *out, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; ++i) {
        random_state = random_state * 6364136223846793005ull + 1442695040888963407ull;
        static_cast<uint8_t *>(out)[i] = static_cast<uint8_t>(random_state >> 56);
    }
}
}

int main() {
    test_known_answers();
    auto *radio = sim::make_radio();
    CHECK(radio);
    Station station(*radio);
    test_scan(station);
    test_open(station);
    test_personal(station, "Malum WPA2", 2);
    test_personal(station, "Malum WPA3", 4);
    test_hidden(station);
    test_failures(station);
    test_pressure(station);
    std::printf("PASS: simulated radio, %.0f simulated seconds\n", static_cast<double>(clock_ns) / kSecond);
}
