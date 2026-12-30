#pragma once
/* The line between macOS's Wi-Fi and a radio.
 *
 * Above it (wifi_native_*): the objects in Apple's IO80211 and Skywalk families, macOS's scan, join and leave
 * requests, the choice of the access point, the WPA2 and WPA3 handshakes, the packet queues. Nothing there knows a chip.
 * Below it: one RadioDevice with its RadioLink. cyw43455_radio.cpp drives the Raspberry Pi 5's CYW43455, wifi_sim_radio.cpp
 * makes networks up, mt6893_wifi_mac.hpp says what a chip without a full MAC in its firmware needs in addition.
 *
 * Threads. Everything is called by one thread at a time: by the caller of start_native_station() until that
 * returns, then by the Wi-Fi worker. Only RadioDevice::wake() comes from other threads. The radio calls the functions of
 * RadioEvents only from inside a call of the worker (service(), scan(), or a query that has to receive while it
 * waits), never from an interrupt.
 *
 * Time. The worker does everything for the interface, so no call may take longer than its bound: 300 ms, unless said
 * otherwise. A call that fails changes nothing the caller has to undo.
 *
 * Frames are Ethernet frames in both directions, 14 to kStationFrameMax bytes. The radio converts from and to 802.11,
 * encrypts, retries, aggregates, and hands received frames over in order and without duplicates.
 *
 * Channels are 16-bit chanspecs, the encoding of macOS's own requests: bits 15:14 band (0 = 2.4 GHz, 3 = 5 GHz), 13:11
 * width (2 = 20, 3 = 40, 4 = 80, 5 = 160 MHz), 10:8 which 20 MHz part is the primary channel, counted from the
 * lowest, 7:0 centre channel. */

#include "wifi_80211.hpp"
#include "wifi_link_report.hpp"
#include "wifi_native_channels.hpp"

namespace malum::wifi_native {

inline constexpr unsigned kScanMaxChannels = 400;
inline constexpr unsigned kScanMaxSsids = 10;
inline constexpr unsigned kTxHeadroom = 32, kTxRoom = 2048; // For RadioLink::send_in_place().

struct ScanTarget {
    bool active; // Ask by name. Otherwise only listen: never send on a channel without kChannelActive.
    const uint16_t *channels; // 20 MHz chanspecs. None: every channel the country allows.
    unsigned channel_count;
    const ByteView *ssids;
    unsigned ssid_count;
};

// How a scan ended. The status is 0, or a D11 event status that macOS is told: 1 failed, 4 stopped.
struct ScanCompletion {
    bool received;
    uint32_t firmware_status;
    bool stopped; // RadioEvents::during_scan ended it.
};

// ScanBss views borrow the receive buffer until the callback returns.
using ScanReport = void (*)(void *, const ScanBss &);

// The last data frame that was sent. Only 802.11n and 802.11ac rates have an index.
struct RateDetails {
    uint8_t mcs, streams;
    uint16_t mhz, guard_ns;
    bool vht;
};

// Counted since boot, across radio restarts. Published on the Wi-Fi interface about once a second.
struct LinkCounters {
    uint64_t frames, gloms, glom_frames;
    uint64_t tx_blocked, tx_dropped, rx_no_buffer, rx_refused;
    uint64_t scans, scans_stopped, longest_scan_ms;
    uint64_t stale_replies, longest_query_us;
    uint64_t restarts, links_lost;
    uint64_t start_tries;             // Starts of the radio, good or not, in all.
    uint64_t join_tries;              // Join commands sent, repeats included.
    uint64_t short_tries, long_tries; // The retry limits, as read back. 0: no answer.
};

// Associate with this one access point. The views are borrowed during join().
struct JoinParameters {
    ByteView ssid;
    ByteView rsn;          // Our RSNE for the association request. Empty for an open network.
    const StationBss &bss; // From the scan that join_network() has just done.
    bool open, sae;
    bool own_handshake; // This driver answers the 4-way handshake. Otherwise macOS does.
};

class RadioLink {
  public:
    /* Idle -> join() -> Joining -> Associated -> authorize() -> Connected
     *
     * Associated: the access point has accepted the association. An open network goes to Connected at once. On all
     *     others only EAPOL frames pass, both ways and unencrypted while there is no pairwise key.
     * Connected: data passes.
     * Roaming: the radio itself has moved to another access point of the network and called roam_started. It
     *     stays here until confirm_wpa2_roam() or disconnect(). A radio that never does this never uses the state.
     * Failed: the join did not work or the link is gone, see last_disconnect_reason(). The state stays until
     *     disconnect().
     * The worker looks at the state after each service(); a state that lasts for less than one pass is lost, except
     * that Associated may be skipped. */
    enum class Station : uint8_t { Idle, Joining, Associated, Connected, Roaming, Failed };
    // Blocked: no room now, offer the frame again. Failed: the frame is lost.
    enum class Tx : uint8_t { Sent, Blocked, Failed };
    // For RadioEvents::authentication.
    enum class Authentication : unsigned { Begin = 1, Frame = 2, Stop = 3 };

    virtual Station station() const noexcept = 0;
    // The access point of the join in progress or of the link.
    virtual const uint8_t *bssid() const noexcept = 0;
    // An 802.11 reason code. 15 tells macOS that the password may be wrong.
    virtual uint16_t last_disconnect_reason() const noexcept = 0;
    virtual bool last_disconnect_deauth() const noexcept = 0; // Deauthenticated, not disassociated.

    // One pass: takes received frames (at most 64) and events, runs timers. False means that the radio is dead and has
    // to be started again.
    virtual bool service() noexcept = 0;
    // Frames received so far. Unchanged across service() means there was nothing to do.
    virtual unsigned frames_received() const noexcept = 0;

    /* Scans and reports each beacon or probe response; one access point may be reported several times. Returns when the
     * scan is over, which can take 10 s, and calls RadioEvents::during_scan all the time, so that traffic of an
     * existing link goes on. When that returns false the scan stops. False if it did not run to its end. */
    virtual bool scan(ScanReport report, void *context, ScanCompletion *completion,
                      const ScanTarget *target) noexcept = 0;
    // The channels the country allows, each once and 20 MHz wide, and the country. Leaves count at 0 on failure.
    virtual void read_channels(native::FirmwareScanChannels &channels) noexcept = 0;
    virtual bool set_country(const char country[3]) noexcept = 0;

    // Starts to associate and returns. The result shows in station(), within 10 s: a radio gives up by itself.
    virtual bool join(const JoinParameters &network) noexcept = 0;
    // Ends the link or the join in progress, erases all keys and goes to Idle. Also valid in Idle.
    virtual bool disconnect() noexcept = 0;
    // The name of the network. Only asked for after a roam, so a radio that never roams needs none.
    virtual ByteView ssid() const noexcept { return {}; }
    // The RSNE passed to join().
    virtual ByteView last_assoc_rsn() const noexcept = 0;
    // The RSNE and RSNXE that were really in the last association request: message 2 of the handshake has to repeat
    // them. Returns the bytes of the RSNE, at most kRsnIeMax, or 0 if they are not known.
    virtual unsigned association_rsn(uint8_t *rsn, uint8_t *rsnxe, unsigned &rsnxe_bytes) noexcept = 0;

    /* WPA3. After join() with `sae` the radio calls authentication(Begin) once it can send to the access point. This
     * driver then exchanges authentication frames: bodies from the algorithm number on, sent with send_sae() and
     * received with authentication(Frame). At the end it calls finish_sae(), with the PMKID if the password
     * was accepted, and the radio goes on to associate. abandon() gives up at any point before that. */
    virtual bool send_sae(ByteView frame, const StationBss &bss) noexcept = 0;
    virtual bool finish_sae(const uint8_t *pmkid) noexcept = 0;
    virtual void abandon(uint16_t reason) noexcept = 0;
    // The association request tells the access point that this station can do SAE hash-to-element.
    virtual bool firmware_sae_pwe() const noexcept = 0;

    /* 16-byte keys. Pairwise: index 0, CCMP-128. Group: 0 to 3 CCMP-128, 4 and 5 the BIP-CMAC-128 key for broadcast
     * management frames. `key` null removes the key. `rsc` is the number of the last frame sent with a group key,
     * 6 bytes little-endian: older frames are replays. A new pairwise key starts its own numbers at 0. */
    virtual bool set_ccmp_key(bool pairwise, unsigned index, const uint8_t *key,
                              const uint8_t *rsc) noexcept = 0;
    virtual bool clear_keys() noexcept = 0;
    // The handshake is complete: Connected from here on. False while a key is missing.
    virtual bool authorize() noexcept = 0;

    // Takes a copy of the frame. EAPOL frames are allowed from Joining on, others only in Connected.
    virtual Tx send_data(ByteView packet) noexcept = 0;
    // The same for a frame at room + kTxHeadroom. A radio may write into all kTxRoom bytes around it, which saves it the copy.
    virtual Tx send_in_place(uint8_t *room, size_t bytes) noexcept {
        return send_data({room + kTxHeadroom, bytes});
    }

    // After roam_started: checks the new access point, removes the old keys, fills in what a scan would have found and
    // goes to Associated. `on_selected` gets the new access point's beacon.
    virtual bool confirm_wpa2_roam(StationBss &, uint8_t *, unsigned &, ScanReport, void *) noexcept {
        return false;
    }

    // Measurements for macOS. False: not known, which macOS is then told; never a made-up value.
    virtual bool read_rssi(int16_t &dbm) noexcept = 0;
    virtual bool read_noise(int16_t &dbm) noexcept = 0;
    virtual bool read_rate(uint32_t &mbps) noexcept = 0;
    virtual bool read_rate_details(RateDetails &rate) noexcept = 0;
    virtual bool read_tx_power(uint8_t &quarter_dbm) noexcept = 0;
    // Beacons count here. Without them macOS leaves a silent network after 60 s.
    virtual bool read_totals(FirmwareTotals &totals) noexcept = 0;

    // The transmitter and receiver, not the chip's supply. The radio starts with them on.
    virtual bool set_radio_power(bool on) noexcept = 0;
    // Our own address, unicast. Only called without a link.
    virtual bool set_cur_etheraddr(const uint8_t mac[6]) noexcept = 0;

  protected:
    ~RadioLink() = default;
};

struct RadioEvents {
    void *context;
    // A frame for macOS or an EAPOL frame. The view is borrowed until this returns.
    void (*received)(void *, ByteView);
    void (*authentication)(void *, RadioLink::Authentication, ByteView);
    void (*roam_started)(void *);
    // Called over and over while a scan waits for results. It rests between passes itself. False ends the scan.
    bool (*during_scan)(void *);
    LinkCounters *counters;
};

// The names macOS and the logs show for a radio.
struct RadioIdentity {
    const char *controller_class, *interface_class; // Unique in the kernel.
    const char *name;                               // Short, for buffer pools and log pipes.
    const char *faults;
    const char *driver_version, *hardware_version;
};

// How long the worker may rest. Active: a join in progress, or traffic in the last 50 ms. Linked: connected and quiet.
// Idle: switched on, no link.
enum class Pace : uint8_t { Active, Linked, Idle, Off };

class RadioDevice {
  public:
    virtual const RadioIdentity &identity() const noexcept = 0;
    virtual RadioLink &link() noexcept = 0;

    // Powers the chip up, loads its firmware and makes it ready to scan and join; fills in its permanent address. May
    // take 10 s. After false or stop() it can be called again.
    virtual bool start(const RadioEvents &events, uint8_t (&address)[6]) noexcept = 0;
    // Powers the chip off. All transfers have ended when this returns. link() is Idle afterwards.
    virtual void stop() noexcept = 0;
    // Stops, if needed, and frees the object. The last call.
    virtual void dispose() noexcept = 0;

    // The worker is about to begin with its passes, after the first start() and after each restart. Interrupts can be
    // switched on here.
    virtual void begin_work() noexcept {}
    // Before each pass and each round of a scan.
    virtual void begin_pass() noexcept {}
    // Rests until the radio has something to do, wake() is called, or a time that suits the pace is over: for a radio
    // that has to be polled, milliseconds. `moved`: the last pass read or sent something. False is an error of the
    // radio; the next service() reports it.
    virtual bool rest(Pace pace, bool moved) noexcept = 0;
    // Ends a rest() or the next one, from any thread but not from an interrupt. Called with the station's lock held, so
    // it must not call back.
    virtual void wake() noexcept = 0;

    // True: a start() that fails is tried again, each time from no power, and after that whenever the user switches Wi-Fi
    // on. start() then fills in the address also when it fails, and link().read_channels() works without the radio.
    virtual bool can_try_again() const noexcept { return false; }

    // The calibrated maximum transmit power for 2.4 and 5 GHz in quarter dBm. 0: not known.
    virtual void board_power(uint8_t (&quarter_dbm)[2]) noexcept { quarter_dbm[0] = quarter_dbm[1] = 0; }
    // Published as MalumWifiFastInUse.
    virtual uint32_t options_in_use() noexcept { return 0; }

  protected:
    ~RadioDevice() = default;
};

// Lower ranks win. UINT32_MAX excludes the access point.
using CandidateRank = uint32_t (*)(void *, const ScanBss &) noexcept;

// One step of the search for a network to join. No channels means all of them. Passive listens for beacons,
// active asks for the network by name, which a hidden network needs.
struct JoinScan {
    const uint16_t *channels;
    unsigned count;
    bool active;
};

struct NetworkSearch {
    const uint8_t *wanted_bssid = kAnyBssid;
    CandidateRank rank = nullptr;
    void *rank_context = nullptr;
    ScanReport on_selected = nullptr; // Called for each better match; the last one is `bss`.
    void *selected_context = nullptr;
    const JoinScan *scans = nullptr; // None: listen on every channel.
    unsigned scan_count = 0;
};

// The WPA2 key, or the password of a WPA3 network. WPA2 needs the finished key: `passphrase` is for WPA3 only. Without a
// key macOS does the handshake.
struct NetworkKey {
    const uint8_t *bytes = nullptr;
    unsigned count = 0;
    bool passphrase = false;
};

// Ends the present link, looks for the network step by step and joins the best access point found. The result goes to
// `bss`. False if there is none or the radio refuses.
bool join_network(RadioLink &radio, ByteView ssid, ByteView rsn, bool open, bool sae, const NetworkKey &key,
                  const NetworkSearch &search, StationBss &bss) noexcept;

// What a scan or a roam found out about an access point.
void copy_bss(const ScanBss &bss, ByteView rsn, StationBss &selected) noexcept;

} // namespace malum::wifi_native
