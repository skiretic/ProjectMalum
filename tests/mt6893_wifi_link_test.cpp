// SPDX-License-Identifier: MIT
/* The MT6893's connection code between the driver's own join and handshake code above it and, below it, a model of the
 * chip, its firmware and the air, with the simulated access points of wifi_sim_ap.cpp at the other end. */
#include <functional>

#include "mt6893_air.hpp"
#include "mt6893_radio_files_model.hpp"
#include "mt6893_wifi_station_device.hpp"

/* Its main() becomes another function, which has to return something. */
#define main() sim_driver_main()
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"
#pragma clang diagnostic ignored "-Wunused-function"
#include "wifi_sim_driver.cpp"
#pragma clang diagnostic pop
#undef main


#include <csignal>
#include <functional>
#include <memory>
#include <map>
#include <random>

namespace {
namespace mw = malum::mt6893_wifi;
using model::Buffer;
using sim::FrameKey;
using sim::FrameKind;
using sim::Network;
using sim::Trait;

/* The firmware and what surrounds it. */
struct AirChip : model::ColdChip {
    std::function<void()> while_loading;
    /* What a test may set. */
    bool ethernet = false, shuffle = false, come_back = false, refuses_channel = false, never_ready = false, no_beacons = false, mute = false;
    bool radar = false, filters = false, switches = false, unheard = false; /* filters: beacons pass only in a scan */
    /* What a test may look at. */
    sim::AccessPoint ap;
    const Network *net = nullptr;
    unsigned ready_ms = 3;
    unsigned scans = 0, managements = 0, undecryptable = 0, sa_answers = 0, deauthenticated = 0, probes = 0, sent_plain = 0;
    std::vector<Buffer> requests; /* bodies of association requests */

    std::multimap<uint64_t, std::function<void()>> later;
    std::mt19937_64 random{1};
    struct Key {
        bool valid = false;
        uint8_t index = 0, bytes[16] = {};
    };
    Key keys[8];
    bool recorded = false, associated = false, bss = false, connected = false, granted = false;
    std::set<uint8_t> heard_on; /* channels */
    uint8_t channel = 0, token = 0, send_status = 0, scan_now = 0;
    bool reports = true;
    uint16_t interval = 100;
    uint32_t sequence = 4000, group_sequence = 0;
    uint64_t number = 0, linked_us = 0, gone_until = 0, next_beacon = 0;
    std::vector<std::pair<uint8_t, uint8_t>> listen_only; /* first and count, 5 GHz */

    void after(unsigned ms, std::function<void()> what) { later.emplace(now + ms * 1000ull, std::move(what)); }
    bool in_range(const Network &n) const { return !(n.trait == Trait::Vanishes && now < gone_until); }
    /* The network of channel 36 on channel 52, where radars are. */
    uint8_t moved(const Network &n) const { return radar && (n.chanspec >> 11 & 7) == 4 && (n.chanspec & 0xFF) == 42 ? 16 : 0; }
    uint8_t primary(const Network &n) const {
        StationBss b;
        b.chanspec = n.chanspec;
        return static_cast<uint8_t>(station_join_chanspec(b) + moved(n));
    }
    static uint8_t strength(const Network &n) { return static_cast<uint8_t>((n.rssi + 110) * 2); }
    bool must_listen(uint8_t ch) const {
        for (const auto &[first, count] : listen_only)
            if (ch >= first && ch < first + count * (first > 14 ? 4 : 1)) return true;
        return false;
    }

    Buffer management(uint8_t kind, const uint8_t *from, const Buffer &body, const uint8_t *to = sim::kOwnAddress) {
        Buffer f(24);
        f[0] = kind;
        std::memcpy(&f[4], to, 6);
        std::memcpy(&f[10], from, 6);
        std::memcpy(&f[16], from, 6);
        f.insert(f.end(), body.begin(), body.end());
        return f;
    }
    Buffer beacon_body(const Network &n, bool named, bool probe) {
        uint8_t ies[sim::kBeaconMax];
        const unsigned count = sim::beacon_elements(n, named, ies);
        Buffer b(12);
        b[8] = 100;
        b[10] = n.security == Security::Open ? 0x01 : 0x11, b[11] = 4;
        if (const uint8_t by = moved(n))
            for (unsigned i = 0; i + 1 < count; i += 2 + ies[i + 1]) {
                if (ies[i] == 3 || ies[i] == 61) ies[i + 2] += by;
                if (ies[i] == 192) ies[i + 3] += by;
            }
        b.insert(b.end(), ies, ies + count);
        if (switches) b.insert(b.end(), {37, 3, 1, 100, 5});
        if (!probe) b.insert(b.end(), {5, 4, 0, 2, 0, 0});
        b.insert(b.end(), {221, 24, 0, 0x50, 0xF2, 2, 1, 1, 0, 0, 3, 0xA4, 0, 0, 0x27, 0xA4, 0, 0, 0x42, 0x43, 94, 0, 0x62, 0x32, 47, 0});
        return b;
    }
    void hear(const Network &n, const Buffer &frame, bool authentic = false) {
        Buffer b = air(primary(n), strength(n), frame);
        if (authentic) model::put32(b, 4, mw::le32(&b[4]) | 4u << 16);
        data.push_back(b);
    }

    void on_time() override {
        ColdChip::on_time();
        while (!later.empty() && later.begin()->first <= now) {
            const auto what = std::move(later.begin()->second);
            later.erase(later.begin());
            what();
        }
        if (now >= next_beacon) {
            next_beacon = now + 102400;
            for (unsigned i = 0; i < sim::kNetworkCount; ++i) {
                const Network &n = sim::kNetworks[i];
                const bool tuned = filters ? false : connected ? net == &n && !no_beacons : granted && channel == primary(n);
                if (!tuned || !in_range(n)) continue;
                hear(n, management(0x80, n.bssid, beacon_body(n, n.trait != Trait::Hidden, false), model::kAll));
                heard_on.insert(primary(n));
            }
        }
        while (!sending.empty()) {
            transmit(1);
            deliver(sent.back().first, sent.back().second);
        }
        if (!associated || !net) return;
        if (net->trait == Trait::BreaksRadio && now - linked_us > sim::kBreakAfterUs) {
            associated = false;
            events.push_back(event(0xF0, 0, Buffer(16, 'x')));
        }
        if (net->trait == Trait::Vanishes && now - linked_us > sim::kVanishAfterUs && in_range(*net))
            gone_until = linked_us + sim::kVanishAfterUs + sim::kGoneUs;
        if (in_range(*net)) ap.tick(now);
    }

    void report_sent(uint8_t report) {
        if (!reports) return;
        Buffer e(92);
        const uint8_t status = net && in_range(*net) ? send_status : 3;
        e[0] = report, e[1] = status, e[4] = 5, e[5] = 1, e[8] = 3;
        model::put32(e, 28, status ? 1u << 16 : 0);
        events.push_back(event(0x0F, 0, e));
    }

    /* A data frame leaves. */
    void deliver(const Buffer &head, const Buffer &frame) {
        const uint32_t word1 = mw::le32(&head[4]), word3 = mw::le32(&head[12]);
        if ((word1 & 0x3FF) != 5 || !associated) wrong("data for nobody", word1 & 0x3FF);
        const ByteView view{frame.data(), frame.size()};
        FrameKey key{};
        if (word3 & 2) {
            if (!keys[5].valid) return wrong("encrypted without a key", 5);
            key.bytes = keys[5].bytes;
        } else if (net->security != Security::Open) {
            if (!eapol_frame(view)) wrong("data without encryption", 0);
            ++sent_plain;
        }
        if (eapol_frame(view) && !(mw::le32(&head[8]) >> 31)) wrong("handshake at a high rate", 0);
        if (const uint8_t report = head[20]) after(1, [=, this] { report_sent(report); });
        if (in_range(*net) && net->trait != Trait::Silent) ap.receive(view, key, now);
    }

    static void from_ap(void *self, FrameKind kind, ByteView v, const FrameKey &key, unsigned ms) {
        auto &chip = *static_cast<AirChip *>(self);
        const Buffer body(v.bytes, v.bytes + v.count);
        FrameKey k = key;
        Buffer bytes(16);
        if (key.bytes) std::memcpy(bytes.data(), key.bytes, 16);
        /* Numbers are given in the order of sending, the order on the air may differ. */
        model::Air a;
        const bool group = kind == FrameKind::Data && (body[0] & 1);
        a.encrypted = key.bytes;
        a.ethernet = chip.ethernet;
        a.source = nullptr;
        if (kind == FrameKind::Data) {
            a.sequence = (group ? chip.group_sequence : chip.sequence)++ & 0xFFF;
            a.qos = !group;
            a.number = group ? key.number : ++chip.number;
        }
        const unsigned late = chip.shuffle && chip.connected && !group ? static_cast<unsigned>(chip.random() % 6) : 0;
        chip.after(ms + late, [=, &chip]() mutable {
            if (!chip.net || !chip.in_range(*chip.net) || chip.mute) return;
            const Network &n = *chip.net;
            if (kind == FrameKind::Authentication) return chip.hear(n, chip.management(0xB0, n.bssid, body));
            if (kind == FrameKind::Deauthentication)
                return chip.hear(n, chip.management(0xC0, n.bssid, body), n.security == Security::Wpa3 && chip.keys[5].valid);
            if (kind == FrameKind::AssociationResponse) {
                Buffer r{0x11, 4, body[0], body[1], 1, 0xC0};
                if (chip.come_back) {
                    chip.come_back = false;
                    r[2] = 30;
                    r.insert(r.end(), {56, 5, 3, 0xE8, 3, 0, 0});
                } else {
                    const Buffer e = chip.beacon_body(n, true, true);
                    r.insert(r.end(), e.begin() + 12, e.end());
                }
                return chip.hear(n, chip.management(0x10, n.bssid, r));
            }
            a.sender = n.bssid;
            a.receiver = group ? model::kAll : sim::kOwnAddress;
            a.source = &body[6];
            if (a.encrypted) {
                a.key = group ? k.index : 0;
                const Key &have = group ? chip.keys[6 + (k.index & 1)] : chip.keys[5];
                if (!have.valid || have.index != a.key || std::memcmp(have.bytes, bytes.data(), 16)) {
                    ++chip.undecryptable;
                    return;
                }
            } else {
                a.mismatch = chip.keys[5].valid;
            }
            Buffer content = body;
            if (!a.ethernet) content = model::llc(static_cast<uint16_t>(body[12] << 8 | body[13]), Buffer(body.begin() + 14, body.end()));
            chip.data.push_back(model::received(a, content));
        });
    }

    void forget() {
        for (Key &k : keys) k = {};
        recorded = associated = bss = connected = granted = false;
        heard_on.clear();
        number = 0;
        ap.end();
        net = nullptr;
    }

    void command(const Buffer &c) override {
        if (regs[malum::mt6893_connsys::kWifiReady] != 3) { /* the loader */
            if (while_loading) while_loading();
            return ColdChip::command(c);
        }
        if ((mw::le32(&c[4]) >> 16 & 3) == 2) return management_sent(c);
        const uint8_t *p = c.data() + 64;
        const size_t n = c.size() - 64;
        switch (c[36]) {
        case 0x0F:
            if (p[2]) {
                listen_only.clear();
                for (int i = 0; i < 6; ++i)
                    if (p[4 + i * 8 + 4]) listen_only.push_back({p[4 + i * 8 + 3], p[4 + i * 8 + 4]});
            }
            return ColdChip::command(c);
        case 0x11:
            if (!p[1]) forget();
            if (std::memcmp(p + 4, sim::kOwnAddress, 6)) wrong("BSS with another address", 0x11);
            return ColdChip::command(c);
        case 0x03: return scan(p, n);
        case 0x1C:
            if (n != 24 || !active) wrong("channel request", 0x1C);
            if (p[2]) return void(granted = false);
            channel = p[3], token = p[1];
            for (const bool other : {true, false}) /* one for somebody else first */
                after(other ? 2 : 5, [=, this] {
                    const uint8_t t = static_cast<uint8_t>(token + other);
                    if (!other && !refuses_channel) granted = true;
                    events.push_back(event(0x10, 0, {0, t, static_cast<uint8_t>(refuses_channel), channel, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
                });
            return;
        case 0x13: {
            if (n != 200 || p[0] || p[1] != 0x41 || p[54] != 5 || p[12]) wrong("station record", 0x13);
            if (p[20] == 0) {
                net = nullptr;
                for (unsigned i = 0; i < sim::kNetworkCount; ++i)
                    if (!std::memcmp(sim::kNetworks[i].bssid, p + 2, 6)) net = &sim::kNetworks[i];
                if (!net || !granted || channel != primary(*net)) return wrong("station on another channel", 0x13);
                recorded = true;
                ap.begin(*net, sim::kOwnAddress, kpi_read_random, from_ap, this);
            } else {
                if (p[20] != 2 || !recorded || p[8] != 1 || !mw::le16(p + 14) || !p[51]) wrong("association without a station", 0x13);
                const bool wide = (net->chanspec >> 11 & 7) == 4;
                if (p[13] != (wide ? 0x38 : 0x13) || p[21] != 3 || (wide && mw::le16(p + 60) != 0xFFFA)) wrong("capabilities", p[13]);
                if (never_ready) return;
                after(ready_ms, [this, peer = Buffer(p + 2, p + 8)] {
                    associated = true;
                    linked_us = now;
                    Buffer e = peer;
                    e.push_back(0), e.push_back(0);
                    events.push_back(event(0x0C, 0, e));
                });
            }
            return;
        }
        case 0x12: {
            if (n != 116 || !net || std::memcmp(p + 36, net->bssid, 6) || p[3] != sim::text(net->name).count) return wrong("BSS info", 0x12);
            const bool wide = (net->chanspec >> 11 & 7) == 4;
            if (p[70] != primary(*net) || p[83] != wide || (wide && p[84] != (net->chanspec & 0xFF) + moved(*net))) wrong("BSS channel", p[70]);
            if (p[53] != (net->security == Security::Open ? 0 : net->security == Security::Wpa2 ? 7 : 11)) wrong("BSS protection", p[53]);
            bss = p[1] == 0;
            return;
        }
        case 0x1D:
            if (n != 44 || mw::le16(p) != 15 || mw::le16(p + 30) != 3 || mw::le16(p + 34) != 47) wrong("WMM", 0x1D);
            return;
        case 0x16:
            if (n != 12 || p[1] != 2 || p[2] != 1 || p[4] != 100 || !bss) wrong("connected", 0x16);
            connected = true;
            events.push_back(event(0x0A, 0, {0, 1, 0x02, 0x10, 0, 0, static_cast<uint8_t>(sequence << 4), static_cast<uint8_t>((sequence & 0xFFF) >> 4)}));
            return;
        case 0x17: return;
        case 0x14: return forget_station();
        case 0x07: {
            if (n != 64 || !recorded || p[13] != 16) return wrong("key", 0x07);
            const bool pair = p[2];
            const uint8_t entry = p[14];
            if (pair ? entry != 5 || p[11] != 4 || p[12] : p[11] == 6 ? entry != 0 || p[12] != 3 : entry != 6 + (p[12] & 1))
                wrong("key entry", entry);
            if (std::memcmp(p + 4, net->bssid, 6)) wrong("key for somebody else", entry);
            keys[entry] = {p[0] != 0, p[12], {}};
            std::memcpy(keys[entry].bytes, p + 16, 16);
            return;
        }
        case 0x81:
            if (associated)
                events.push_back(event(0x02, c[39], {static_cast<uint8_t>(net->rssi), 90, 0x20, 1, 5, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
            return;
        case 0x85: {
            if (n != 28) wrong("statistics", 0x85);
            if (!associated) return;
            Buffer e(108);
            e[4] = 1;
            std::memcpy(&e[12], net->bssid, 6);
            model::put32(e, 28, static_cast<uint32_t>(sent.size()));
            events.push_back(event(0x21, c[39], e));
            return;
        }
        default: ColdChip::command(c);
        }
    }
    void forget_station() {
        for (Key &k : keys)
            if (k.valid) wrong("keys left behind", 0x14);
        const bool stay = granted;
        forget();
        granted = stay;
    }

    void scan(const uint8_t *p, size_t n) {
        if (n != 1188 || !active || scanning || p[158] != 4) return wrong("scan", 3);
        if (!p[2] && !listens_long(p)) return wrong("listens too short", 3);
        std::vector<uint8_t> channels;
        for (int i = 0; i < p[159]; ++i) channels.push_back(p[161 + i * 2]);
        for (int i = 0; i < p[826]; ++i) channels.push_back(p[831 + i * 2]);
        std::set<std::string> names;
        for (int i = 0; i < p[4]; ++i) names.emplace(reinterpret_cast<const char *>(p + 12 + i * 36), mw::le32(p + 8 + i * 36));
        for (int i = 0; i < p[827]; ++i) names.emplace(reinterpret_cast<const char *>(p + 900 + i * 36), mw::le32(p + 896 + i * 36));
        const bool ask = p[2];
        ++scans;
        scanning = true;
        const uint8_t mine = scan_now = p[0];
        scan_ends = UINT64_MAX;
        unsigned ms = 0;
        for (const uint8_t ch : channels) {
            if (ask && must_listen(ch)) wrong("asks where it may only listen", ch);
            ms += ask ? 30 : 110;
            for (unsigned i = 0; i < sim::kNetworkCount; ++i) {
                const Network &w = sim::kNetworks[i];
                if (primary(w) != ch) continue;
                after(ms - 5, [=, this, &w] {
                    if (!scanning || scan_now != mine || !in_range(w)) return;
                    if (unheard) return;
                    if (!ask) heard_on.insert(ch);
                    const bool named = w.trait != Trait::Hidden || names.count(w.name);
                    hear(w, management(ask ? 0x50 : 0x80, w.bssid, beacon_body(w, named, ask), ask ? sim::kOwnAddress : model::kAll));
                });
            }
        }
        after(ms, [this, s = p[0]] {
            if (!scanning || scan_now != s) return;
            scanning = false;
            events.push_back(event(0x0D, 0, {s, 0, 0, 0}));
        });
    }

    void management_sent(const Buffer &c) {
        ++managements;
        const uint32_t word0 = mw::le32(&c[0]), word1 = mw::le32(&c[4]), word2 = mw::le32(&c[8]);
        if ((word0 & 0xFFFF) != c.size() || (word0 >> 23 & 3) != 2 || (word1 & 0x3FF) != 5 || !(word2 >> 31) || !(word1 >> 31))
            return wrong("management descriptor", 0);
        if (!recorded || !net) return wrong("management frame without a station", 0);
        if (!granted && !connected) wrong("management frame off its channel", channel);
        if (must_listen(primary(*net)) && !heard_on.count(primary(*net))) wrong("sends where nobody was heard", channel);
        const Buffer f(c.begin() + 32, c.end());
        if (std::memcmp(&f[4], net->bssid, 6) || std::memcmp(&f[10], sim::kOwnAddress, 6)) return wrong("addresses", 0);
        after(1, [=, this, report = c[20]] { report_sent(report); });
        if (!in_range(*net)) return;
        const Buffer body(f.begin() + 24, f.end());
        const bool silent = net->trait == Trait::Silent;
        switch (f[0]) {
        case 0xB0:
            if (silent) return;
            if (body[0] == 3) return ap.authentication({body.data(), body.size()});
            from_ap(this, FrameKind::Authentication, view(::Bytes{0, 0, 2, 0, 0, 0}), {}, 2);
            return;
        case 0x00: {
            requests.push_back(body);
            if (silent) return;
            const ByteView ies{body.data() + 4, body.size() - 4};
            if (!valid_ies(ies)) return wrong("association request", 0);
            const auto name = find_ie(ies, 0), rsn = find_ie(ies, 48), rsnxe = find_ie(ies, 244);
            if (name.count != sim::text(net->name).count + 2 || !find_ie(ies, 1).count || !find_ie(ies, 45).count) wrong("association request", 1);
            Buffer both(rsn.bytes, rsn.bytes + rsn.count);
            both.insert(both.end(), rsnxe.bytes, rsnxe.bytes + rsnxe.count);
            uint8_t pmkid[16];
            const bool named = net->security == Security::Wpa3 && rsn.count >= 44;
            if (named) std::memcpy(pmkid, rsn.bytes + 24, 16); /* one cipher, one method, one PMKID */
            ap.associate({both.data(), both.size()}, named ? pmkid : nullptr, now);
            return;
        }
        case 0xC0: ++deauthenticated; return ap.end();
        case 0x40:
            ++probes;
            if (!silent && !mute) hear(*net, management(0x50, net->bssid, beacon_body(*net, true, true)));
            return;
        case 0xD0:
            if (!(mw::le32(&c[12]) & 2) || !(f[1] & 0x40) || body[0] != 8 || body[1] != 1) wrong("action frame", body[0]);
            ++sa_answers;
            return;
        default: wrong("management frame", f[0]);
        }
    }
};

/* As mt6893_wifi_radio.cpp: every start is a cold one. */
class AirRadio final : public RadioDevice {
  public:
    std::unique_ptr<AirChip> chip = std::make_unique<AirChip>();
    Buffer package_ = [] { /* the address is the one in the device's data */
        auto files = model::good_files();
        for (auto &[kind, bytes] : files)
            if (kind == malum::mt6893_radio::File::WifiData) std::copy_n(sim::kOwnAddress, 6, &bytes[4]);
        return model::package(files);
    }();
    malum::mt6893_radio::Package files_;
    mw::WifiFiles wifi_;
    malum::mt6893_connsys::Power<AirChip> power_{*chip};
    std::unique_ptr<mw::StationDevice<AirChip>> device_ = std::make_unique<mw::StationDevice<AirChip>>(*chip, power_);

    AirRadio() {
        CHECK(files_.open({package_.data(), static_cast<uint32_t>(package_.size())}) && !wifi_.open(files_));
        chip->patch = wifi_.patch;
        chip->expected.assign(wifi_.main.regions, wifi_.main.regions + wifi_.main.count);
        chip->roms = {wifi_.mcu_rom, wifi_.rom};
        chip->capability = model::Chip::default_capability();
        chip->left_by_linux();
        CHECK(malum::mt6893_connsys::switch_off_linux(*chip, power_) && chip->all_off());
    }
    const RadioIdentity &identity() const noexcept override { std::abort(); }
    RadioLink &link() noexcept override { return device_->link(); }
    bool start(const RadioEvents &events, uint8_t (&address)[6]) noexcept override {
        chip->now = std::max(chip->now, clock_ns / 1000);
        const bool ok = device_->start(wifi_, events, address);
        clock_ns = chip->now * 1000;
        CHECK(!ok || !std::memcmp(address, sim::kOwnAddress, 6));
        return ok;
    }
    void stop() noexcept override {
        chip->forget();
        chip->later.clear();
        chip->scanning = false;
        CHECK(device_->stop() && chip->all_off());
        chip->active = false;
    }
    void dispose() noexcept override { stop(); }
    bool rest(Pace, bool) noexcept override {
        chip->now = std::max(chip->now, clock_ns / 1000);
        chip->ms(1);
        clock_ns = chip->now * 1000;
        return true;
    }
    void wake() noexcept override {}
};

struct Found {
    std::multiset<std::string> names;
    std::set<unsigned> channels;
    std::map<unsigned, ScanBss> by_id;
    static void add(void *context, const ScanBss &b) {
        auto &all = *static_cast<Found *>(context);
        all.names.emplace(reinterpret_cast<const char *>(b.ssid.bytes), b.ssid.count);
        all.channels.insert(b.control_channel);
        all.by_id[b.bssid[5]] = b;
        CHECK(valid_ies(b.information_elements));
    }
};

void link_scan(Station &s, AirChip &chip) {
    Found found;
    ScanCompletion done{};
    CHECK(s.radio.scan(Found::add, &found, &done, nullptr) && done.received && !done.stopped);
    CHECK(found.names.size() == sim::kNetworkCount && found.names.count("") == 1);
    CHECK((found.channels == std::set<unsigned>{1, 6, 11, 36, 149}));
    for (unsigned i = 0; i < sim::kNetworkCount; ++i) {
        const ScanBss &b = found.by_id[sim::kNetworks[i].bssid[5]];
        CHECK(b.chanspec == sim::kNetworks[i].chanspec && b.rssi == sim::kNetworks[i].rssi && b.rssi_on_channel && b.beacon_interval == 100);
    }
    found = {};
    const uint16_t channels[] = {0x1006, 0xD024};
    ByteView names[10];
    for (ByteView &n : names) n = sim::text("somebody else");
    names[9] = sim::text("Malum Hidden");
    const ScanTarget target{true, channels, 2, names, 10};
    CHECK(s.radio.scan(Found::add, &found, &done, &target));
    CHECK((found.names == std::multiset<std::string>{"Malum Hidden", "Malum WPA2", "Malum WPA2"}));
    s.stop_scan = true;
    CHECK(!s.radio.scan(Found::add, &found, &done, nullptr) && done.stopped && !chip.scanning);
    s.stop_scan = false;
    CHECK(s.radio.set_radio_power(false) && !s.radio.scan(Found::add, &found, &done, nullptr) && s.radio.set_radio_power(true));
    FirmwareScanChannels world, de;
    s.radio.read_channels(world);
    CHECK(s.radio.set_country("DE"));
    s.radio.read_channels(de);
    CHECK(world.count == 38 && de.count == 13 + 4 + 4 + 11 + 5 && de.country[0] == 'D' && !chip.bad);
}

void link_open(Station &s, AirChip &chip) {
    CHECK(s.join("Malum Open", nullptr));
    CHECK(s.radio.send_data(view(s.arp())) == RadioLink::Tx::Failed);
    CHECK(s.settle(State::Connected, 2) < 0.2);
    s.run(0.01);
    CHECK(!chip.granted); /* the channel is given back */
    s.exchange();
    s.run(5);
    s.exchange();
    int16_t dbm = 0;
    uint32_t mbps = 0;
    FirmwareTotals totals{};
    CHECK(s.radio.read_rssi(dbm) && dbm == -48 && s.radio.read_rate(mbps) && mbps == 144);
    CHECK(s.radio.read_totals(totals) && totals.tx >= 1 && totals.beacons > 40 && totals.beacons < 60);
    CHECK(!s.radio.set_cur_etheraddr(s.own));
    CHECK(s.radio.disconnect() && s.radio.station() == State::Idle && chip.deauthenticated == 1 && !chip.active && !chip.bad);
}

/* The steps of a join in the log, in this order; and nothing in it that names the network or us. */
void link_log(Station &s, AirChip &chip) {
    const auto has = [&](const char *line) { return chip.text.find(line) != std::string::npos; };
    const auto joined = [&](const char *name, std::vector<const char *> wanted) {
        chip.text.clear();
        CHECK(s.join(name, sim::kPassword));
        s.settle(State::Connected, 5);
        s.run(0.2);
        s.exchange();
        s.exchange();
        size_t at = 0;
        for (const char *const line : wanted) {
            at = chip.text.find(line, at);
            if (at == std::string::npos) std::fprintf(stderr, "missing: %s\n", line);
            CHECK(at != std::string::npos);
            ++at;
        }
        for (const char *const once : {"granted", "data may flow", "first data frame given", "first data frame: send status 0", "first data frame received for us"})
            CHECK(has(once) && chip.text.find(once) == chip.text.rfind(once));
        CHECK(!has(name) && !has(sim::kPassword));
        for (const char *const form : {"%02x%02x%02x", "%02x:%02x:%02x"}) {
            char address[16];
            std::snprintf(address, sizeof(address), form, sim::kOwnAddress[3], sim::kOwnAddress[4], sim::kOwnAddress[5]);
            CHECK(!has(address));
        }
    };
    joined("Malum Open", {"granted", "authentication given", "authentication: send status 0, 1 tries", "authentication answer, method 0, step 2, status 0",
                          "association request given", "association answer, status 0", "its beacon: elements 0000002b 20002000 ", "WMM 1, 11n 1, 11ac 0", "its answer: elements ", "associated with", "first data frame given"});
    CHECK(has("the firmware watches the beacons, every 100, DTIM 2"));
    CHECK(!has("handshake") && !has("no report"));
    joined("Malum WPA2", {"authentication answer", "association answer, status 0", "handshake frame received", "handshake frame out", "handshake frame: send status 0",
                          "handshake frame received", "pairwise key 0", "group key", "data may flow"});
    /* The end tells the counts; frames that repeat themselves do not fill the log. */
    chip.text.clear();
    Bytes key(99);
    key[0] = 2, key[1] = 3, key[3] = 95, key[4] = 2, key[6] = 8;
    for (int i = 0; i < 100; ++i) {
        CHECK(s.radio.send_data(view(s.frame(0x888E, key))) == RadioLink::Tx::Sent);
        s.run(0.002);
    }
    CHECK(has("join: ") && std::count(chip.text.begin(), chip.text.end(), '\n') <= 32);
    CHECK(s.radio.disconnect() && has("counts: "));
    /* Not acknowledged, and nothing known about it, are two things. */
    for (const bool reports : {true, false}) {
        chip.text.clear();
        chip.send_status = 3, chip.reports = reports;
        CHECK(s.join("Malum Silent", sim::kPassword));
        s.settle(State::Failed, 10);
        CHECK(has("authentication: send status 3, 1 tries") == reports && has("hardware says 0x10000") == reports);
        CHECK(has("authentication: no report") == !reports && !has("authentication answer"));
        CHECK(has("counts: ") && has("join ended"));
    }
    chip.send_status = 0, chip.reports = true;
    CHECK(s.radio.disconnect() && !chip.bad);
}

/* Two joins with everything between, with frames in the wrong order, and two new group keys. */
void link_personal(Station &s, AirChip &chip, const char *name) {
    for (const bool ethernet : {false, true}) {
        chip.ethernet = ethernet;
        chip.shuffle = true;
        s.group_messages = 0;
        CHECK(s.join(name, sim::kPassword));
        s.settle(State::Associated, 5);
        CHECK(s.radio.send_data(view(s.arp())) == RadioLink::Tx::Failed && !s.radio.authorize());
        CHECK(s.settle(State::Connected, 5) < 2);
        s.run(0.2);
        CHECK(!chip.granted);
        s.exchange();
        s.received.clear();
        for (int burst = 0; burst < 5; ++burst) { /* no more on the way than the window holds */
            for (int i = 0; i < 60; ++i) CHECK(s.radio.send_data(view(s.arp())) == RadioLink::Tx::Sent);
            s.run(0.03);
        }
        const auto arps = std::count_if(s.received.begin(), s.received.end(), [&](const auto &f) { return !std::memcmp(f.data(), s.own, 6); });
        CHECK(arps == 300);
        s.run(75);
        CHECK(s.group_messages >= 2 && chip.ap.rekeys() == 2);
        s.exchange();
        CHECK(!chip.undecryptable && !chip.ap.undecryptable() && !chip.ap.bad_mics() && !chip.bad);
        /* The pairwise handshake is never encrypted, the one for group keys is. */
        for (const uint8_t pairwise : {uint8_t{8}, uint8_t{0}}) {
            Bytes key(99);
            key[0] = 2, key[1] = 3, key[3] = 95, key[4] = 2, key[5] = 3, key[6] = pairwise;
            CHECK(s.radio.send_data(view(s.frame(0x888E, key))) == RadioLink::Tx::Sent);
            chip.ms(1);
            CHECK((chip.sent.back().first[12] & 2) == (pairwise ? 0 : 2));
        }
        const uint8_t wrong[16]{1};
        s.received.clear();
        CHECK(s.radio.set_ccmp_key(true, 0, wrong, nullptr) && s.radio.send_data(view(s.arp())) == RadioLink::Tx::Sent);
        s.run(0.02);
        CHECK(s.received.empty());
        CHECK(s.radio.disconnect() && !chip.bad);
        chip.undecryptable = 0;
    }
    chip.shuffle = false;
}

void acknowledgements() {
    Buffer e(92);
    const auto ok = [&] { return mw::acknowledged({e.data(), static_cast<uint32_t>(e.size())}); };
    CHECK(!ok()); /* not one of ours */
    e[0] = 9;
    CHECK(ok());
    e[8] = 2, model::put32(e, 28, 0x9C004000); /* seen on the device */
    CHECK(ok());
    for (const unsigned bit : {16u, 17u, 18u}) {
        model::put32(e, 28, 1u << bit);
        CHECK(!ok());
    }
    model::put32(e, 28, 0), e[1] = 3;
    CHECK(!ok());
    e[1] = 0, e.resize(8);
    CHECK(!ok());
}

void link_failures(Station &s, AirRadio &radio) {
    AirChip &chip = *radio.chip;
    CHECK(!s.join("Malum Nowhere", nullptr));
    CHECK(s.join("Malum WPA2", "not the password"));
    const double wrong = s.settle(State::Failed, 10);
    CHECK(wrong > 2 && wrong < 5 && s.radio.last_disconnect_reason() == 15 && s.radio.last_disconnect_deauth());
    CHECK(s.join("Malum WPA3", "not the password"));
    s.settle(State::Failed, 10);
    CHECK(s.radio.last_disconnect_reason() == 15);
    CHECK(s.join("Malum Silent", sim::kPassword));
    CHECK(s.settle(State::Failed, 10) < 2.5);
    const size_t before = chip.requests.size();
    CHECK(s.join("Malum Full", nullptr));
    CHECK(s.settle(State::Failed, 10) < 0.5 && !s.radio.last_disconnect_deauth() && chip.requests.size() == before + 1);

    chip.come_back = true;
    CHECK(s.join("Malum Open", nullptr));
    CHECK(s.settle(State::Connected, 3) > 1.02 && chip.requests.size() == before + 3);
    chip.refuses_channel = true;
    CHECK(s.join("Malum Open", nullptr));
    CHECK(s.settle(State::Failed, 3) < 0.2);
    chip.refuses_channel = false;
    chip.never_ready = true;
    CHECK(s.join("Malum Open", nullptr));
    CHECK(s.settle(State::Failed, 3) < 1);
    chip.never_ready = false;

    CHECK(s.join("Malum Vanishing", sim::kPassword));
    s.settle(State::Connected, 5);
    s.exchange();
    const double gone = s.settle(State::Failed, 20);
    CHECK(gone > 16 && gone < 20); /* it leaves after 8 s */
    CHECK(!s.join("Malum Vanishing", sim::kPassword));
    s.run(15);
    CHECK(s.join("Malum Vanishing", sim::kPassword));
    s.settle(State::Connected, 5);

    /* A firmware that keeps the beacons to itself: asked now and then, and the totals are not made up. */
    chip.no_beacons = true;
    CHECK(s.join("Malum Open", nullptr));
    s.settle(State::Connected, 5);
    const unsigned probes = chip.probes;
    s.run(20);
    FirmwareTotals totals{};
    CHECK(s.radio.station() == State::Connected && chip.probes > probes + 3 && !s.radio.read_totals(totals));
    /* Nor any answer, and nobody sends anything: the acknowledgements say that the access point is there. */
    chip.mute = true;
    s.run(300);
    CHECK(s.radio.station() == State::Connected);
    chip.mute = false;
    s.exchange();
    /* A scan hears beacons again. They must not pass for the usual ones: macOS would count from them. */
    for (int i = 0; i < 6; ++i) {
        Found found;
        ScanCompletion done{};
        const Network &n = *chip.net;
        for (unsigned k = 0; k < 5; ++k)
            chip.after(20 + k * 3, [&] { chip.hear(n, chip.management(0x80, n.bssid, chip.beacon_body(n, true, false), model::kAll)); });
        CHECK(s.radio.scan(Found::add, &found, &done, nullptr) && !found.names.empty());
        s.run(0.5);
        CHECK(!s.radio.read_totals(totals));
    }
    chip.mute = true;
    s.run(4);
    /* Neither acknowledgements nor answers: gone, but not after one bad moment. */
    chip.send_status = 3;
    s.run(8);
    CHECK(s.radio.station() == State::Connected);
    chip.send_status = 0;
    s.run(5);
    CHECK(s.radio.station() == State::Connected);
    chip.reports = false; /* nothing is known about any frame */
    const double silent = s.settle(State::Failed, 20);
    CHECK(silent > 7 && silent < 12 && s.radio.last_disconnect_reason() == 1);
    chip.reports = true, chip.mute = false;
    chip.no_beacons = false;

    CHECK(s.join("Malum Breaking", nullptr));
    s.settle(State::Connected, 5);
    const uint64_t began = clock_ns;
    while (s.pass()) CHECK(clock_ns - began < 10 * kSecond);
    CHECK(!s.radio.service() && s.radio.send_data(view(s.arp())) == RadioLink::Tx::Failed);
    s.device.stop();
    CHECK(s.start() && s.radio.station() == State::Idle);
    CHECK(s.join("Malum Open", nullptr));
    s.settle(State::Connected, 5);
    s.exchange();
    /* Commands that nobody fetches. */
    chip.fetches = false;
    const uint64_t stuck = clock_ns;
    while (s.pass()) CHECK(clock_ns - stuck < 6 * kSecond);
    chip.fetches = true;
    s.device.stop();
    CHECK(s.start() && !chip.bad);
    /* A frame whose buffer never comes back. */
    CHECK(s.join("Malum Open", nullptr));
    s.settle(State::Connected, 5);
    chip.returns_tokens = false;
    CHECK(s.radio.send_data(view(s.arp())) == RadioLink::Tx::Sent);
    const uint64_t lost = clock_ns;
    while (s.pass()) CHECK(clock_ns - lost < 7 * kSecond);
    chip.returns_tokens = true;
    s.device.stop();
    CHECK(s.start() && !chip.bad);
    /* Without a country 5 GHz is only for listening until the access point has been heard. */
    CHECK(s.radio.set_country("XX") && s.join("Malum WPA2", sim::kPassword));
    s.settle(State::Connected, 5);
    s.exchange();
    CHECK(s.radio.set_country("DE") && !chip.bad);
    /* Message 1 comes before the firmware has the station: kept, not asked for again after 100 ms. The rest is kKeyDelayUs. */
    chip.ready_ms = 40;
    CHECK(s.join("Malum WPA2", sim::kPassword));
    s.settle(State::Associated, 5);
    const double handshake = s.settle(State::Connected, 5);

    CHECK(handshake < 0.2);
    chip.ready_ms = 3;
}

/* A channel with radars: nothing is sent before a beacon was heard, nor to find out whether the access point is there. */
void link_radar(Station &s, AirChip &chip) {
    const auto has = [&](const char *line) { return chip.text.find(line) != std::string::npos; };
    CHECK(s.radio.disconnect());
    chip.radar = true;
    for (const bool filters : {false, true}) {
        chip.filters = filters;
        chip.text.clear();
        CHECK(s.join("Malum WPA2", sim::kPassword));
        CHECK(s.settle(State::Connected, 5) < 1.5 && has("its beacon was heard") && has("channel 52, 80 MHz, 802.11ac"));
        s.exchange();
        const unsigned probes = chip.probes, scans = chip.scans;
        s.run(60);
        s.exchange();
        CHECK(s.radio.station() == State::Connected && chip.probes == probes);
        CHECK(filters ? chip.scans > scans + 30 && chip.scans < scans + 70 : chip.scans == scans);
        Found found; /* a scan of macOS in the middle of a listening one */
        ScanCompletion done{};
        for (int i = 0; i < 20; ++i) {
            CHECK(s.radio.scan(Found::add, &found, &done, nullptr) && done.received);
            s.run(1.0 + i * 0.01);
        }
        /* The access point says that it leaves. */
        chip.switches = true;
        CHECK(s.settle(State::Failed, 3) < 1.5 && has("it changes its channel"));
        chip.switches = false;
        /* It is gone without a word. */
        CHECK(s.join("Malum WPA2", sim::kPassword));
        s.settle(State::Connected, 5);
        const unsigned left = chip.deauthenticated, asked = chip.probes;
        chip.mute = true, chip.filters = true, chip.send_status = 3, chip.unheard = true;
        const double gone = s.settle(State::Failed, 10);
        CHECK(gone > 2 && gone < 5 && has("no beacon on a radar channel"));
        CHECK(s.radio.disconnect() && chip.probes == asked && chip.deauthenticated == left);
        chip.mute = false, chip.send_status = 0;
        chip.unheard = false;
    }
    /* Known from a scan, but silent when we come. */
    CHECK(s.join("Malum WPA2", sim::kPassword));
    chip.unheard = true;
    const unsigned before = chip.managements;
    CHECK(s.settle(State::Failed, 5) < 2.5 && has("its beacon was not heard") && chip.managements == before);
    chip.unheard = false;
    CHECK(s.radio.disconnect());
    Found found;
    ScanCompletion done{};
    chip.filters = chip.radar = false;
    CHECK(s.radio.scan(Found::add, &found, &done, nullptr) && !chip.bad);
}

/* Frames that an attacker, or an access point with more plans than we have, could send into a WPA3 link. */
void link_management(Station &s, AirChip &chip) {
    CHECK(s.join("Malum WPA3", sim::kPassword));
    s.settle(State::Connected, 5);
    s.run(0.2);
    const Network &n = *chip.net;
    const uint8_t other[6] = {2, 9, 9, 9, 9, 9};
    chip.hear(n, chip.management(0xC0, n.bssid, {7, 0}));                         /* not encrypted */
    chip.hear(n, chip.management(0xA0, n.bssid, {7, 0}, model::kAll));            /* no valid MIC */
    chip.hear(n, chip.management(0xC0, other, {7, 0}), true);                     /* somebody else */
    chip.hear(n, chip.management(0xC0, n.bssid, {7, 0}, other), true);            /* for somebody else */
    chip.hear(n, chip.management(0xC0, n.bssid, {7}), true);                      /* too short */
    chip.hear(n, chip.management(0xD0, n.bssid, {8, 0, 0x34, 0x12}), true);       /* SA query */
    chip.hear(n, chip.management(0xD0, n.bssid, {8, 0, 0x34, 0x12}));             /* and a false one */
    const unsigned probes = chip.probes;
    s.run(0.3);
    chip.events.push_back(model::Chip::event(0x13, 0, {0, 0, 0, 0})); /* beacons lost, although there are some */
    s.run(0.2);
    CHECK(s.radio.station() == State::Connected && chip.sa_answers == 1 && chip.probes == probes);
    chip.hear(n, chip.management(0xC0, n.bssid, {7, 0}), true);
    s.run(0.01);
    CHECK(s.radio.station() == State::Failed && s.radio.last_disconnect_reason() == 7 && s.radio.last_disconnect_deauth());
    CHECK(s.join("Malum WPA2", sim::kPassword));
    s.settle(State::Connected, 5);
    chip.hear(*chip.net, chip.management(0xD0, chip.net->bssid, {0, 4, 37, 3, 0, 40, 3}));
    s.run(0.01);
    CHECK(s.radio.station() == State::Failed && !chip.bad);
}

/* Random events and frames in every state: nothing crashes, and the next join works. */
void link_storm(Station &s, AirChip &chip) {
    std::mt19937 random(11);
    const char *const names[] = {"Malum Open", "Malum WPA2", "Malum WPA3"};
    for (int round = 0; round < 60; ++round) {
        const char *const name = names[round % 3];
        CHECK(s.join(name, sim::kPassword));
        const unsigned steps = random() % 400;
        for (unsigned i = 0; i < steps && s.radio.station() != State::Failed; ++i) {
            Buffer junk(random() % 120);
            for (uint8_t &v : junk) v = static_cast<uint8_t>(random() % 4 ? random() % 8 : random());
            const uint8_t ids[] = {0x02, 0x0A, 0x0B, 0x0C, 0x0D, 0x0F, 0x10, 0x13, 0x21};
            if (random() % 3 == 0) chip.events.push_back(model::Chip::event(ids[random() % 9], 0, junk));
            const uint8_t kinds[] = {0x80, 0x50, 0xB0, 0x10, 0xD0};
            if (random() % 3 == 0 && chip.net) chip.hear(*chip.net, chip.management(kinds[random() % 5], chip.net->bssid, junk));
            CHECK(s.pass());
        }
        (void)s.radio.disconnect();
        s.run(0.05);
    }
    CHECK(s.join("Malum WPA3", sim::kPassword));
    s.settle(State::Connected, 5);
    s.run(0.2);
    s.exchange();
}

} // namespace

AirChip *shown = nullptr; /* its last messages, when a check fails */
std::string chip_tail() { return shown->text.substr(shown->text.size() - std::min<size_t>(shown->text.size(), 900)); }

int main() {
    auto radio = std::make_unique<AirRadio>();
    AirChip &chip = *radio->chip;
    shown = &chip;
    std::signal(SIGABRT, [](int) { std::fprintf(stderr, "%s", chip_tail().c_str()); });
    Station s(*radio);
    acknowledgements();
    link_scan(s, chip);
    link_open(s, chip);
    link_log(s, chip);
    link_personal(s, chip, "Malum WPA2");
    link_personal(s, chip, "Malum WPA3");
    link_failures(s, *radio);
    link_management(s, chip);
    link_radar(s, chip);
    CHECK(!chip.bad);
    link_storm(s, chip);
    CHECK(radio->device_->quiesce() && !(chip.regs[malum::mt6893_connsys::kDma0 + malum::mt6893_connsys::kDmaControl] & 0xF));
    s.device.stop();
    CHECK(radio->device_->quiesce() && !s.start() && chip.all_off()); /* no start after the end */
    AirRadio other; /* the end in the middle of a start: no claim that all is quiet */
    unsigned asked = 0;
    other.chip->while_loading = [&] {
        if (asked++ == 0) CHECK(!other.device_->quiesce());
    };
    uint8_t address[6];
    (void)other.start({}, address);
    CHECK(asked > 0 && !other.start({}, address));
    other.stop();
    std::printf("PASS: connections, %.0f simulated seconds\n", static_cast<double>(clock_ns) / kSecond);
}
