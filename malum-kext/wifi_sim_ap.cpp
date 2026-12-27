#include "wifi_sim_ap.hpp"

#include "vma2_kpi.hpp"

namespace malum::wifi_native::sim {
namespace {

using native::kdf_sha256;
using native::SaeExchange;
using native::Wpa2Supplicant;

constexpr uint8_t kRsnWpa2[]{48,   20,   1, 0, 0, 0x0f, 0xac, 4,    1, 0, 0,
                             0x0f, 0xac, 4, 1, 0, 0,    0x0f, 0xac, 2, 0, 0};
// Protected management frames required, BIP-CMAC-128 for the broadcast ones.
constexpr uint8_t kRsnWpa3[]{48, 26, 1, 0,    0,    0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
                             1,  0,  0, 0x0f, 0xac, 8,    0xc0, 0, 0, 0, 0, 0x0f, 0xac, 6};
constexpr uint8_t kRsnxWpa3[]{244, 1, 0x20}; // SAE hash-to-element.
static_assert(sizeof(kRsnWpa3) == 28);

// EAPOL-Key: positions in the Ethernet frame, and the bits of the key information.
constexpr unsigned kInfoAt = 19, kReplayAt = 23, kNonceAt = 31, kRscAt = 79, kMicAt = 95, kDataBytesAt = 111;
constexpr unsigned kDataAt = 113, kKeyDataMax = 128;
constexpr uint16_t kPairwise = 0x8, kInstall = 0x40, kAck = 0x80, kMic = 0x100, kSecure = 0x200;
constexpr uint16_t kEncrypted = 0x1000;

constexpr unsigned kFirstRepeatMs = 100, kRepeatMs = 1000; // As hostapd does it.
constexpr unsigned kAnswerMs = 5;
constexpr uint64_t kAnnounceUs = 5000000;

constexpr uint16_t kReasonHandshakeTimeout = 15, kReasonGroupTimeout = 16;
constexpr uint16_t kStatusFull = 17, kStatusBadRsn = 40, kStatusNoPmkid = 53, kStatusHashToElement = 126;

void store_be16(uint8_t *out, unsigned value) noexcept {
    out[0] = static_cast<uint8_t>(value >> 8);
    out[1] = static_cast<uint8_t>(value);
}

bool less(const uint8_t *a, const uint8_t *b, unsigned count) noexcept {
    for (unsigned i = 0; i < count; ++i)
        if (a[i] != b[i]) return a[i] < b[i];
    return false;
}

struct Writer {
    uint8_t *out;
    unsigned count = 0;
    void add(ByteView bytes) noexcept {
        mem_copy(out + count, bytes.bytes, bytes.count);
        count += static_cast<unsigned>(bytes.count);
    }
    template <size_t N> void add(const uint8_t (&bytes)[N]) noexcept { add(ByteView{bytes, N}); }
    void zeros(unsigned bytes) noexcept {
        mem_zero(out + count, bytes);
        count += bytes;
    }
};

unsigned pad_key_data(uint8_t *data, unsigned bytes) noexcept {
    if (bytes & 7) data[bytes++] = 0xdd;
    while (bytes & 7)
        data[bytes++] = 0;
    return bytes;
}

} // namespace

ByteView text(const char *string) noexcept {
    size_t count = 0;
    while (string && string[count])
        ++count;
    return {reinterpret_cast<const uint8_t *>(string), count};
}

ByteView rsn_element(Security security) noexcept {
    if (security == Security::Open) return {};
    return security == Security::Wpa2 ? ByteView{kRsnWpa2, sizeof(kRsnWpa2)}
                                      : ByteView{kRsnWpa3, sizeof(kRsnWpa3)};
}

ByteView rsnx_element(Security security) noexcept {
    return security == Security::Wpa3 ? ByteView{kRsnxWpa3, sizeof(kRsnxWpa3)} : ByteView{};
}

unsigned beacon_elements(const Network &network, bool show_name, uint8_t *out) noexcept {
    StationBss bss;
    bss.chanspec = network.chanspec;
    const auto primary = static_cast<uint8_t>(station_join_chanspec(bss));
    const bool wide = ((network.chanspec >> 11) & 7) == 4; // 80 MHz
    const auto name = show_name ? text(network.name) : ByteView{};
    Writer ies{out};
    ies.add({0, static_cast<uint8_t>(name.count)});
    ies.add(name);
    if (network.chanspec & 0xc000)
        ies.add({1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c});
    else
        ies.add({1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x18, 0x30, 0x60});
    ies.add({3, 1, primary});
    ies.add(rsn_element(network.security));
    ies.add({45, 26, static_cast<uint8_t>(wide ? 0x6e : 0x2c), 0, 0x17, 0xff, 0xff}); // Two streams.
    ies.zeros(21);
    // The second 20 MHz channel: above or below the primary one.
    ies.add({61, 22, primary, static_cast<uint8_t>(wide ? ((network.chanspec >> 8) & 1 ? 7 : 5) : 0)});
    ies.zeros(20);
    if (wide) {
        ies.add({191, 12, 0x32, 0, 0, 0, 0xfa, 0xff, 0, 0, 0xfa, 0xff, 0, 0});
        ies.add({192, 5, 1, static_cast<uint8_t>(network.chanspec), 0, 0xfc, 0xff});
    }
    ies.add(rsnx_element(network.security));
    return ies.count;
}

void passphrase_key(ByteView password, ByteView ssid, uint8_t out[32]) noexcept {
    for (uint8_t block = 1; block <= 2; ++block) {
        uint8_t salt[32 + 4]{}, round[20], sum[20];
        mem_copy(salt, ssid.bytes, ssid.count);
        salt[ssid.count + 3] = block;
        Wpa2Supplicant::hmac_sha1(password.bytes, password.count, salt, ssid.count + 4, round);
        mem_copy(sum, round, sizeof(sum));
        for (unsigned i = 1; i < 4096; ++i) {
            Wpa2Supplicant::hmac_sha1(password.bytes, password.count, round, sizeof(round), round);
            for (unsigned j = 0; j < sizeof(sum); ++j)
                sum[j] ^= round[j];
        }
        mem_copy(out + 20 * (block - 1), sum, block == 1 ? 20 : 12);
    }
}

void aes_key_wrap(const uint8_t kek[16], const uint8_t *plain, size_t bytes, uint8_t *out) noexcept {
    uint8_t block[16];
    for (unsigned i = 0; i < 8; ++i)
        block[i] = 0xa6;
    mem_copy(out + 8, plain, bytes);
    uint8_t step = 0; // At most 6 * 31.
    for (unsigned round = 0; round < 6; ++round) {
        for (size_t at = 8; at <= bytes; at += 8) {
            mem_copy(block + 8, out + at, 8);
            native::aes128_encrypt_block(kek, block, block);
            block[7] ^= ++step;
            mem_copy(out + at, block + 8, 8);
        }
    }
    mem_copy(out, block, 8);
}

void AccessPoint::begin(const Network &network, const uint8_t station[6], Random random, SimSend send,
                        void *context) noexcept {
    end();
    network_ = &network;
    random_ = random;
    send_ = send;
    context_ = context;
    undecryptable_ = bad_mics_ = rekeys_ = 0;
    mem_copy(station_, station, sizeof(station_));
}

void AccessPoint::end() noexcept {
    state_ = State::Idle;
    exchange_.reset();
    ptk_known_ = rekeying_ = false;
    mem_zero(replay_, sizeof(replay_));
}

void AccessPoint::deauthenticate(uint16_t reason) noexcept {
    uint8_t body[2];
    store_le16(body, reason);
    state_ = State::Gone;
    send_(context_, FrameKind::Deauthentication, {body, 2}, {}, 1);
}

// Commit for commit, confirm for confirm, as access points do it. Nothing for a wrong confirm.
void AccessPoint::authentication(ByteView body) noexcept {
    if (!network_ || !sae() || body.count < 6 || load_le16(body.bytes) != 3) return;
    const unsigned sequence = load_le16(body.bytes + 2);
    if (sequence == 1) {
        const bool hash = load_le16(body.bytes + 4) == kStatusHashToElement;
        state_ = State::Idle;
        if (!exchange_.start(text(network_->password), text(network_->name), network_->bssid, station_, hash,
                             random_))
            return;
        uint8_t commit[kSaeFrameMax];
        const auto count = exchange_.frame().count;
        mem_copy(commit, exchange_.frame().bytes, count);
        if (exchange_.input(body) != SaeExchange::Step::Send) return;
        state_ = State::Committed;
        send_(context_, FrameKind::Authentication, {commit, count}, {}, kAnswerMs);
    } else if (sequence == 2 && state_ == State::Committed) {
        uint8_t confirm[64];
        const auto count = exchange_.frame().count;
        if (count > sizeof(confirm)) return;
        mem_copy(confirm, exchange_.frame().bytes, count);
        if (exchange_.input(body) != SaeExchange::Step::Accepted) {
            ++bad_mics_;
            state_ = State::Idle;
            return;
        }
        state_ = State::Authenticated;
        send_(context_, FrameKind::Authentication, {confirm, count}, {}, kAnswerMs);
    }
}

void AccessPoint::associate(ByteView ies, const uint8_t *pmkid, uint64_t now_us) noexcept {
    uint16_t status = 0;
    if (network_->trait == Trait::Full)
        status = kStatusFull;
    else if (sae() && (state_ != State::Authenticated || !pmkid || !same_bytes(pmkid, exchange_.pmkid(), 16)))
        status = kStatusNoPmkid;
    else if (network_->security != Security::Open &&
             (!rsn_personal(find_ie(ies, 48), sae()) || ies.count > sizeof(association_ies_)))
        status = kStatusBadRsn;
    uint8_t body[2];
    store_le16(body, status);
    send_(context_, FrameKind::AssociationResponse, {body, 2}, {}, kAnswerMs);
    if (status) return;
    announced_us_ = rekeyed_us_ = now_us;
    if (network_->security == Security::Open) {
        state_ = State::Up;
        return;
    }
    mem_copy(association_ies_, ies.bytes, ies.count);
    association_bytes_ = ies.count;
    if (sae())
        mem_copy(pmk_, exchange_.pmk(), sizeof(pmk_));
    else
        passphrase_key(text(network_->password), text(network_->name), pmk_);
    random_(anonce_, sizeof(anonce_));
    random_(igtk_, sizeof(igtk_));
    new_group_key();
    state_ = State::Message1;
    tries_ = 1;
    sent_us_ = now_us;
    send_message1();
}

void AccessPoint::new_group_key() noexcept {
    random_(gtk_, sizeof(gtk_));
    gtk_index_ = gtk_index_ == 1 ? 2 : 1;
    group_number_ = 100; // Not 0, so that a station which ignores the counter in message 3 is noticed.
}

void AccessPoint::mic(const uint8_t kck[16], const uint8_t *data, size_t bytes,
                      uint8_t out[16]) const noexcept {
    if (sae()) {
        Wpa2Supplicant::aes_cmac(kck, data, bytes, out);
        return;
    }
    uint8_t hash[20];
    Wpa2Supplicant::hmac_sha1(kck, 16, data, bytes, hash);
    mem_copy(out, hash, 16);
}

bool AccessPoint::mic_matches(ByteView frame, const uint8_t kck[16]) const noexcept {
    uint8_t copy[Wpa2Supplicant::kMaxReplyBytes], expected[16];
    const size_t bytes = 18u + net_u16(frame.bytes + 16);
    if (bytes > frame.count || bytes > sizeof(copy)) return false;
    mem_copy(copy, frame.bytes, bytes);
    mem_zero(copy + kMicAt, 16);
    mic(kck, copy + 14, bytes - 14, expected);
    return same_bytes(expected, frame.bytes + kMicAt, 16);
}

// `key_data` is a multiple of 8 bytes and gets wrapped.
void AccessPoint::send_key(uint16_t info, const uint8_t *nonce, ByteView key_data) noexcept {
    uint8_t frame[kDataAt + kKeyDataMax + 8]{};
    mem_copy(frame, station_, 6);
    mem_copy(frame + 6, network_->bssid, 6);
    store_be16(frame + 12, 0x888e);
    frame[14] = 2;
    frame[15] = 3;
    frame[18] = 2;
    store_be16(frame + kInfoAt, info | (sae() ? 0u : 2u));
    if (info & kPairwise) store_be16(frame + 21, 16);
    for (unsigned i = 8; i-- && !++replay_[i];) {
    }
    mem_copy(frame + kReplayAt, replay_, 8);
    if (nonce) mem_copy(frame + kNonceAt, nonce, 32);
    unsigned bytes = 0;
    if (key_data.count) {
        for (unsigned i = 0; i < 6; ++i)
            frame[kRscAt + i] = static_cast<uint8_t>(group_number_ >> (8 * i));
        aes_key_wrap(ptk_ + 16, key_data.bytes, key_data.count, frame + kDataAt);
        bytes = static_cast<unsigned>(key_data.count) + 8;
    }
    store_be16(frame + kDataBytesAt, bytes);
    store_be16(frame + 16, 95 + bytes);
    if (info & kMic) mic(ptk_, frame + 14, 4 + 95 + bytes, frame + kMicAt);
    FrameKey key{};
    if (state_ == State::Up) key.bytes = ptk_ + 32;
    send_(context_, FrameKind::Data, {frame, kDataAt + bytes}, key, kAnswerMs);
}

unsigned AccessPoint::group_key_data(uint8_t *out) const noexcept {
    Writer data{out};
    data.add({0xdd, 22, 0, 0x0f, 0xac, 1, gtk_index_, 0});
    data.add(gtk_);
    if (sae()) {
        data.add({0xdd, 28, 0, 0x0f, 0xac, 9, 4, 0, 0, 0, 0, 0, 0, 0});
        data.add(igtk_);
    }
    return data.count;
}

void AccessPoint::send_message1() noexcept {
    send_key(kPairwise | kAck, anonce_, {});
}

void AccessPoint::send_message3() noexcept {
    uint8_t data[kKeyDataMax];
    Writer writer{data};
    writer.add(rsn_element(network_->security));
    writer.add(rsnx_element(network_->security));
    const unsigned bytes = writer.count + group_key_data(data + writer.count);
    send_key(kPairwise | kInstall | kAck | kMic | kSecure | kEncrypted, anonce_,
             {data, pad_key_data(data, bytes)});
}

void AccessPoint::send_group_message() noexcept {
    uint8_t data[kKeyDataMax];
    send_key(kAck | kMic | kSecure | kEncrypted, nullptr, {data, pad_key_data(data, group_key_data(data))});
}

void AccessPoint::receive_key(ByteView frame, uint64_t now_us) noexcept {
    if (frame.count < kDataAt || frame.bytes[15] != 3) return;
    const ByteView data{frame.bytes + kDataAt, net_u16(frame.bytes + kDataBytesAt)};
    if (data.count > frame.count - kDataAt || !same_bytes(frame.bytes + kReplayAt, replay_, 8)) return;
    const uint16_t info = net_u16(frame.bytes + kInfoAt);
    if (!(info & kMic) || (info & kAck)) return;
    if ((info & kPairwise) && state_ == State::Message1) {
        const auto *snonce = frame.bytes + kNonceAt;
        uint8_t ptk[48];
        if (sae()) {
            uint8_t context[76];
            const bool ap_first = less(network_->bssid, station_, 6), own_first = less(anonce_, snonce, 32);
            mem_copy(context, ap_first ? network_->bssid : station_, 6);
            mem_copy(context + 6, ap_first ? station_ : network_->bssid, 6);
            mem_copy(context + 12, own_first ? anonce_ : snonce, 32);
            mem_copy(context + 44, own_first ? snonce : anonce_, 32);
            kdf_sha256(pmk_, "Pairwise key expansion", context, sizeof(context), ptk, 384);
        } else {
            Wpa2Supplicant::derive_ptk(pmk_, network_->bssid, station_, anonce_, snonce, ptk);
        }
        // A wrong password shows here. The access point says nothing and asks again.
        if (!mic_matches(frame, ptk) || data.count != association_bytes_ ||
            !same_bytes(data.bytes, association_ies_, data.count)) {
            ++bad_mics_;
            return;
        }
        mem_copy(ptk_, ptk, sizeof(ptk_));
        ptk_known_ = true;
        state_ = State::Message3;
        tries_ = 1;
        sent_us_ = now_us;
        send_message3();
        return;
    }
    if (!ptk_known_) return;
    if (!mic_matches(frame, ptk_)) {
        ++bad_mics_;
    } else if ((info & kPairwise) && state_ == State::Message3) {
        state_ = State::Up;
        rekeyed_us_ = now_us;
    } else if (!(info & kPairwise) && rekeying_) {
        rekeying_ = false;
        ++rekeys_;
    }
}

void AccessPoint::receive(ByteView frame, const FrameKey &key, uint64_t now_us) noexcept {
    if (state_ < State::Message1 || state_ == State::Gone || frame.count < 14) return;
    const bool eapol = net_u16(frame.bytes + 12) == 0x888e;
    const bool secured = network_->security != Security::Open;
    const bool readable = !key.bytes || (state_ == State::Up && same_bytes(key.bytes, ptk_ + 32, 16));
    if (!readable || (secured && !eapol && !key.bytes)) {
        ++undecryptable_;
        return;
    }
    if (eapol) {
        if (secured) receive_key(frame, now_us);
        return;
    }
    if (state_ != State::Up) return;
    uint8_t reply[kStationFrameMax];
    const unsigned bytes = host_reply(frame, network_->bssid, reply);
    FrameKey own{};
    if (secured) own.bytes = ptk_ + 32;
    if (bytes) send_(context_, FrameKind::Data, {reply, bytes}, own, 1);
}

void AccessPoint::tick(uint64_t now_us) noexcept {
    if (state_ < State::Message1 || state_ == State::Gone) return;
    if (state_ != State::Up || rekeying_) {
        const uint64_t wait = (tries_ == 1 ? kFirstRepeatMs : kRepeatMs) * 1000ull;
        if (now_us - sent_us_ < wait) return;
        if (tries_ == kTries) {
            deauthenticate(rekeying_ ? kReasonGroupTimeout : kReasonHandshakeTimeout);
            return;
        }
        ++tries_;
        sent_us_ = now_us;
        if (state_ == State::Message1)
            send_message1();
        else if (state_ == State::Message3)
            send_message3();
        else
            send_group_message();
        return;
    }
    const bool secured = network_->security != Security::Open;
    if (secured && network_->rekey_s && now_us - rekeyed_us_ >= network_->rekey_s * 1000000ull) {
        rekeyed_us_ = sent_us_ = now_us;
        rekeying_ = true;
        tries_ = 1;
        new_group_key();
        send_group_message();
        return;
    }
    if (now_us - announced_us_ < kAnnounceUs) return;
    announced_us_ = now_us;
    uint8_t arp[42]{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 8, 6, 0, 1, 8, 0, 6, 4, 0, 1};
    mem_copy(arp + 6, network_->bssid, 6);
    mem_copy(arp + 22, network_->bssid, 6);
    mem_copy(arp + 28, kSimHostIp, 4);
    mem_copy(arp + 38, kSimHostIp, 4);
    FrameKey key{};
    if (secured) key = {gtk_, true, gtk_index_, ++group_number_};
    send_(context_, FrameKind::Data, {arp, sizeof(arp)}, key, 1);
}

} // namespace malum::wifi_native::sim
