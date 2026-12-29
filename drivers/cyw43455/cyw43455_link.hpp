#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "cyw43455_firmware.hpp"
#include "cyw43455_reports.hpp"
#include "cyw43455_scan.hpp"
#include "cyw43455_station.hpp"
#include "wifi_radio.hpp"
#include "wifi_sdio_dat1.hpp"

namespace malum::wifi_native {

static_assert(kTxHeadroom >= kStationFrameHead && !((kTxHeadroom - kStationFrameHead) % 8) &&
              kTxRoom - kTxHeadroom + kStationFrameHead >=
                  sdpcm_round_block(kStationFrameHead + kStationFrameMax));

class ControlLink final : public RadioLink {
  public:
    explicit ControlLink(Backplane &bus) noexcept : bus_(bus) {}
    ~ControlLink();
    ControlLink(const ControlLink &) = delete;
    ControlLink &operator=(const ControlLink &) = delete;

    bool ready(uint32_t core) noexcept;
    using ReceiveData = void (*)(void *, ByteView);
    using ExternalAuth = void (*)(void *, Authentication, ByteView);
    using RoamStarted = void (*)(void *);
    using DuringScan = bool (*)(void *);
    bool prepare_station(ReceiveData receive, ExternalAuth auth, RoamStarted roam, void *context) noexcept;
    // Before prepare_station(): the malum_wifi_fast bits that are firmware settings.
    void set_fast(uint32_t options) noexcept { fast_ = options; }
    // Before prepare_station(): the malum_wifi_diag bits.
    void set_diagnostics(uint32_t options) noexcept { diagnostics_ = options; }
    void set_counters(LinkCounters &counters) noexcept { counters_ = &counters; }
    void set_during_scan(DuringScan during, void *context) noexcept {
        during_scan_ = during;
        during_scan_context_ = context;
    }

    Station station() const noexcept override { return station_; }
    const uint8_t *bssid() const noexcept override { return bssid_; }
    uint16_t last_disconnect_reason() const noexcept override { return last_disconnect_reason_; }
    bool last_disconnect_deauth() const noexcept override { return last_disconnect_deauth_; }
    bool service() noexcept override;
    // Ported from Pectin (github.com/Cosmo/pectin, e46f20bc) by FynnHicken; MIT license.
    bool has_rx_pending() const noexcept { return drain_; }
    unsigned frames_received() const noexcept override { return frames_received_; }
    ByteView ssid() const noexcept override { return {station_ssid_, station_ssid_bytes_}; }
    bool scan(ScanReport report, void *context, ScanCompletion *completion,
              const ScanTarget *target) noexcept override {
        return scan(nullptr, report, context, completion, target);
    }
    // With `dat1` the scan sleeps until the chip raises its interrupt.
    bool scan(sdio::Dat1Interrupt *dat1, ScanReport report, void *context, ScanCompletion *completion,
              const ScanTarget *target) noexcept;
    void read_channels(native::FirmwareScanChannels &channels) noexcept override;
    bool set_country(const char country[3]) noexcept override;
    bool join(const JoinParameters &network) noexcept override;
    bool disconnect() noexcept override;
    ByteView last_assoc_rsn() const noexcept override { return {assoc_rsn_, assoc_rsn_len_}; }
    unsigned association_rsn(uint8_t *out, uint8_t *rsnxe, unsigned &rsnxe_bytes) noexcept override;
    bool send_sae(ByteView frame, const StationBss &bss) noexcept override;
    bool finish_sae(const uint8_t *pmkid) noexcept override;
    void abandon(uint16_t reason) noexcept override;
    bool firmware_sae_pwe() const noexcept override { return sae_pwe_; }
    bool set_ccmp_key(bool pairwise, unsigned index, const uint8_t *key,
                      const uint8_t *rsc) noexcept override;
    bool clear_keys() noexcept override;
    bool authorize() noexcept override;
    Tx send_data(ByteView packet) noexcept override;
    Tx send_in_place(uint8_t *room, size_t bytes) noexcept override {
        return send_data_in_place(room + kTxHeadroom - kStationFrameHead, bytes);
    }
    bool confirm_wpa2_roam(StationBss &bss, uint8_t *request_rsn, unsigned &request_bytes,
                           ScanReport on_selected, void *selected_context) noexcept override;
    bool read_rssi(int16_t &dbm) noexcept override;
    bool read_noise(int16_t &dbm) noexcept override;
    bool read_rate(uint32_t &mbps) noexcept override;
    bool read_rate_details(RateDetails &rate) noexcept override;
    bool read_tx_power(uint8_t &quarter_dbm) noexcept override;
    bool read_totals(FirmwareTotals &totals) noexcept override;
    bool set_radio_power(bool on) noexcept override;
    bool set_cur_etheraddr(const uint8_t mac[6]) noexcept override;

    // The rate word of the last data frame. Only reads.
    bool read_rate_word(uint32_t &word) noexcept;
    bool sae() const noexcept { return sae_; }
    bool own_handshake() const noexcept { return own_handshake_; }
    const uint8_t *eapol_peer() const noexcept { return station_ == Station::Roaming ? roam_peer_ : bssid_; }
    // Zero-extra-copy path: `frame` must hold at least sdpcm_round_block(kStationFrameHead + kStationFrameMax)
    // bytes with the Ethernet payload already placed at `frame + kStationFrameHead`.
    Tx send_data_in_place(uint8_t *frame, size_t payload_bytes) noexcept;
    bool iovar(uint32_t command, const char *name, uint8_t *data, uint32_t bytes,
               bool allow_short = false) noexcept {
        return exchange(command, command == kSetIovar, name, data, bytes, allow_short);
    }

  private:
    bool poll(uint32_t &signals, uint32_t &mailbox) noexcept;
    bool receive(SdpcmHeader &header) noexcept;
    bool exchange(uint32_t command, bool set, const char *name, uint8_t *data, uint32_t bytes,
                  bool allow_short, ByteView selector = {}, uint32_t *read_bytes = nullptr) noexcept;
    bool receive_glom(ByteView descriptor) noexcept;
    void update_credits(const SdpcmHeader &header) noexcept;
    void dispatch(ByteView body, unsigned channel) noexcept;
    void receive_event(ByteView body) noexcept;
    Backplane &bus_;
    bool enable_sae_events() noexcept;
    void log_sae_configuration() noexcept;
    ByteView read_chanspecs(uint8_t *data, uint32_t capacity) noexcept;
    bool read_channel_info(uint16_t chanspec, uint32_t &info) noexcept;
    bool station_iovar(const char *name, uint32_t value) noexcept;
    bool read_bssid(uint8_t *current) noexcept;
    void station_event(const FirmwareEvent &event) noexcept;
    bool send_join() noexcept;
    bool join_again() noexcept;
    void tune_radio() noexcept;
    void stop_scan(bool version2) noexcept;
    void log_counters(ByteView raw) noexcept;
    uint32_t fast_ = 0;
    uint32_t diagnostics_ = 0;
    uint32_t last_counters_[kFirmwareCounterBytes / 4]{};
    LinkCounters own_counters_{};
    LinkCounters *counters_ = &own_counters_;
    DuringScan during_scan_ = nullptr;
    void *during_scan_context_ = nullptr;
    bool totals_logged_ = false;
    unsigned frames_received_ = 0;
    uint32_t core_ = 0;
    ReceiveData input_ = nullptr;
    ExternalAuth external_auth_ = nullptr;
    RoamStarted roam_started_ = nullptr;
    void *input_context_ = nullptr;
    Station station_ = Station::Idle;
    uint8_t bssid_[6]{};
    uint8_t roam_peer_[6]{};
    // The join in progress, for sending it again.
    uint8_t join_request_[70]{};
    uint8_t join_tries_ = 0;
    bool join_retry_ = false;
    uint64_t join_began_us_ = 0;
    unsigned association_generation_ = 0;
    bool sae_ = false, sae_started_ = false, sae_pwe_ = false;
    bool open_ = false, own_handshake_ = false;
    bool rate_word_refused_ = false; // In this connection.
    uint8_t assoc_rsn_[kRsnIeMax]{};
    size_t assoc_rsn_len_ = 0;
    uint16_t last_disconnect_reason_ = 0;
    bool last_disconnect_deauth_ = true;
    unsigned sae_event_logs_ = 0;
    uint8_t station_ssid_[32];
    unsigned station_ssid_bytes_ = 0;
    uint32_t mgmt_id_ = 0;
    bool pairwise_key_ = false;
    uint8_t group_keys_ = 0;
    ScanReport scan_report_ = nullptr;
    void *scan_context_ = nullptr;
    uint16_t scan_id_ = 0x1233;
    bool global_flow_ = false;
    uint8_t priority_flow_ = 0;
    uint8_t *control_tx_ = nullptr;
    uint8_t *rx_ = nullptr;
    uint8_t *glom_rx_ = nullptr;
    uint32_t firmware_status_ = 0;
    uint8_t sequence_ = 0;
    uint8_t credit_ = 4;
    uint16_t request_ = 0;
    bool drain_ = false;
    // Ported from Pectin (github.com/Cosmo/pectin, 0a64020a) by Cosmo; MIT license.
    bool halted_ = false;
    bool scan_pending_ = false;
    uint32_t scan_status_ = 0;
    unsigned scan_reports_ = 0;
    unsigned scan_invalid_ = 0;
    int16_t strongest_rssi_ = -128;
    uint16_t strongest_chanspec_ = 0;
};

} // namespace malum::wifi_native
