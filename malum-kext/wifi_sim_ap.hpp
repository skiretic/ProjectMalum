#pragma once
/* A made-up access point for one station: authentication, association, the 4-way handshake, new group keys, and a small
 * host behind it. The other end of what wifi_native_sae.cpp and wifi_native_wpa2.cpp do. For tests and for bringing up
 * the Apple side without a radio; it protects nothing.
 *
 * Everything it sends goes to SimSend with a delay, everything it hears comes in with the key the frame was encrypted
 * with. A frame with the wrong key is lost, as on the air. */

#include "wifi_native_sae.hpp"
#include "wifi_native_wpa2.hpp"

namespace malum::wifi_native::sim {

enum class Security : uint8_t { Open, Wpa2, Wpa3 };

enum class Trait : uint8_t {
    None,
    Hidden,      // Answers only when asked by name.
    Silent,      // Sends beacons but answers nothing.
    Full,        // Refuses the association.
    Vanishes,    // Goes out of range some time after the association, and comes back.
    BreaksRadio, // The radio itself dies some time after the association.
};

struct Network {
    const char *name;
    const char *password;
    Security security;
    Trait trait;
    uint8_t bssid[6];
    uint16_t chanspec;
    int16_t rssi;
    uint16_t rekey_s; // Seconds between new group keys. 0: never.
};

// The key a frame was encrypted with. No bytes: not encrypted.
struct FrameKey {
    const uint8_t *bytes = nullptr;
    bool group = false;
    uint8_t index = 0;
    uint64_t number = 0; // Packet number, for group keys.
};

enum class FrameKind : uint8_t {
    Authentication,      // The body, from the algorithm number on.
    AssociationResponse, // Two bytes: the status code.
    Deauthentication,    // Two bytes: the reason code.
    Data,                // An Ethernet frame.
};

using SimSend = void (*)(void *, FrameKind, ByteView, const FrameKey &, unsigned delay_ms);

inline constexpr uint8_t kSimHostIp[4]{10, 77, 0, 1}, kSimStationIp[4]{10, 77, 0, 2};

// Answers ARP requests, pings and DHCP as 10.77.0.1. Returns the bytes of the reply, or 0. `out` holds
// kStationFrameMax bytes.
unsigned host_reply(ByteView frame, const uint8_t mac[6], uint8_t *out) noexcept;

// The elements of a beacon: `out` holds kBeaconMax bytes. `show_name` puts the network's name in.
inline constexpr unsigned kBeaconMax = 256;
unsigned beacon_elements(const Network &network, bool show_name, uint8_t *out) noexcept;
ByteView rsn_element(Security security) noexcept;
ByteView rsnx_element(Security security) noexcept;
ByteView text(const char *string) noexcept;
// The WPA2 key of a passphrase (PBKDF2, 4096 rounds).
void passphrase_key(ByteView password, ByteView ssid, uint8_t out[32]) noexcept;
// RFC 3394. `out` gets bytes + 8.
void aes_key_wrap(const uint8_t kek[16], const uint8_t *plain, size_t bytes, uint8_t *out) noexcept;

class AccessPoint {
  public:
    using Random = native::SaeExchange::Random;

    void begin(const Network &network, const uint8_t station[6], Random random, SimSend send,
               void *context) noexcept;
    void end() noexcept;

    void authentication(ByteView body) noexcept;
    // `ies`: RSNE and RSNXE of the request. `pmkid`: the one the station names, or null.
    void associate(ByteView ies, const uint8_t *pmkid, uint64_t now_us) noexcept;
    void receive(ByteView frame, const FrameKey &key, uint64_t now_us) noexcept;
    void tick(uint64_t now_us) noexcept;

    bool up() const noexcept { return state_ == State::Up; } // Data passes.
    // What went wrong on the station's side, for tests.
    unsigned undecryptable() const noexcept { return undecryptable_; }
    unsigned bad_mics() const noexcept { return bad_mics_; }
    unsigned rekeys() const noexcept { return rekeys_; }

  private:
    enum class State : uint8_t { Idle, Committed, Authenticated, Message1, Message3, Up, Gone };
    static constexpr unsigned kTries = 4;

    void send_key(uint16_t info, const uint8_t *nonce, ByteView key_data) noexcept;
    void send_message1() noexcept;
    void send_message3() noexcept;
    void send_group_message() noexcept;
    void new_group_key() noexcept;
    unsigned group_key_data(uint8_t *out) const noexcept;
    void receive_key(ByteView frame, uint64_t now_us) noexcept;
    bool mic_matches(ByteView frame, const uint8_t kck[16]) const noexcept;
    void mic(const uint8_t kck[16], const uint8_t *data, size_t bytes, uint8_t out[16]) const noexcept;
    void deauthenticate(uint16_t reason) noexcept;
    bool sae() const noexcept { return network_->security == Security::Wpa3; }

    const Network *network_ = nullptr;
    Random random_ = nullptr;
    SimSend send_ = nullptr;
    void *context_ = nullptr;
    State state_ = State::Idle;
    bool rekeying_ = false;
    unsigned tries_ = 0;
    uint64_t sent_us_ = 0, rekeyed_us_ = 0, announced_us_ = 0;
    unsigned undecryptable_ = 0, bad_mics_ = 0, rekeys_ = 0;

    native::SaeExchange exchange_;
    uint8_t station_[6]{};
    uint8_t pmk_[32]{};
    uint8_t association_ies_[kRsnIeMax + kRsnxeMax]{};
    size_t association_bytes_ = 0;
    uint8_t anonce_[32]{};
    uint8_t ptk_[48]{}; // KCK, KEK, TK.
    bool ptk_known_ = false;
    uint8_t replay_[8]{};
    uint8_t gtk_[16]{}, igtk_[16]{};
    uint8_t gtk_index_ = 1;
    uint64_t group_number_ = 0;
};

} // namespace malum::wifi_native::sim
