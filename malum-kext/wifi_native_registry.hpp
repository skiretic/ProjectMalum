#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "vma2_kpi.hpp"
#include "wifi_tx_rings.hpp"
#include "wifi_radio.hpp"
#include "wifi_native_channels.hpp"
#include "wifi_native_wcl_join.hpp"
#include "wifi_native_wcl_kernel.hpp"
#include "wifi_native_wcl_scan.hpp"

struct IOSkywalkPacket;
struct IOSkywalkPacketBufferPool;
struct IOSkywalkRxCompletionQueue;
struct IOSkywalkTxCompletionQueue;

namespace malum::wifi_native::native {

struct PendingCipherKey {
    uint32_t cipher_type;
    uint32_t key_len;
    uint16_t key_flags;
    uint16_t key_index;
    uint8_t key_data[64];
    uint8_t key_ea[6];
};

struct StationEndpoint {
    static constexpr unsigned kKeyRingSize = 8;
    static constexpr unsigned kTxQueues = 4, kTxRingSize = 128;

    RadioLink *radio;
    RadioDevice *device;
    const RadioIdentity *identity;
    IOLock *lock;
    uint8_t address[6];
    uint8_t radio_address[6];
    uint8_t pending_address[6];
    bool mac_pending;
    bool accepting;
    bool radio_up;
    bool power_pending;
    bool power_target;
    bool announce_pending;
    bool country_pending;
    char pending_country[3];
    bool scan_pending;
    bool scan_running;
    bool scan_abort_pending;
    bool join_pending;
    bool leave_pending;
    bool leave_involuntary;
    bool join_abort_pending;
    bool link_up_done;
    bool associated;
    bool connected;
    bool connect_complete_sent;
    FirmwareScanChannels channels;
    StationBss active_bss;
    uint8_t active_beacon[kWclBeaconBytesMax];
    size_t active_beacon_len;
    uint8_t active_rsn[64];
    size_t active_rsn_len;
    int16_t cached_rssi;
    int16_t cached_noise;
    bool quiet_when_connected; // malum_wifi_diag
    uint32_t cached_rate_mbps;
    RateDetails rate; // Valid with rate_known, which each connection starts without.
    bool rate_known;
    uint8_t tx_quarter_dbm;       // The radio's setting, 0 until read.
    uint8_t board_quarter_dbm[2]; // Calibrated maximum for 2.4 and 5 GHz.
    bool large_pool;
    uint64_t tx_packets;
    uint64_t rx_packets;
    uint8_t scan_request[kWclScanRequestBytes];
    uint8_t scan_event[kWclBeaconBytesMax];
    uint8_t join_request[kWclAssociateBytes];
    PendingCipherKey key_ring[kKeyRingSize];
    unsigned key_head;
    unsigned key_tail;
    uint8_t cached_pmk[64];
    unsigned cached_pmk_len;
    bool cached_pmk_passphrase;
    bool cached_sae_password; // cached_pmk holds a WPA3 password instead of a key.
    bool wpa3;                // malum_wifi_wpa3
    WclKernelTarget wcl;
    ::IOSkywalkPacketBufferPool *pool;
    ::IOSkywalkRxCompletionQueue *rx;
    ::IOSkywalkTxCompletionQueue *tx;
    TxRings<::IOSkywalkPacket, kTxQueues, kTxRingSize> tx_waiting;
};

bool start_mac80211_service(StationEndpoint &station) noexcept;
bool publish_mac80211_availability(bool available) noexcept;
// Fills in Apple's side of the interface once macOS can use it. From any thread.
bool station_target(WclKernelTarget &target) noexcept;
void service_mac80211_scan(StationEndpoint &station) noexcept;
void stop_mac80211_requests(StationEndpoint &station) noexcept;
// Shows the counters on the Wi-Fi interface in the IORegistry. `in_use`: the malum_wifi_fast bits in effect.
void publish_link_counters(const LinkCounters &counters, uint32_t in_use) noexcept;

struct StationOptions {
    bool busy;                 // No rest while frames move, received frames handed over in groups.
    bool large_pool;           // 2048 instead of 512 packet buffers.
    bool quiet_when_connected; // Answer scans with nothing while connected.
    bool ask_noise;            // Ask for the noise level once a second.
    bool wpa3;                 // Offer WPA3-Personal.
};
// Starts the radio, then registers the interface from a thread of its own. Takes the radio over: after a failure it is
// disposed of. One radio per boot.
bool start_native_station(RadioDevice &radio, const StationOptions &options) noexcept;

} // namespace malum::wifi_native::native
