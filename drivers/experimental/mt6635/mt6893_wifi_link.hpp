// SPDX-License-Identifier: MIT
#pragma once
/* A connection to an access point over the MT6893's Wi-Fi: RadioLink for macOS's side of the driver.
 *
 * The firmware tunes, times, repeats, encrypts, picks rates and answers block acknowledgement requests. This is the rest:
 * mt6893_wifi_mac.hpp lists it. The commands and their order follow mt6893_wifi_station.hpp. Everything runs in the
 * worker's thread, and nothing waits for the firmware except scan() and the short farewell in disconnect(): what comes
 * later is collected by service().
 *
 * Sources of the firmware's layouts: mt6893_wifi_frames.hpp, mt6893_wifi_station.hpp. */

#include "mt6893_wifi_journal.hpp"
#include "mt6893_wifi_mac.hpp"
#include "mt6893_wifi_receive.hpp"
#include "mt6893_wifi_settings.hpp"
#include "mt6893_wifi_station.hpp"

namespace malum::mt6893_wifi {

template <class Bus> class Link final : public wifi_native::RadioLink {
  public:
    using ScanBss = wifi_native::ScanBss;
    using StationBss = wifi_native::StationBss;

    Link(Bus &bus, Mcu<Bus> &mcu) noexcept : bus_(bus), mcu_(mcu), sender_(bus, mcu.rings()), journal_(bus) {}

    /* The firmware runs and has its settings, all but the country's. */
    bool start(const wifi_native::RadioEvents &events, const uint8_t own[6]) noexcept {
        events_ = events;
        copy(own_, own, 6u);
        reset_state();
        dead_ = active_ = asserted_ = false;
        powered_ = true;
        command_us_ = bus_.now_us();
        sender_.reset();
        mcu_.listen({this, on_event, on_frame, on_sent});
        return send_country(mcu_, country_);
    }
    /* The radio is about to lose its power, or has lost it: no more commands. */
    void halt() noexcept {
        mcu_.listen({});
        reset_state();
        dead_ = true;
    }

    Station station() const noexcept override { return station_; }
    const uint8_t *bssid() const noexcept override { return peer_.bssid; }
    uint16_t last_disconnect_reason() const noexcept override { return reason_; }
    bool last_disconnect_deauth() const noexcept override { return deauthenticated_; }
    unsigned frames_received() const noexcept override { return frames_; }

    bool service() noexcept override {
        if (dead_) return false;
        (void)mcu_.service(32u);
        const uint64_t now = bus_.now_us();
        receiver_.tick(now);
        journal_.tick(now);
        watch_radio(now);
        if (dead_) return false;
        run_join(now);
        if (linked()) watch_link(now);
        return !dead_;
    }

    bool scan(wifi_native::ScanReport report, void *context, wifi_native::ScanCompletion *completion,
              const wifi_native::ScanTarget *target) noexcept override;
    void read_channels(wifi_native::native::FirmwareScanChannels &channels) noexcept override;
    bool set_country(const char country[3]) noexcept override {
        const Country next = country_rules(country);
        if (same(reinterpret_cast<const uint8_t *>(next.code),
                 reinterpret_cast<const uint8_t *>(country_.code), 2u))
            return true;
        if (dead_ || !send_country(mcu_, next)) return false;
        country_ = next;
        return true;
    }

    bool join(const wifi_native::JoinParameters &network) noexcept override;
    bool disconnect() noexcept override;
    ByteView last_assoc_rsn() const noexcept override { return {rsn_, asked_rsn_bytes_}; }
    unsigned association_rsn(uint8_t *rsn, uint8_t *rsnxe, unsigned &rsnxe_bytes) noexcept override {
        rsnxe_bytes = sae() && rsn_bytes_ != 0u ? sizeof(kRsnxe) : 0u;
        copy(rsn, rsn_, rsn_bytes_);
        copy(rsnxe, kRsnxe, rsnxe_bytes);
        return rsn_bytes_;
    }

    bool send_sae(ByteView frame, const StationBss &) noexcept override {
        return step_ == JoinStep::Authenticate && sae() && frame.count >= 6u &&
               send_management(0xB0u, {frame.bytes, static_cast<uint32_t>(frame.count)}, false);
    }
    bool finish_sae(const uint8_t *pmkid) noexcept override {
        if (step_ != JoinStep::Authenticate || !sae() || !pmkid || !add_pmkid(pmkid)) return false;
        begin_association(bus_.now_us());
        return true;
    }
    void abandon(uint16_t reason) noexcept override {
        if (station_ == Station::Joining) fail(reason, false, "given up");
    }
    bool firmware_sae_pwe() const noexcept override { return true; }

    bool set_ccmp_key(bool pairwise, unsigned index, const uint8_t *key,
                      const uint8_t *rsc) noexcept override;
    bool clear_keys() noexcept override {
        bool ok = true;
        for (unsigned i = 0u; i < kKeys; ++i)
            if (keys_[i]) ok = set_ccmp_key(i == kPairwise, i == kPairwise ? 0u : i, nullptr, nullptr) && ok;
        return ok;
    }
    bool authorize() noexcept override {
        if (!linked()) return false;
        const bool group = keys_[0] || keys_[1] || keys_[2] || keys_[3];
        if (how_ != Protection::Open && (!group || !keys_[kPairwise])) return false;
        if (sae() && !keys_[4] && !keys_[5]) return false; /* broadcast management frames need theirs */
        station_ = Station::Connected;
        journal_.line("[MT6893-CONNSYS] join: data may flow\n");
        leave_channel();
        return true;
    }

    Tx send_data(ByteView packet) noexcept override;

    bool read_rssi(int16_t &dbm) noexcept override {
        if (!linked() || dbm_ == 0) return false;
        dbm = dbm_;
        return true;
    }
    bool read_noise(int16_t &) noexcept override { return false; } /* the firmware does not tell */
    bool read_rate(uint32_t &mbps) noexcept override {
        if (!linked() || rate_ == 0u) return false;
        mbps = rate_ / 2u;
        return true;
    }
    bool read_rate_details(wifi_native::RateDetails &) noexcept override { return false; }
    bool read_tx_power(uint8_t &) noexcept override { return false; }
    bool read_totals(wifi_native::FirmwareTotals &totals) noexcept override {
        /* If the firmware keeps most beacons to itself, their number would look like a silent access point. */
        if (!linked() || !totals_known_ || !beacons_flow_) return false;
        totals = totals_;
        return true;
    }

    bool set_radio_power(bool on) noexcept override {
        if (dead_) return false;
        const bool ok = on || (disconnect() && set_active(false));
        powered_ = on;
        return ok;
    }
    bool set_cur_etheraddr(const uint8_t mac[6]) noexcept override {
        if (station_ != Station::Idle || !wifi_native::unicast_bssid(mac) || !set_active(false)) return false;
        copy(own_, mac, 6u);
        return true;
    }

    const ReceiveDrops &drops() const noexcept { return receiver_.drops(); }

  private:
    using Step = JoinStep;
    static constexpr unsigned kPairwise = 6u, kKeys = 7u, kKnown = 64u, kEarly = 4u;
    static constexpr uint32_t kGrantMs = 10000u;
    /* An access point is gone after kBeaconLossMs of silence and then so many questions, one a second, that it neither
     * answered nor acknowledged. While linked the firmware keeps its beacons, and maybe its answers, to itself: on the
     * device a quiet link looked dead after 4 s. */
    static constexpr unsigned kQuestions = 7u;
    static constexpr uint64_t kQuestionUs = 1000000u;
    /* On a radar channel nothing is sent to find that out: after kRadarQuietUs without a sign we listen for a beacon. */
    static constexpr unsigned kListenings = 3u;
    static constexpr uint64_t kRadarQuietUs = 1000000u, kListenLimitUs = 1000000u;
    static constexpr uint64_t kScanUs = 12000000u, kCommandUs = 2000000u, kPollUs = 1000000u;
    static constexpr uint8_t kRsnxe[3] = {244u, 1u, 0x20u}; /* SAE hash-to-element */
    static constexpr uint8_t kAll[6] = {255u, 255u, 255u, 255u, 255u, 255u};

    bool linked() const noexcept { return station_ == Station::Associated || station_ == Station::Connected; }
    bool sae() const noexcept { return how_ == Protection::Wpa3; }
    bool band5() const noexcept { return common_.channel.band == 2u; }

    void reset_state() noexcept {
        receiver_.end();
        station_ = Station::Idle;
        step_ = Step::Idle;
        for (bool &k : keys_)
            k = false;
        peer_ = {};
        common_ = {};
        asked_rsn_bytes_ = rsn_bytes_ = 0u;
        early_count_ = 0u;
        channel_ = said_connected_ = registered_ = beacons_flow_ = totals_known_ = false;
        association_ = 0u;
        dbm_ = 0;
        rate_ = 0u;
        probes_ = listened_ = 0u;
        journal_.forget();
    }
    /* Tells "never left" from "not answered" from "lost on the way up". Since the start of the radio, but for `refused`. */
    void log_counts() noexcept {
        const ReceiveCounts &c = mcu_.counts();
        const ReceiveDrops &d = receiver_.drops();
        MT6893_RADIO_LOG(
            bus_,
            "counts: %u events, %u frames, %u returns, %u bad, %u lost in the rings, %u on their way out; "
            "refused: %u bad, %u foreign, %u plain, %u replayed, %u twice, %u late, %u no room\n",
            c.events, c.frames, c.sent, c.bad, static_cast<unsigned>(mcu_.rings().rx_dropped()),
            sender_.pending(), d.bad, d.foreign, d.plain, d.replayed, d.twice, d.late, d.no_room);
    }

    template <uint32_t N> bool tell(Command id, const uint8_t (&payload)[N]) noexcept {
        if (dead_) return false;
        if (mcu_.send(id, true, {payload, N})) return true;
        MT6893_RADIO_LOG(bus_, "command %#x: no room\n", static_cast<unsigned>(id));
        return false;
    }

    bool set_active(bool want) noexcept {
        if (want == active_) return true;
        uint8_t payload[kBssActiveBytes];
        encode_bss_active(payload, want, own_, kBroadcastEntry);
        if (!tell(Command::BssActive, payload)) return false;
        active_ = want;
        return true;
    }

    void fail(uint16_t reason, bool deauthenticated, const char *why) noexcept {
        if (station_ == Station::Idle || station_ == Station::Failed) return;
        MT6893_RADIO_LOG(bus_, "%s ended (%04x): %s, reason %u\n", linked() ? "link" : "join",
                         wifi_native::mac_tag(peer_.bssid), why, reason);
        log_counts();
        if (linked() && events_.counters) ++events_.counters->links_lost;
        reason_ = reason;
        deauthenticated_ = deauthenticated;
        station_ = Station::Failed;
        step_ = Step::Idle;
        leave_channel();
    }

    /* --- the radio itself --- */

    void watch_radio(uint64_t now) noexcept {
        const char *what = nullptr;
        if (asserted_) what = "the firmware crashed";
        if (sender_.stuck()) what = "a frame did not come back";
        if (mcu_.rings().reap(TxRing::Commands) != 0u || mcu_.rings().tx_pending(TxRing::Commands) == 0u)
            command_us_ = now;
        else if (now - command_us_ > kCommandUs)
            what = "commands are not fetched";
        if (!what) return;
        MT6893_RADIO_LOG(bus_, "the radio is dead: %s\n", what);
        dead_ = true;
    }

    void watch_link(uint64_t now) noexcept {
        for (unsigned i = 0u; i < early_count_; ++i)
            events_.received(events_.context, {early_[i], early_bytes_[i]});
        early_count_ = 0u;
        if (!said_connected_ && peer_.dtim != 0u) {
            uint8_t payload[kConnectedBytes];
            encode_connected(payload, peer_, association_);
            said_connected_ = tell(Command::Connected, payload);
            if (said_connected_)
                journal_.line("[MT6893-CONNSYS] join: the firmware watches the beacons, every %u, DTIM %u\n",
                              static_cast<unsigned>(peer_.interval), static_cast<unsigned>(peer_.dtim));
        }
        if (now - polled_us_ >= kPollUs) {
            polled_us_ = now;
            beacons_flow_ = beacons_ >= 3u || (beacons_flow_ && now - heard_us_ < kBeaconLossMs * 1000u);
            beacons_ = 0u;
            uint8_t ask[28] = {};
            copy(ask + 4, peer_.bssid, 6u);
            (void)mcu_.send(Command::LinkQuality, false, {nullptr, 0u});
            (void)mcu_.send(Command::StationStatistics, false, {ask, sizeof(ask)});
        }
        const Range *const range = find_range(country_, common_.channel.band, common_.channel.primary);
        if (!range || range->radar) return watch_radar_channel(now);
        if (now - heard_us_ < kBeaconLossMs * 1000u) {
            probes_ = 0u;
            return;
        }
        if (probes_ != 0u && now - probed_us_ < kQuestionUs) return;
        if (probes_ >= kQuestions) return fail(1u, false, "no sign of the access point");
        ++probes_;
        probed_us_ = now;
        uint8_t body[2u + 32u + 2u + 8u];
        body[0] = 0u;
        body[1] = ssid_bytes_;
        copy(body + 2, ssid_, ssid_bytes_);
        uint32_t n = 2u + ssid_bytes_, rates = 0u;
        uint8_t *const count = body + n + 1u;
        body[n] = 1u;
        n += 2u;
        for (unsigned i = 0u; i < 14u && rates < 8u; ++i)
            if ((common_.rates & 1u << i) != 0u) body[n++] = kLegacyRates[i], ++rates;
        *count = static_cast<uint8_t>(rates);
        (void)send_management(0x40u, {body, n}, false);
    }

    /* The access point leaves such a channel when it finds a radar, and we may not go on sending there. It says so in its
     * beacons, which the firmware keeps to itself but for a scan. */
    void watch_radar_channel(uint64_t now) noexcept {
        if (now - heard_us_ < kRadarQuietUs) {
            listened_ = 0u;
            return;
        }
        if (listening_ && now - listen_us_ < kListenLimitUs) return;
        if (now - heard_us_ >= kBeaconLossMs * 1000u && listened_ >= kListenings)
            return fail(1u, false, "no beacon on a radar channel");
        listen(now);
    }

    /* A scan of our own channel, without sending and without waiting for its end. */
    void listen(uint64_t now) noexcept {
        if (scanning_ || (listening_ && now - listen_us_ < kListenLimitUs)) return;
        stop_listening();
        const ScanChannel here{common_.channel.band, common_.channel.primary};
        next_scan();
        listening_ = encode_scan(request_, {scan_sequence_, &here, 1u, nullptr, 0u, false, kListenMs}) &&
                     tell(Command::Scan, request_);
        listen_us_ = now;
        ++listened_;
    }
    void stop_listening() noexcept {
        if (listening_) cancel_scan();
        listening_ = false;
    }
    void next_scan() noexcept {
        scan_sequence_ = scan_sequence_ == 127u ? 1u : static_cast<uint8_t>(scan_sequence_ + 1u);
    }
    void cancel_scan() noexcept {
        const uint8_t cancel[4] = {scan_sequence_, 0u, 0u, 0u};
        (void)tell(Command::CancelScan, cancel);
    }

    /* --- joining --- */

    void enter(Step step, uint64_t now) noexcept {
        step_ = step;
        step_us_ = now;
        tries_ = 0u;
        tried_us_ = 0u;
    }
    static constexpr uint64_t limit_us(Step step) noexcept {
        for (const JoinLimit &l : kJoinSteps)
            if (l.step == step) return l.ms * 1000ull;
        return 0u;
    }
    /* Another try of the frame of this step is due. */
    bool again(uint64_t now) noexcept {
        if (tries_ >= kFrameTries || (tries_ != 0u && now - tried_us_ < kFrameAnswerMs * 1000u)) return false;
        ++tries_;
        tried_us_ = now;
        return true;
    }

    void run_join(uint64_t now) noexcept {
        if (step_ == Step::Idle) return;
        const bool own_limit = step_ == Step::Authenticate && sae(); /* SaeJoin has its own */
        if (now - step_us_ > (own_limit ? kGrantMs * 1000u : limit_us(step_))) {
            constexpr const char *kWhat[] = {"", "the channel", "authentication", "association",
                                             "the station record"};
            return fail(1u, false,
                        may_send_ ? kWhat[static_cast<unsigned>(step_)] : "its beacon was not heard");
        }
        if (step_ == Step::Channel && !channel_) { /* where we may only listen until it has been heard */
            if (!may_send_) return listen(now);
            stop_listening();
            journal_.line("[MT6893-CONNSYS] join: its beacon was heard, listening %u\n", listened_);
            if (!ask_channel()) return fail(1u, false, "no room for commands");
        }
        if (step_ == Step::Channel && granted_ && may_send_) {
            if (!tell_station(StationState::None, false)) return fail(1u, false, "no room for commands");
            enter(Step::Authenticate, now);
            if (sae()) events_.authentication(events_.context, Authentication::Begin, {});
        }
        if (step_ == Step::Authenticate && !sae() && again(now)) {
            const uint8_t open[6] = {0u, 0u, 1u, 0u, 0u, 0u};
            (void)send_management(0xB0u, {open, sizeof(open)}, false);
        }
        if (step_ == Step::Associate && now >= come_back_us_ && again(now)) {
            uint8_t body[kAssociationMax];
            const uint32_t n =
                encode_association(body, peer_, common_, {ssid_, ssid_bytes_}, {rsn_, rsn_bytes_},
                                   sae() ? ByteView{kRsnxe, sizeof(kRsnxe)} : ByteView{}, country_);
            if (n == 0u || !send_management(0x00u, {body, n}, false))
                return fail(1u, false, "association request");
        }
    }

    bool tell_station(StationState state, bool answer) noexcept {
        uint8_t payload[kStationBytes];
        encode_station(payload, peer_, common_, state, association_, answer);
        registered_ = true;
        return tell(Command::Station, payload);
    }

    void begin_association(uint64_t now) noexcept {
        come_back_us_ = 0u;
        /* Message 1 of the handshake may come right behind the answer. */
        receiver_.begin(own_, peer_.bssid, how_ == Protection::Open, on_ethernet, this);
        enter(Step::Associate, now);
    }

    void associated(Bytes body, uint64_t now) noexcept {
        if (body.count < 6u) return;
        const uint32_t status = le16(body.data + 2);
        journal_.line("[MT6893-CONNSYS] join: association answer, status %u\n", status);
        const ByteView elements{body.data + 6, body.count - 6u};
        if (!wifi_native::valid_ies(elements)) return;
        if (status == 30u) { /* "come back later", and when: time units of 1024 us */
            for (ByteView e = elements; e.count >= 2u;) {
                const uint32_t n = 2u + e.bytes[1];
                if (e.bytes[0] == 56u && n == 7u && e.bytes[2] == 3u && come_back_us_ == 0u) {
                    come_back_us_ = now + le32(e.bytes + 3) * 1024ull;
                    tries_ = kFrameTries - 1u;
                    return;
                }
                e = {e.bytes + n, e.count - n};
            }
        }
        if (status != 0u) {
            MT6893_RADIO_LOG(bus_, "association refused, status %u\n", status);
            return fail(1u, false, "refused");
        }
        association_ = static_cast<uint16_t>(le16(body.data + 4) & 0x3FFFu);
        const Channel channel = peer_.channel;
        log_offer("beacon", peer_);
        Peer answer{};
        read_elements(elements, answer, channel.band);
        log_offer("answer", answer);
        read_elements(elements, peer_, channel.band);
        peer_.channel = channel; /* the beacon is the authority on that */
        common_ = common(peer_, how_ == Protection::Open || rsn_bytes_ != 0u);
        uint8_t bss[kBssBytes], wmm[kWmmBytes];
        encode_bss(bss, peer_, common_, {ssid_, ssid_bytes_}, how_, true);
        encode_wmm(wmm, peer_.wmm);
        if (!tell_station(StationState::Associated, true) || !tell(Command::Bss, bss) ||
            !tell(Command::Wmm, wmm))
            return fail(1u, false, "no room for commands");
        enter(Step::Station, now);
    }

    /* Which elements it sent, 0 to 255 in 32-bit words, not what is in them. 45 is 802.11n, 191 is ac. */
    void log_offer(const char *where, const Peer &p) noexcept {
        journal_.line("[MT6893-CONNSYS] join: its %s: elements %08x %08x %08x %08x %08x %08x %08x %08x, WMM "
                      "%u, 11n %u, "
                      "11ac %u\n",
                      where, p.offered[0], p.offered[1], p.offered[2], p.offered[3], p.offered[4],
                      p.offered[5], p.offered[6], p.offered[7], p.wmm.present, p.ht, p.vht);
    }

    void station_ready(uint64_t now) noexcept {
        step_ = Step::Idle;
        heard_us_ = now;
        polled_us_ = now;
        beacons_ = probes_ = 0u;
        totals_ = {};
        const bool open = how_ == Protection::Open;
        station_ = open ? Station::Connected : Station::Associated;
        if (open) leave_channel();
        MT6893_RADIO_LOG(bus_, "associated with %04x: channel %u, %u MHz, 802.11%s\n",
                         wifi_native::mac_tag(peer_.bssid), common_.channel.primary,
                         20u << static_cast<unsigned>(common_.channel.width),
                         common_.vht  ? "ac"
                         : common_.ht ? "n"
                                      : "abg");
        if (open) journal_.line("[MT6893-CONNSYS] join: data may flow\n");
    }

    bool ask_channel() noexcept {
        uint8_t payload[kChannelRequestBytes];
        const Channel narrow{common_.channel.band, common_.channel.primary, common_.channel.primary,
                             Width::W20, 0u};
        channel_token_ = static_cast<uint8_t>(channel_token_ + 1u);
        encode_channel_request(payload, channel_token_, true, narrow, kGrantMs);
        granted_ = false;
        return channel_ = tell(Command::Channel, payload);
    }
    void leave_channel() noexcept {
        if (!channel_) return;
        channel_ = granted_ = false;
        uint8_t payload[kChannelRequestBytes];
        const Channel narrow{common_.channel.band, common_.channel.primary, common_.channel.primary,
                             Width::W20, 0u};
        encode_channel_request(payload, channel_token_, false, narrow, 0u);
        (void)tell(Command::Channel, payload);
    }

    /* The request names the PMKID: a list of one after the capabilities, before the cipher for management frames. */
    bool add_pmkid(const uint8_t *pmkid) noexcept {
        if (rsn_bytes_ < 12u) return false;
        const uint32_t pairs = 10u + 4u * le16(rsn_ + 8);
        if (rsn_bytes_ < pairs + 2u) return false;
        const uint32_t list = pairs + 2u + 4u * le16(rsn_ + pairs) + 2u;
        if (rsn_bytes_ < list) return false;
        const bool counted = rsn_bytes_ >= list + 2u;
        if (counted && le16(rsn_ + list) != 0u) return false;
        const uint32_t rest = counted ? rsn_bytes_ - list - 2u : 0u;
        uint8_t tail[8];
        if (rest > sizeof(tail) || list + 18u + rest > sizeof(rsn_)) return false;
        copy(tail, rsn_ + list + 2u, rest);
        put16(rsn_ + list, 1u);
        copy(rsn_ + list + 2u, pmkid, 16u);
        copy(rsn_ + list + 18u, tail, rest);
        rsn_bytes_ = list + 18u + rest;
        rsn_[1] = static_cast<uint8_t>(rsn_bytes_ - 2u);
        return true;
    }

    bool send_management(uint8_t kind, Bytes body, bool encrypt) noexcept {
        uint8_t frame[24u + kAssociationMax];
        if (dead_ || body.count > kAssociationMax) return false;
        clear(frame, 24u);
        frame[0] = kind;
        copy(frame + 4, peer_.bssid, 6u);
        copy(frame + 10, own_, 6u);
        copy(frame + 16, peer_.bssid, 6u);
        copy(frame + 24, body.data, body.count);
        const uint8_t report = next_report();
        const uint32_t n =
            encode_management(management_, kPeerEntry, band5(), encrypt, report, {frame, 24u + body.count});
        if (n == 0u || !mcu_.rings().send_command(management_, n)) return false;
        if (kind == 0xB0u) journal_.sent("authentication", report);
        if (kind == 0x00u) journal_.sent("association request", report);
        return true;
    }
    uint8_t next_report() noexcept {
        return report_ = report_ == 127u ? 1u : static_cast<uint8_t>(report_ + 1u);
    }

    /* --- what the radio hears --- */

    static void on_event(void *self, const Event &e) noexcept { static_cast<Link *>(self)->event(e); }
    static void on_frame(void *self, const Frame &f) noexcept { static_cast<Link *>(self)->frame(f); }
    static void on_sent(void *self, Bytes report) noexcept {
        static_cast<Link *>(self)->sender_.returned(report);
    }
    static void on_ethernet(void *self, Bytes frame) noexcept { static_cast<Link *>(self)->ethernet(frame); }

    void event(const Event &e) noexcept {
        const Bytes p = e.payload;
        switch (static_cast<EventId>(e.id)) {
        case EventId::ScanDone:
            if (p.count < 1u || p.data[0] != scan_sequence_) break;
            scan_done_ = true;
            listening_ = false;
            break;
        case EventId::ChannelGranted: {
            ChannelGrant g;
            if (!decode_channel_grant(p, g) || !channel_ || g.token != channel_token_) break;
            if (g.status == 0u) {
                if (!granted_)
                    journal_.line("[MT6893-CONNSYS] join: channel %u granted\n", common_.channel.primary);
                granted_ = true;
            } else if (station_ == Station::Joining) {
                channel_ = false;
                fail(1u, false, "the channel was refused");
            } else {
                leave_channel();
            }
            break;
        }
        case EventId::SendDone:
            journal_.reported(p);
            /* All that we ask a report for goes to the access point. */
            if (linked() && acknowledged(p)) heard_us_ = bus_.now_us();
            break;
        case EventId::StationReady:
            if (step_ == Step::Station && p.count >= 6u && same(p.data, peer_.bssid, 6u))
                station_ready(bus_.now_us());
            break;
        case EventId::BeaconLost:
            /* Not believed if something was heard a moment ago, unless hardly anything arrives any more. */
            if (!linked() || p.count < 2u || p.data[0] != 0u) break;
            journal_.line(
                "[MT6893-CONNSYS] join: the firmware misses beacons, reason %u, last sign %u ms ago\n",
                static_cast<unsigned>(p.data[1]), static_cast<unsigned>((bus_.now_us() - heard_us_) / 1000u));
            if (p.data[1] == 14u) return fail(1u, false, "too many errors");
            if (const uint64_t now = bus_.now_us(); now - heard_us_ >= 2000000u && probes_ == 0u)
                heard_us_ = now - kBeaconLossMs * 1000u; /* ask it */
            break;
        case EventId::BlockAckStart:
            if (p.count >= 8u && p.data[0] == 0u && linked_or_joining()) {
                const uint32_t parameters = le16(p.data + 2), size = parameters >> 6;
                receiver_.agree(parameters >> 2 & 0xFu, le16(p.data + 6) >> 4,
                                size != 0u ? size : kWindowMax);
            }
            break;
        case EventId::BlockAckEnd:
            if (p.count >= 2u && p.data[0] == 0u) receiver_.disagree(p.data[1]);
            break;
        case EventId::LinkQuality:
            if (linked() && p.count >= 8u && p.data[5] != 0u) {
                const auto dbm = static_cast<int8_t>(p.data[0]);
                if (dbm < 0 && dbm > -110) dbm_ = dbm;
                rate_ = le16(p.data + 2);
            }
            break;
        case EventId::StationStatistics:
            if (linked() && p.count >= 84u && (le32(p.data + 4) & 1u) != 0u &&
                same(p.data + 12, peer_.bssid, 6u)) {
                totals_.tx = le32(p.data + 28);
                totals_.tx_fail = le32(p.data + 32);
                totals_.tx_retry = 0u;
                for (unsigned i = 0u; i < 4u; ++i)
                    totals_.tx_retry += le32(p.data + 56 + i * 8u);
                totals_known_ = true;
            }
            break;
        case EventId::Assert:
            asserted_ = true;
            break;
        default:
            break;
        }
    }
    bool linked_or_joining() const noexcept {
        return linked() || step_ == Step::Associate || step_ == Step::Station;
    }

    void frame(const Frame &f) noexcept {
        if (!f.ethernet && f.data.count >= 24u && (f.data.data[0] & 0x0Cu) == 0u) return management(f);
        if (!linked_or_joining()) return;
        const uint8_t *const from = f.ethernet            ? (f.head ? f.head + 2 : nullptr)
                                    : f.data.count >= 24u ? f.data.data + 10
                                                          : nullptr;
        if (from && same(from, peer_.bssid, 6u)) heard_us_ = bus_.now_us();
        receiver_.receive(f, bus_.now_us());
    }

    void ethernet(Bytes frame) noexcept {
        if (const ByteView view{frame.data, frame.count}; wifi_native::eapol_frame(view))
            journal_.line("[MT6893-CONNSYS] join: handshake frame received, %u bytes, key information %#x\n",
                          frame.count, key_information(frame));
        else if (const bool group = (frame.data[0] & 1u) != 0u;
                 journal_.first(group ? Journal<Bus>::GroupIn : Journal<Bus>::DataIn))
            journal_.line("[MT6893-CONNSYS] join: first data frame received %s, %u bytes\n",
                          group ? "for all" : "for us", frame.count);
        if (station_ == Station::Joining) { /* until the firmware has the station */
            if (early_count_ < kEarly && frame.count <= sizeof(early_[0])) {
                copy(early_[early_count_], frame.data, frame.count);
                early_bytes_[early_count_++] = static_cast<uint16_t>(frame.count);
            }
            return;
        }
        if (!linked() || quiet_) return;
        if (station_ != Station::Connected && !wifi_native::eapol_frame({frame.data, frame.count})) return;
        ++frames_;
        events_.received(events_.context, {frame.data, frame.count});
    }

    void management(const Frame &f) noexcept {
        const uint8_t *const p = f.data.data;
        const uint8_t kind = p[0];
        if (kind == 0x80u || kind == 0x50u) return beacon(f);
        /* From the access point, and to us or to all. */
        const bool to_all = same(p + 4, kAll, 6u);
        if (station_ == Station::Idle || station_ == Station::Failed || !same(p + 10, peer_.bssid, 6u) ||
            !same(p + 16, peer_.bssid, 6u) || (!to_all && !same(p + 4, own_, 6u)))
            return;
        const Bytes body{p + 24, f.data.count - 24u};
        const uint64_t now = bus_.now_us();
        heard_us_ = now;
        /* Once there are keys, WPA3 takes these only if they are authentic. */
        const bool authentic = !sae() || !keys_[kPairwise] || f.decrypted;
        if (kind == 0xB0u && !to_all) return authentication(body, now);
        if ((kind == 0x10u || kind == 0x30u) && !to_all && step_ == Step::Associate)
            return associated(body, now);
        if ((kind == 0xC0u || kind == 0xA0u) && body.count >= 2u && authentic)
            return fail(static_cast<uint16_t>(le16(body.data)), kind == 0xC0u,
                        kind == 0xC0u ? "deauthenticated" : "disassociated");
        if (kind == 0xD0u && body.count >= 4u && linked() && authentic) {
            if (body.data[0] == 8u && body.data[1] == 0u && sae() && keys_[kPairwise] && !to_all) {
                /* "Are you still there?": without an answer a protected link is ended. */
                const uint8_t yes[4] = {8u, 1u, body.data[2], body.data[3]};
                (void)send_management(0xD0u, {yes, sizeof(yes)}, true);
            }
            /* Of the spectrum management kind, or the extended one of the public kind. */
            if ((body.data[0] == 0u || body.data[0] == 4u) && body.data[1] == 4u)
                fail(1u, false, "it changes its channel");
        }
    }

    void authentication(Bytes body, uint64_t now) noexcept {
        if (step_ != Step::Authenticate || body.count < 6u) return;
        const uint32_t algorithm = le16(body.data);
        journal_.line("[MT6893-CONNSYS] join: authentication answer, method %u, step %u, status %u\n",
                      algorithm, static_cast<unsigned>(le16(body.data + 2)),
                      static_cast<unsigned>(le16(body.data + 4)));
        if (sae()) {
            if (algorithm == 3u)
                events_.authentication(events_.context, Authentication::Frame, {body.data, body.count});
            return;
        }
        if (algorithm != 0u || le16(body.data + 2) != 2u) return;
        if (const uint32_t status = le16(body.data + 4); status != 0u) {
            MT6893_RADIO_LOG(bus_, "authentication refused, status %u\n", status);
            return fail(1u, false, "refused");
        }
        begin_association(now);
    }

    void beacon(const Frame &f) noexcept {
        Beacon b;
        Peer p;
        ByteView elements;
        if (!decode_beacon(f, b) || !read_beacon(b, p, elements)) return;
        if (scanning_) report(f, p, elements);
        if (station_ == Station::Idle || station_ == Station::Failed || !same(p.bssid, peer_.bssid, 6u))
            return;
        heard_us_ = bus_.now_us();
        may_send_ = true;
        if (p.dtim != 0u) peer_.dtim = p.dtim;
        if (!linked()) return;
        if (wifi_native::find_ie(elements, 37u).count != 0u ||
            wifi_native::find_ie(elements, 60u).count != 0u)
            return fail(1u, false, "it changes its channel");
        /* A scan lets all beacons through. That says nothing about the time after it. */
        if (scanning_ || listening_) return;
        ++beacons_;
        ++totals_.beacons;
        if (p.dbm != 0) dbm_ = p.dbm;
    }

    void report(const Frame &f, const Peer &p, ByteView elements) noexcept {
        if (!find_range(country_, p.channel.band, p.channel.primary)) return;
        remember(p);
        if (!scan_report_) return;
        ScanBss bss{};
        copy(bss.bssid, p.bssid, 6u);
        bss.chanspec = p.channel.chanspec();
        bss.control_channel = p.channel.primary;
        bss.rssi = p.dbm != 0 ? p.dbm : static_cast<int16_t>(-127);
        bss.rssi_on_channel = f.channel == p.channel.primary;
        bss.beacon_interval = p.interval;
        bss.capability = p.capability;
        const ByteView name = wifi_native::find_ie(elements, 0u);
        bool hidden = name.count <= 2u || name.count > 34u;
        if (!hidden) {
            hidden = true;
            for (size_t i = 2u; i < name.count; ++i)
                hidden = hidden && name.bytes[i] == 0u;
        }
        if (!hidden) bss.ssid = {name.bytes + 2, name.count - 2u};
        bss.information_elements = elements;
        scan_report_(scan_context_, bss);
    }

    /* join() gets only the name and the address: the rest is kept here from the scan before it. */
    void remember(const Peer &p) noexcept {
        Peer *slot = &known_[known_next_];
        for (Peer &k : known_)
            if (same(k.bssid, p.bssid, 6u)) slot = &k;
        if (slot == &known_[known_next_]) known_next_ = (known_next_ + 1u) % kKnown;
        const uint8_t dtim = same(slot->bssid, p.bssid, 6u) && p.dtim == 0u ? slot->dtim : p.dtim;
        *slot = p; /* a probe response has no DTIM */
        slot->dtim = dtim;
    }

    bool scan_part(const ScanChannel *channels, unsigned count, bool ask, const Bytes *names,
                   unsigned name_count, wifi_native::ScanCompletion &result) noexcept;

    Bus &bus_;
    Mcu<Bus> &mcu_;
    Sender<Bus> sender_;
    Journal<Bus> journal_;
    Receiver receiver_;
    wifi_native::RadioEvents events_{};
    Country country_ = kWorld;
    uint8_t own_[6] = {};
    bool dead_ = true, asserted_ = false, powered_ = false, active_ = false, quiet_ = false;
    uint64_t command_us_ = 0u;

    Station station_ = Station::Idle;
    Step step_ = Step::Idle;
    Protection how_ = Protection::Open;
    uint16_t reason_ = 0u, association_ = 0u;
    bool deauthenticated_ = false, registered_ = false, said_connected_ = false;
    Peer peer_{};
    Common common_{};
    uint8_t ssid_[32] = {}, ssid_bytes_ = 0u;
    uint8_t rsn_[wifi_native::kRsnIeMax] = {};
    uint32_t asked_rsn_bytes_ = 0u, rsn_bytes_ = 0u; /* as passed to join(), and with the PMKID */
    uint64_t step_us_ = 0u, tried_us_ = 0u, come_back_us_ = 0u;
    unsigned tries_ = 0u;
    bool channel_ = false, granted_ = false, may_send_ = false;
    uint8_t channel_token_ = 0u, report_ = 0u;
    bool keys_[kKeys] = {}; /* group keys 0 to 5, then the pairwise one */

    uint64_t heard_us_ = 0u, polled_us_ = 0u, probed_us_ = 0u;
    unsigned beacons_ = 0u, probes_ = 0u, frames_ = 0u;
    bool beacons_flow_ = false, totals_known_ = false;
    int16_t dbm_ = 0;
    uint32_t rate_ = 0u; /* 0.5 Mbit/s */
    wifi_native::FirmwareTotals totals_{};

    bool scanning_ = false, scan_done_ = false, listening_ = false;
    uint64_t listen_us_ = 0u;
    unsigned listened_ = 0u; /* times since the access point was heard */
    uint8_t scan_sequence_ = 0u;
    wifi_native::ScanReport scan_report_ = nullptr;
    void *scan_context_ = nullptr;
    Peer known_[kKnown] = {};
    unsigned known_next_ = 0u;

    unsigned early_count_ = 0u;
    uint16_t early_bytes_[kEarly] = {};
    uint8_t early_[kEarly][512];
    uint8_t request_[kScanRequestBytes];
    alignas(8) uint8_t management_[kCommandBytesMax];
};

template <class Bus> bool Link<Bus>::join(const wifi_native::JoinParameters &network) noexcept {
    if (dead_ || !powered_ || scanning_ || !disconnect()) return false;
    if (network.ssid.count == 0u || network.ssid.count > 32u || network.rsn.count > sizeof(rsn_) ||
        (!network.open && network.rsn.count < 20u))
        return false;
    const Peer *found = nullptr;
    for (const Peer &p : known_)
        if (same(p.bssid, network.bss.bssid, 6u) && p.rates != 0u) found = &p;
    const Range *const range =
        found ? find_range(country_, found->channel.band, found->channel.primary) : nullptr;
    if (!range) return false;

    peer_ = *found;
    how_ = network.open ? Protection::Open : network.sae ? Protection::Wpa3 : Protection::Wpa2;
    common_ = common(peer_, true);
    if (common_.rates == 0u) return false;
    ssid_bytes_ = static_cast<uint8_t>(network.ssid.count);
    copy(ssid_, network.ssid.bytes, ssid_bytes_);
    copy(rsn_, network.rsn.bytes, static_cast<uint32_t>(network.rsn.count));
    asked_rsn_bytes_ = rsn_bytes_ = static_cast<uint32_t>(network.rsn.count);
    may_send_ = !range->listen_only; /* else after its next beacon */
    journal_.begin();
    if (!set_active(true) || (may_send_ && !ask_channel())) {
        reset_state();
        return false;
    }
    if (events_.counters) ++events_.counters->join_tries;
    station_ = Station::Joining;
    enter(Step::Channel, bus_.now_us());
    return true;
}

template <class Bus> bool Link<Bus>::disconnect() noexcept {
    if (dead_ || station_ == Station::Idle) {
        reset_state();
        return true;
    }
    stop_listening();
    bool ok = true;
    if (registered_) {
        const uint8_t aborted[4] = {}, leaving[2] = {3u, 0u};
        const bool was_up = linked();
        if (was_up) {
            log_counts();
            ok = tell(Command::Aborted, aborted);
            if (send_management(0xC0u, {leaving, sizeof(leaving)}, sae() && keys_[kPairwise])) {
                quiet_ = true; /* time to leave the antenna before the station is forgotten */
                for (unsigned i = 0u; i < 20u; ++i) {
                    (void)mcu_.service(8u);
                    bus_.ms(1u);
                }
                quiet_ = false;
            }
        }
        ok = clear_keys() && ok;
        if (association_ != 0u) {
            uint8_t bss[kBssBytes];
            encode_bss(bss, peer_, common_, {ssid_, ssid_bytes_}, how_, false);
            ok = tell(Command::Bss, bss) && ok;
        }
        const uint8_t remove[4] = {};
        ok = tell(Command::StationRemove, remove) && ok;
    }
    leave_channel();
    ok = set_active(false) && ok;
    wifi_native::erase_secret(ssid_, sizeof(ssid_));
    reset_state();
    return ok;
}

template <class Bus>
bool Link<Bus>::set_ccmp_key(bool pairwise, unsigned index, const uint8_t *key, const uint8_t *rsc) noexcept {
    if (dead_ || !registered_ || (key && !linked()) || (pairwise ? index != 0u : index >= kPairwise))
        return false;
    const bool bip = !pairwise && index >= 4u;
    const unsigned slot = pairwise ? kPairwise : index;
    if (!key && !keys_[slot]) return true;
    uint64_t last = 0u;
    for (unsigned i = 6u; rsc && i-- != 0u;)
        last = last << 8 | rsc[i];
    /* The entry for management frames has the number of the BSS. Two others take turns for the group keys. */
    const uint8_t entry = pairwise ? kPeerEntry : bip ? 0u : static_cast<uint8_t>(kGroupEntry + (index & 1u));
    uint8_t payload[kKeyBytes];
    encode_key(payload, peer_.bssid, bip ? Cipher::Bip : Cipher::Ccmp, pairwise,
               static_cast<uint8_t>(bip ? 3u : index), entry, sae(), key, rsc);
    const bool ok = tell(Command::Key, payload);
    wifi_native::erase_secret(payload, sizeof(payload));
    if (!ok) return false;
    keys_[slot] = key != nullptr;
    if (key)
        journal_.line("[MT6893-CONNSYS] join: %s key %u given to the firmware\n",
                      pairwise ? "pairwise"
                      : bip    ? "management"
                               : "group",
                      index);
    if (pairwise)
        receiver_.pairwise_key(key != nullptr);
    else if (!bip)
        receiver_.group_key(index, key != nullptr, last);
    return true;
}

template <class Bus> wifi_native::RadioLink::Tx Link<Bus>::send_data(ByteView packet) noexcept {
    if (dead_ || packet.count < 14u || packet.count > kSendFrameMax) return Tx::Failed;
    const uint8_t *const p = packet.bytes;
    const bool eapol = wifi_native::eapol_frame(packet);
    if (!(station_ == Station::Connected || (eapol && station_ == Station::Associated))) return Tx::Failed;
    const Bytes frame{p, static_cast<uint32_t>(packet.count)};
    /* The pairwise handshake is never encrypted, also not when it is repeated under an existing key. */
    const bool pairwise = eapol && packet.count >= 21u && (p[20] & 0x08u) != 0u;
    const bool arp = p[12] == 0x08u && p[13] == 0x06u;
    const bool dhcp = packet.count >= 38u && p[12] == 0x08u && p[13] == 0x00u && p[14] == 0x45u &&
                      p[23] == 17u && p[34] == 0u && (p[35] == 67u || p[35] == 68u);
    SendOptions o{};
    o.entry = kPeerEntry;
    o.tid = peer_.wmm.present ? traffic_class(frame) : 0u;
    while (peer_.wmm.present && o.tid != 1u &&
           peer_.wmm.admission[send_queue(o.tid)]) /* we never ask for admission */
        o.tid = o.tid >= 6u ? 5u : o.tid >= 4u ? 0u : 1u;
    o.encrypt = keys_[kPairwise] && !pairwise;
    o.basic_rate = eapol || arp || dhcp;
    o.band5 = band5();
    const bool first = !eapol && !journal_.seen(Journal<Bus>::DataOut);
    o.report = eapol || first ? next_report() : 0u;
    switch (sender_.send(o, frame)) {
    case Sent::Yes:
        if (eapol)
            journal_.line("[MT6893-CONNSYS] join: handshake frame out, %u bytes, key information %#x\n",
                          frame.count, key_information(frame));
        if (first) (void)journal_.first(Journal<Bus>::DataOut);
        if (o.report != 0u) journal_.sent(eapol ? "handshake frame" : "first data frame", o.report);
        return Tx::Sent;
    case Sent::Full:
        if (events_.counters) ++events_.counters->tx_blocked;
        return Tx::Blocked;
    case Sent::No:
        break;
    }
    return Tx::Failed;
}

} // namespace malum::mt6893_wifi

#include "mt6893_wifi_link_scan.hpp"
