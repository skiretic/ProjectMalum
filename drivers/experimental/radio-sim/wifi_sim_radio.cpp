// SPDX-License-Identifier: MIT
#include "wifi_sim_radio.hpp"

#include "vma2_kpi.hpp"

inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}

namespace malum::wifi_native::sim {

const Network kNetworks[]{
    {"Malum Open", nullptr, Security::Open, Trait::None, {2, 0x51, 0x4d, 0, 0, 1}, 0x1001, -48, 0},
    {"Malum WPA2", kPassword, Security::Wpa2, Trait::None, {2, 0x51, 0x4d, 0, 0, 2}, 0xe02a, -52, 30},
    {"Malum WPA2", kPassword, Security::Wpa2, Trait::None, {2, 0x51, 0x4d, 0, 0, 3}, 0x1006, -71, 30},
    {"Malum WPA3", kPassword, Security::Wpa3, Trait::None, {2, 0x51, 0x4d, 0, 0, 4}, 0xe09b, -55, 30},
    {"Malum Hidden", kPassword, Security::Wpa2, Trait::Hidden, {2, 0x51, 0x4d, 0, 0, 5}, 0x1006, -60, 0},
    {"Malum Vanishing", kPassword, Security::Wpa2, Trait::Vanishes, {2, 0x51, 0x4d, 0, 0, 6}, 0x100b, -78, 0},
    {"Malum Silent", kPassword, Security::Wpa2, Trait::Silent, {2, 0x51, 0x4d, 0, 0, 7}, 0x100b, -86, 0},
    {"Malum Full", nullptr, Security::Open, Trait::Full, {2, 0x51, 0x4d, 0, 0, 8}, 0x1001, -66, 0},
    {"Malum Breaking", nullptr, Security::Open, Trait::BreaksRadio, {2, 0x51, 0x4d, 0, 0, 9}, 0x1001, -67, 0},
};
const unsigned kNetworkCount = sizeof(kNetworks) / sizeof(kNetworks[0]);

const Network *find_network(ByteView name) noexcept {
    for (unsigned i = 0; i < kNetworkCount; ++i) {
        const auto own = text(kNetworks[i].name);
        if (own.count == name.count && same_bytes(own.bytes, name.bytes, own.count)) return &kNetworks[i];
    }
    return nullptr;
}

namespace {

constexpr RadioIdentity kIdentity{
    "MalumSimulatedWiFiController", "MalumSimulatedWiFiInterface", "SimulatedWiFi",
    "SimulatedWiFiFaults",          "Malum simulated radio",       "None"};

constexpr unsigned kActiveDwellMs = 30, kPassiveDwellMs = 110;
constexpr unsigned kAuthenticationMs = 20, kEapolMs = 20, kDataMs = 1;
constexpr uint64_t kAnswerUs = 3000000;     // A silent access point: three requests, a second apart.
constexpr uint64_t kBeaconLossUs = 3000000; // About 30 beacons in a row.
constexpr uint64_t kSaeUs = 10000000;
constexpr unsigned kBeaconUs = 102400;
constexpr int16_t kNoise = -95;
constexpr uint8_t kQuarterDbm = 4 * 17;

struct ChannelRange {
    uint8_t first, last, step;
    uint16_t flags;
};
using namespace native;
constexpr ChannelRange kRanges[]{
    {1, 11, 1, kChannel20Mhz | kChannel2Ghz | kChannelActive},
    {12, 13, 1, kChannel20Mhz | kChannel2Ghz}, // Not in the US.
    {36, 48, 4, kChannel20Mhz | kChannel5Ghz | kChannelActive},
    {52, 64, 4, kChannel20Mhz | kChannel5Ghz | kChannelDfs},
    {100, 144, 4, kChannel20Mhz | kChannel5Ghz | kChannelDfs},
    {149, 165, 4, kChannel20Mhz | kChannel5Ghz | kChannelActive},
};

class SimLink final : public RadioLink {
  public:
    void start(const RadioEvents &events) noexcept {
        events_ = events;
        mem_copy(own_, kOwnAddress, sizeof(own_));
        broken_ = false;
        powered_ = true;
    }
    void stop() noexcept { (void)disconnect(); }
    Faults faults() const noexcept { return {ap_.undecryptable(), ap_.bad_mics(), dropped_, ap_.rekeys()}; }

    Station station() const noexcept override { return station_; }
    const uint8_t *bssid() const noexcept override { return bssid_; }
    uint16_t last_disconnect_reason() const noexcept override { return reason_; }
    bool last_disconnect_deauth() const noexcept override { return deauth_; }
    bool service() noexcept override;
    unsigned frames_received() const noexcept override { return frames_; }

    bool scan(ScanReport report, void *context, ScanCompletion *completion,
              const ScanTarget *target) noexcept override;
    void read_channels(FirmwareScanChannels &channels) noexcept override;
    bool set_country(const char country[3]) noexcept override {
        mem_copy(country_, country, 3);
        return true;
    }

    bool join(const JoinParameters &request) noexcept override;
    bool disconnect() noexcept override;
    ByteView last_assoc_rsn() const noexcept override { return {rsn_, asked_rsn_bytes_}; }
    unsigned association_rsn(uint8_t *rsn, uint8_t *rsnxe, unsigned &rsnxe_bytes) noexcept override;
    bool send_sae(ByteView frame, const StationBss &bss) noexcept override;
    bool finish_sae(const uint8_t *pmkid) noexcept override;
    void abandon(uint16_t reason) noexcept override {
        if (station_ == Station::Joining) fail(reason, false);
    }
    bool firmware_sae_pwe() const noexcept override { return true; }

    bool set_ccmp_key(bool pairwise, unsigned index, const uint8_t *key,
                      const uint8_t *rsc) noexcept override;
    bool clear_keys() noexcept override {
        erase_secret(keys_, sizeof(keys_));
        return true;
    }
    bool authorize() noexcept override;
    Tx send_data(ByteView packet) noexcept override;

    bool read_rssi(int16_t &dbm) noexcept override;
    bool read_noise(int16_t &dbm) noexcept override {
        dbm = kNoise;
        return powered_;
    }
    bool read_rate(uint32_t &mbps) noexcept override;
    bool read_rate_details(RateDetails &rate) noexcept override;
    bool read_tx_power(uint8_t &quarter_dbm) noexcept override {
        quarter_dbm = kQuarterDbm;
        return powered_;
    }
    bool read_totals(FirmwareTotals &totals) noexcept override;
    bool set_radio_power(bool on) noexcept override {
        if (!on) (void)disconnect();
        powered_ = on;
        return true;
    }
    bool set_cur_etheraddr(const uint8_t mac[6]) noexcept override {
        if (station_ != Station::Idle || !unicast_bssid(mac)) return false;
        mem_copy(own_, mac, sizeof(own_));
        return true;
    }

  private:
    // What the join waits for.
    enum class Wait : uint8_t { None, Begin, Sae, Response };
    static constexpr unsigned kPairwiseKey = 6, kKeys = 7; // Group keys 0 to 5 come first.
    struct Key {
        bool valid;
        uint8_t bytes[16];
        uint64_t number; // The last one received.
    };
    struct AirFrame {
        bool used, to_station;
        FrameKind kind;
        bool has_key;
        FrameKey key;
        uint8_t key_bytes[16];
        uint64_t due_us, order;
        uint16_t bytes;
        uint8_t data[kStationFrameMax];
    };
    static constexpr unsigned kAir = 48;

    bool put(bool to_station, FrameKind kind, ByteView data, const FrameKey &key, unsigned delay_ms) noexcept;
    static void from_ap(void *context, FrameKind kind, ByteView data, const FrameKey &key,
                        unsigned delay_ms) noexcept {
        (void)static_cast<SimLink *>(context)->put(true, kind, data, key, delay_ms);
    }
    void run_air(uint64_t now) noexcept;
    void hear(AirFrame &frame, uint64_t now) noexcept;
    void transmit(AirFrame &frame, uint64_t now) noexcept;
    void run_join(uint64_t now) noexcept;
    void associate(const uint8_t *pmkid, uint64_t now) noexcept;
    void fail(uint16_t reason, bool deauthenticated) noexcept {
        reason_ = reason;
        deauth_ = deauthenticated;
        station_ = Station::Failed;
        wait_ = Wait::None;
    }
    bool in_range(const Network &network, uint64_t now) const noexcept {
        return powered_ && !(network.trait == Trait::Vanishes && now < gone_until_us_);
    }
    bool linked() const noexcept { return station_ == Station::Associated || station_ == Station::Connected; }
    bool wide() const noexcept { return network_ && ((network_->chanspec >> 11) & 7) == 4; }

    RadioEvents events_{};
    AccessPoint ap_;
    const Network *network_ = nullptr;
    Station station_ = Station::Idle;
    Wait wait_ = Wait::None;
    bool powered_ = true, broken_ = false, sae_ = false, deauth_ = false;
    uint16_t reason_ = 0;
    uint8_t own_[6]{}, bssid_[6]{};
    char country_[4]{'U', 'S', 0, 0};
    uint64_t wait_until_us_ = 0, linked_us_ = 0, gone_until_us_ = 0;
    uint8_t rsn_[kRsnIeMax]{};
    unsigned asked_rsn_bytes_ = 0, rsn_bytes_ = 0; // As passed to join(), and with the PMKID.
    Key keys_[kKeys]{};
    unsigned frames_ = 0, dropped_ = 0;
    FirmwareTotals totals_{};
    uint64_t order_ = 0;
    AirFrame air_[kAir]{};
};

bool SimLink::put(bool to_station, FrameKind kind, ByteView data, const FrameKey &key,
                  unsigned delay_ms) noexcept {
    if (data.count > sizeof(AirFrame::data)) return false;
    for (auto &frame : air_) {
        if (frame.used) continue;
        frame.used = true;
        frame.to_station = to_station;
        frame.kind = kind;
        frame.key = key;
        frame.has_key = key.bytes != nullptr;
        if (key.bytes) mem_copy(frame.key_bytes, key.bytes, sizeof(frame.key_bytes));
        frame.key.bytes = nullptr;
        frame.due_us = now_usec() + delay_ms * 1000ull;
        frame.order = ++order_;
        frame.bytes = static_cast<uint16_t>(data.count);
        mem_copy(frame.data, data.bytes, data.count);
        return true;
    }
    if (to_station) ++dropped_;
    return false;
}

void SimLink::hear(AirFrame &frame, uint64_t now) noexcept {
    const ByteView data{frame.data, frame.bytes};
    switch (frame.kind) {
    case FrameKind::Authentication:
        if (wait_ == Wait::Sae) events_.authentication(events_.context, Authentication::Frame, data);
        return;
    case FrameKind::AssociationResponse:
        if (wait_ != Wait::Response) return;
        if (load_le16(frame.data)) {
            klog("[MALUM-WIFI-SIM] association refused, status %u\n", load_le16(frame.data));
            fail(1, false);
            return;
        }
        wait_ = Wait::None;
        linked_us_ = now;
        station_ = network_->security == Security::Open ? Station::Connected : Station::Associated;
        return;
    case FrameKind::Deauthentication:
        if (station_ != Station::Idle && station_ != Station::Failed) fail(load_le16(frame.data), true);
        return;
    case FrameKind::Data:
        break;
    }
    if (!linked()) return;
    if (frame.has_key) {
        auto &key = keys_[frame.key.group ? frame.key.index % 4u : kPairwiseKey];
        if (!key.valid || !same_bytes(key.bytes, frame.key_bytes, sizeof(key.bytes)) ||
            (frame.key.group && frame.key.number <= key.number)) {
            ++dropped_;
            return;
        }
        if (frame.key.group) key.number = frame.key.number;
    }
    if (station_ != Station::Connected && !eapol_frame(data)) {
        ++dropped_;
        return;
    }
    ++frames_;
    events_.received(events_.context, data);
}

void SimLink::transmit(AirFrame &frame, uint64_t now) noexcept {
    const bool answers = network_ && network_->trait != Trait::Silent && in_range(*network_, now);
    if (frame.kind == FrameKind::Authentication) {
        if (answers) ap_.authentication({frame.data, frame.bytes});
        return;
    }
    FrameKey key{};
    if (keys_[kPairwiseKey].valid) key.bytes = keys_[kPairwiseKey].bytes;
    ++totals_.tx;
    if (answers)
        ap_.receive({frame.data, frame.bytes}, key, now);
    else
        ++totals_.tx_fail;
}

// Everything whose time has come, in the order of the times.
void SimLink::run_air(uint64_t now) noexcept {
    for (unsigned count = 0; count < 32; ++count) {
        AirFrame *next = nullptr;
        for (auto &frame : air_)
            if (frame.used && frame.due_us <= now &&
                (!next || frame.due_us < next->due_us ||
                 (frame.due_us == next->due_us && frame.order < next->order)))
                next = &frame;
        if (!next) return;
        if (next->to_station) {
            if (network_ && in_range(*network_, now)) hear(*next, now);
        } else {
            transmit(*next, now);
        }
        next->used = false;
    }
}

void SimLink::associate(const uint8_t *pmkid, uint64_t now) noexcept {
    uint8_t ies[kRsnIeMax + kRsnxeMax];
    mem_copy(ies, rsn_, rsn_bytes_);
    const auto rsnxe = sae_ ? rsnx_element(Security::Wpa3) : ByteView{};
    mem_copy(ies + rsn_bytes_, rsnxe.bytes, rsnxe.count);
    wait_ = Wait::Response;
    wait_until_us_ = now + kAnswerUs;
    if (network_->trait != Trait::Silent && in_range(*network_, now))
        ap_.associate({ies, rsn_bytes_ + rsnxe.count}, pmkid, now);
}

void SimLink::run_join(uint64_t now) noexcept {
    if (wait_ == Wait::None || now < wait_until_us_) return;
    if (wait_ != Wait::Begin) {
        klog("[MALUM-WIFI-SIM] no answer from %04x\n", mac_tag(bssid_));
        fail(1, false);
    } else if (sae_) {
        wait_ = Wait::Sae;
        wait_until_us_ = now + kSaeUs;
        events_.authentication(events_.context, Authentication::Begin, {});
    } else {
        associate(nullptr, now);
    }
}

bool SimLink::service() noexcept {
    if (broken_) return false;
    const uint64_t now = now_usec();
    run_join(now);
    run_air(now);
    if (!linked()) return true;
    const uint64_t age = now - linked_us_;
    if (network_->trait == Trait::BreaksRadio && age >= kBreakAfterUs) {
        klog("[MALUM-WIFI-SIM] the radio breaks now\n");
        broken_ = true;
        return false;
    }
    if (network_->trait == Trait::Vanishes && age >= kVanishAfterUs) {
        if (in_range(*network_, now)) gone_until_us_ = linked_us_ + kVanishAfterUs + kGoneUs;
        if (age >= kVanishAfterUs + kBeaconLossUs) {
            klog("[MALUM-WIFI-SIM] no beacons from %04x any more\n", mac_tag(bssid_));
            ap_.end();
            fail(1, false);
        }
        return true;
    }
    ap_.tick(now);
    return true;
}

void SimLink::read_channels(FirmwareScanChannels &channels) noexcept {
    channels.count = 0;
    mem_copy(channels.country, country_, sizeof(channels.country));
    const bool us = country_[0] == 'U' && country_[1] == 'S';
    for (const auto &range : kRanges) {
        if (us && range.first == 12) continue;
        for (unsigned channel = range.first; channel <= range.last; channel += range.step)
            channels.entries[channels.count++] = {primary_scan_chanspec(channel, range.flags), range.flags};
    }
}

bool SimLink::scan(ScanReport report, void *context, ScanCompletion *completion,
                   const ScanTarget *target) noexcept {
    ScanCompletion result{};
    if (completion) *completion = result;
    if (broken_ || !powered_ || station_ == Station::Joining) return false;
    FirmwareScanChannels allowed;
    read_channels(allowed);
    ++events_.counters->scans;
    const uint64_t began = now_usec();
    const bool listed = target && target->channel_count;
    const unsigned count = listed ? target->channel_count : allowed.count;
    for (unsigned at = 0; at < count && !result.stopped; ++at) {
        const uint16_t channel = listed ? target->channels[at] : allowed.entries[at].chanspec;
        unsigned known = 0;
        while (known < allowed.count && allowed.entries[known].chanspec != channel)
            ++known;
        if (known == allowed.count) continue;
        const bool ask = target && target->active && (allowed.entries[known].flags & kChannelActive);
        const uint64_t until = now_usec() + (ask ? kActiveDwellMs : kPassiveDwellMs) * 1000ull;
        while (now_usec() < until && !result.stopped) {
            if (!service()) return false;
            if (!events_.during_scan)
                kpi_IOSleep(5);
            else if (!events_.during_scan(events_.context))
                result.stopped = true;
        }
        if (result.stopped) break;
        for (unsigned i = 0; i < kNetworkCount; ++i) {
            const auto &network = kNetworks[i];
            StationBss place;
            place.chanspec = network.chanspec;
            if (station_join_chanspec(place) != channel || !in_range(network, now_usec())) continue;
            bool named = network.trait != Trait::Hidden;
            for (unsigned s = 0; ask && s < target->ssid_count; ++s)
                named |= find_network(target->ssids[s]) == &network;
            uint8_t ies[kBeaconMax];
            const ByteView elements{ies, beacon_elements(network, named, ies)};
            ScanBss bss{};
            mem_copy(bss.bssid, network.bssid, sizeof(bss.bssid));
            bss.chanspec = network.chanspec;
            bss.control_channel = static_cast<uint8_t>(channel);
            bss.rssi = network.rssi;
            bss.phy_noise = kNoise;
            bss.snr = static_cast<int16_t>(network.rssi - kNoise);
            bss.rssi_on_channel = true;
            bss.beacon_interval = 100;
            bss.capability = network.security == Security::Open ? 0x0401 : 0x0411;
            bss.ssid = named ? text(network.name) : ByteView{};
            bss.information_elements = elements;
            if (report) report(context, bss);
        }
    }
    const uint64_t took = (now_usec() - began) / 1000;
    if (took > events_.counters->longest_scan_ms) events_.counters->longest_scan_ms = took;
    if (result.stopped) ++events_.counters->scans_stopped;
    result.received = !result.stopped;
    if (completion) *completion = result;
    return result.received;
}

bool SimLink::join(const JoinParameters &request) noexcept {
    if (broken_ || !powered_) return false;
    (void)disconnect();
    const Network *found = nullptr;
    for (unsigned i = 0; i < kNetworkCount; ++i)
        if (same_bytes(kNetworks[i].bssid, request.bss.bssid, 6)) found = &kNetworks[i];
    if (!found || request.rsn.count > sizeof(rsn_)) return false;
    const auto name = text(found->name);
    const Security security = request.open ? Security::Open : request.sae ? Security::Wpa3 : Security::Wpa2;
    if (name.count != request.ssid.count || !same_bytes(name.bytes, request.ssid.bytes, name.count) ||
        security != found->security || (security != Security::Open && !request.rsn.count))
        return false;
    network_ = found;
    sae_ = request.sae;
    mem_copy(rsn_, request.rsn.bytes, request.rsn.count);
    asked_rsn_bytes_ = rsn_bytes_ = static_cast<unsigned>(request.rsn.count);
    mem_copy(bssid_, found->bssid, sizeof(bssid_));
    ap_.begin(*found, own_, kpi_read_random, from_ap, this);
    ++events_.counters->join_tries;
    station_ = Station::Joining;
    wait_ = Wait::Begin;
    wait_until_us_ = now_usec() + kAuthenticationMs * 1000ull;
    return true;
}

bool SimLink::disconnect() noexcept {
    ap_.end();
    (void)clear_keys();
    for (auto &frame : air_)
        frame.used = false;
    station_ = Station::Idle;
    wait_ = Wait::None;
    network_ = nullptr;
    asked_rsn_bytes_ = rsn_bytes_ = 0;
    mem_zero(bssid_, sizeof(bssid_));
    return true;
}

unsigned SimLink::association_rsn(uint8_t *rsn, uint8_t *rsnxe, unsigned &rsnxe_bytes) noexcept {
    const auto extension = sae_ ? rsnx_element(Security::Wpa3) : ByteView{};
    mem_copy(rsn, rsn_, rsn_bytes_);
    mem_copy(rsnxe, extension.bytes, extension.count);
    rsnxe_bytes = static_cast<unsigned>(extension.count);
    return rsn_bytes_;
}

bool SimLink::send_sae(ByteView frame, const StationBss &) noexcept {
    return wait_ == Wait::Sae && put(false, FrameKind::Authentication, frame, {}, 1);
}

bool SimLink::finish_sae(const uint8_t *pmkid) noexcept {
    if (wait_ != Wait::Sae || !pmkid) return false;
    // The request names the PMKID: a list of one after the capabilities, in front of the group management cipher.
    const unsigned pairs = 10u + 4u * load_le16(rsn_ + 8);
    if (rsn_bytes_ < pairs + 2) return false;
    const unsigned list = pairs + 2u + 4u * load_le16(rsn_ + pairs) + 2u;
    const bool empty_list = rsn_bytes_ >= list + 2 && !load_le16(rsn_ + list);
    if ((empty_list || rsn_bytes_ == list) && rsn_bytes_ + 18 <= sizeof(rsn_)) {
        const unsigned rest = empty_list ? rsn_bytes_ - list - 2 : 0;
        uint8_t tail[8];
        if (rest > sizeof(tail)) return false;
        mem_copy(tail, rsn_ + list + 2, rest);
        store_le16(rsn_ + list, 1);
        mem_copy(rsn_ + list + 2, pmkid, 16);
        mem_copy(rsn_ + list + 18, tail, rest);
        rsn_bytes_ = list + 18 + rest;
        rsn_[1] = static_cast<uint8_t>(rsn_bytes_ - 2);
    }
    associate(pmkid, now_usec());
    return true;
}

bool SimLink::set_ccmp_key(bool pairwise, unsigned index, const uint8_t *bytes, const uint8_t *rsc) noexcept {
    if (!linked() || (pairwise ? index != 0 : index >= kPairwiseKey)) return false;
    auto &key = keys_[pairwise ? kPairwiseKey : index];
    erase_secret(&key, sizeof(key));
    if (!bytes) return true;
    mem_copy(key.bytes, bytes, sizeof(key.bytes));
    for (unsigned i = 6; rsc && i--;)
        key.number = key.number << 8 | rsc[i];
    key.valid = true;
    return true;
}

bool SimLink::authorize() noexcept {
    if (!linked()) return false;
    if (network_->security != Security::Open) {
        bool group = false;
        for (unsigned i = 0; i < 4; ++i)
            group |= keys_[i].valid;
        if (!group || !keys_[kPairwiseKey].valid) return false;
        if (sae_ && !keys_[4].valid && !keys_[5].valid) return false; // For broadcast management frames.
    }
    station_ = Station::Connected;
    return true;
}

RadioLink::Tx SimLink::send_data(ByteView packet) noexcept {
    if (packet.count < 14 || packet.count > kStationFrameMax) return Tx::Failed;
    const bool eapol = eapol_frame(packet);
    if (broken_ || !(station_ == Station::Connected || (eapol && station_ == Station::Associated)))
        return Tx::Failed;
    // The last places are for what the access point sends.
    unsigned used = 0;
    for (const auto &frame : air_)
        used += frame.used;
    if (used >= kAir - 8) return Tx::Blocked;
    return put(false, FrameKind::Data, packet, {}, eapol ? kEapolMs : kDataMs) ? Tx::Sent : Tx::Blocked;
}

bool SimLink::read_rssi(int16_t &dbm) noexcept {
    if (!linked()) return false;
    dbm = network_->rssi;
    return true;
}

bool SimLink::read_rate(uint32_t &mbps) noexcept {
    if (!linked()) return false;
    mbps = wide() ? 867 : 144;
    return true;
}

bool SimLink::read_rate_details(RateDetails &rate) noexcept {
    if (!linked()) return false;
    rate = wide() ? RateDetails{9, 2, 80, 400, true} : RateDetails{15, 2, 20, 400, false};
    return true;
}

bool SimLink::read_totals(FirmwareTotals &totals) noexcept {
    if (!linked()) return false;
    const uint64_t now = now_usec();
    const uint64_t heard = in_range(*network_, now) ? now - linked_us_ : kVanishAfterUs;
    totals = totals_;
    totals.beacons = static_cast<uint32_t>(heard / kBeaconUs);
    return true;
}

class SimRadio final : public RadioDevice {
  public:
    explicit SimRadio(unsigned failures) noexcept : failures_(failures) {}
    const RadioIdentity &identity() const noexcept override { return kIdentity; }
    RadioLink &link() noexcept override { return link_; }
    bool start(const RadioEvents &events, uint8_t (&address)[6]) noexcept override {
        mem_copy(address, kOwnAddress, sizeof(address));
        if (failures_) return --failures_, false;
        link_.start(events);
        return true;
    }
    bool can_try_again() const noexcept override { return true; }
    void stop() noexcept override { link_.stop(); }
    void dispose() noexcept override {
        this->~SimRadio();
        kpi_IOFreeData(this, sizeof(*this));
    }
    bool rest(Pace pace, bool) noexcept override {
        kpi_IOSleep(pace == Pace::Active || pace == Pace::Linked ? 1 : pace == Pace::Idle ? 10 : 20);
        return true;
    }
    void wake() noexcept override {}
    void board_power(uint8_t (&quarter_dbm)[2]) noexcept override {
        quarter_dbm[0] = quarter_dbm[1] = kQuarterDbm;
    }
    Faults faults() const noexcept { return link_.faults(); }

  private:
    SimLink link_;
    unsigned failures_;
};

} // namespace

RadioDevice *make_radio(unsigned failures) noexcept {
    void *memory = kpi_IOMallocData(sizeof(SimRadio));
    return memory ? new (memory) SimRadio(failures) : nullptr;
}

Faults read_faults(RadioDevice &radio) noexcept {
    return static_cast<SimRadio &>(radio).faults();
}

} // namespace malum::wifi_native::sim
