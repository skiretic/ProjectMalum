// SPDX-License-Identifier: MIT
#pragma once
/* First test of the MT6893's Wi-Fi: talk to the firmware that Linux started, with our own rings. Listens only, never
 * sends on the air, and ends with the DMA stopped. The log has numbers of networks, no names and no addresses. */

#include "mt6893_wifi_mcu.hpp"

namespace malum::mt6893_wifi {

/* malum_connsys=N: each step includes the ones before, up to Scan. ColdStart is
 * mt6893_wifi_coldtest.hpp, Bluetooth mt6893_bluetooth_test.hpp, Power mt6893_powertest.hpp. */
enum class Depth : uint8_t { Off, Look, StopDma, Ask, Scan, ColdStart, Bluetooth, Power };

/* 2.4 GHz 1 to 13, and the 5 GHz channels up to 165: 38 channels. */
inline constexpr ScanChannel kListenTo[] = {
    {1, 1},   {1, 2},   {1, 3},   {1, 4},   {1, 5},   {1, 6},   {1, 7},   {1, 8},   {1, 9},   {1, 10},
    {1, 11},  {1, 12},  {1, 13},  {2, 36},  {2, 40},  {2, 44},  {2, 48},  {2, 52},  {2, 56},  {2, 60},
    {2, 64},  {2, 100}, {2, 104}, {2, 108}, {2, 112}, {2, 116}, {2, 120}, {2, 124}, {2, 128}, {2, 132},
    {2, 136}, {2, 140}, {2, 144}, {2, 149}, {2, 153}, {2, 157}, {2, 161}, {2, 165}};
inline constexpr unsigned kListenCount = sizeof(kListenTo) / sizeof(kListenTo[0]);

struct Heard {
    static constexpr unsigned kMax = 128u;
    struct Network {
        uint8_t bssid[6], channel;
        int8_t dbm;
    } networks[kMax];
    unsigned count, beacons, too_many;
    bool scan_done, assert_seen;
    uint8_t scan_sequence;

    void add(const Beacon &b) noexcept {
        ++beacons;
        for (unsigned i = 0u; i < count; ++i)
            if (same(networks[i].bssid, b.bssid, 6u)) {
                if (b.dbm != 0 && (networks[i].dbm == 0 || b.dbm > networks[i].dbm)) networks[i].dbm = b.dbm;
                return;
            }
        if (count == kMax) {
            ++too_many;
            return;
        }
        Network &n = networks[count++];
        copy(n.bssid, b.bssid, 6u);
        n.channel = b.channel;
        n.dbm = b.dbm;
    }
};

/* What can be learnt from a running firmware without sending on the air. */
template <class Bus> class Survey {
  public:
    static constexpr uint32_t kScanMs = 15000u;

    Survey(Bus &bus, Mcu<Bus> &mcu) noexcept : bus_(bus), mcu_(mcu) {}

    void begin() noexcept {
        heard_ = {};
        mcu_.listen({this, on_event, on_frame});
    }
    const Heard &heard() const noexcept { return heard_; }
    const Capability &able() const noexcept { return able_; }

    bool ask_capability() noexcept {
        const int32_t bytes = mcu_.ask(Command::Capability, false, {nullptr, 0u}, EventId::Capability,
                                       answer_, sizeof(answer_));
        if (bytes < 0) return false;
        if (!decode_capability({answer_, static_cast<uint32_t>(bytes)}, able_)) {
            MT6893_RADIO_LOG(bus_, "capability: %d bytes that make no sense\n", bytes);
            return false;
        }
        MT6893_RADIO_LOG(
            bus_,
            "capability: chip %#x eco %u, radio %#x, firmware %#x build %#x, %u streams, width %u, "
            "11n %u 11ac %u 11ax %u, 5 GHz %u, %u table entries, address %s\n",
            able_.chip, able_.eco, able_.radio_chip, able_.firmware, able_.build, able_.streams, able_.width,
            able_.ht, able_.vht, able_.he, able_.band5, able_.table_entries,
            able_.has_address ? "present" : "missing");
        if (able_.has_address) copy(address_, able_.address, 6u);
        return able_.has_radio;
    }
    /* Before scan(), if one is known that is better than the firmware's. */
    void use_address(const uint8_t (&address)[6]) noexcept { copy(address_, address, 6u); }

    bool scan() noexcept {
        heard_.scan_sequence = 0x5Au; /* not one that Linux has just used */
        if (!encode_scan(request_,
                         {heard_.scan_sequence, kListenTo, kListenCount, nullptr, 0u, false, kListenMs}) ||
            !set_active(true) || !mcu_.send(Command::Scan, true, {request_, sizeof(request_)}))
            return false;
        const uint64_t start = bus_.now_us();
        uint64_t took = 0u;
        while (!heard_.scan_done && !heard_.assert_seen && took < kScanMs * 1000u) {
            if (mcu_.service(32u) == 0u) bus_.ms(2u);
            took = bus_.now_us() - start;
        }
        for (unsigned i = 0u; i < 50u; ++i) { /* frames use other rings than the event that ends the scan */
            (void)mcu_.service(32u);
            bus_.ms(1u);
        }
        const bool done = heard_.scan_done;
        if (!done) {
            const uint8_t cancel[4] = {heard_.scan_sequence, 0u, 0u, 0u};
            (void)mcu_.send(Command::CancelScan, true, {cancel, sizeof(cancel)});
        }
        (void)set_active(false);
        bus_.ms(20u);
        MT6893_RADIO_LOG(bus_, "passive scan: %s after %u ms, %u beacons from %u access points\n",
                         done ? "done" : "NO END", static_cast<unsigned>(took / 1000u), heard_.beacons,
                         heard_.count);
        report_channels();
        return done && heard_.count != 0u;
    }

    /* False after a crash of the firmware. */
    bool report() noexcept {
        const ReceiveCounts &c = mcu_.counts();
        MT6893_RADIO_LOG(bus_,
                         "received: %u events, %u frames, %u sent reports, %u other, %u bad, %u dropped%s\n",
                         c.events, c.frames, c.sent, c.other, c.bad, mcu_.rings().rx_dropped(),
                         heard_.assert_seen ? "; THE FIRMWARE REPORTED A CRASH" : "");
        return !heard_.assert_seen;
    }

  private:
    bool set_active(bool active) noexcept {
        uint8_t payload[kBssActiveBytes];
        encode_bss_active(payload, active, address_, kBroadcastEntry);
        return mcu_.send(Command::BssActive, true, {payload, sizeof(payload)});
    }

    void report_channels() noexcept {
        for (unsigned channel = 1u; channel < 256u; ++channel) {
            unsigned n = 0u;
            int best = -128;
            for (unsigned i = 0u; i < heard_.count; ++i) {
                const Heard::Network &network = heard_.networks[i];
                if (network.channel != channel) continue;
                ++n;
                if (network.dbm != 0 && network.dbm > best) best = network.dbm;
            }
            if (n != 0u)
                MT6893_RADIO_LOG(bus_, "channel %u: %u access points, best signal %d dBm\n", channel, n,
                                 best);
        }
    }

    static void on_event(void *context, const Event &event) noexcept {
        auto &self = *static_cast<Survey *>(context);
        if (event.id == static_cast<uint8_t>(EventId::ScanDone) && event.payload.count >= 1u &&
            (event.payload.data[0] & 0x7Fu) == self.heard_.scan_sequence)
            self.heard_.scan_done = true;
        if (event.id == static_cast<uint8_t>(EventId::Assert)) self.heard_.assert_seen = true;
    }
    static void on_frame(void *context, const Frame &frame) noexcept {
        Beacon beacon{};
        if (decode_beacon(frame, beacon)) static_cast<Survey *>(context)->heard_.add(beacon);
    }

    static constexpr uint8_t kBroadcastEntry = 4u;
    Bus &bus_;
    Mcu<Bus> &mcu_;
    Capability able_{};
    /* Made up, for the test without the device's files: it only listens, so nobody ever sees it. */
    uint8_t address_[6] = {0x02u, 0u, 0u, 0u, 0u, 1u};
    Heard heard_{};
    uint8_t request_[kScanRequestBytes];
    uint8_t answer_[1024];
};

template <class Bus> class Takeover {
  public:
    explicit Takeover(Bus &bus) noexcept : bus_(bus), chip_(bus), mcu_(bus), survey_(bus, mcu_) {}

    /* True if everything up to `depth` worked. */
    bool run(Depth depth) noexcept {
        if (depth == Depth::Off || !chip_.look()) return depth == Depth::Off;
        if (depth == Depth::Look) return true;
        if (!chip_.wake()) return false;
        if (!chip_.own()) {
            chip_.release_wake();
            return false;
        }
        MT6893_RADIO_LOG(bus_, "the driver owns the chip\n");
        bool ok = chip_.stop_dma();
        if (ok && depth >= Depth::Ask) ok = talk(depth);
        MT6893_RADIO_LOG(bus_, "end: %s\n", ok ? "PASSED" : "FAILED");
        return ok; /* still owned and awake: the firmware must not start anything again */
    }

    const Heard &heard() const noexcept { return survey_.heard(); }

  private:
    bool talk(Depth depth) noexcept {
        if (!chip_.firmware_ready()) {
            MT6893_RADIO_LOG(bus_, "no running firmware to talk to\n");
            return false;
        }
        if (!memory_works()) return false;
        survey_.begin();
        bool ok = mcu_.rings().start(false);
        /* What the firmware had waiting for Linux comes first. */
        for (unsigned quiet = 0u, i = 0u; ok && quiet < 20u && i < 200u; ++i) {
            quiet = mcu_.service(32u) == 0u ? quiet + 1u : 0u;
            bus_.ms(1u);
        }
        MT6893_RADIO_LOG(bus_, "left over from Linux: %u events, %u frames\n", mcu_.counts().events,
                         mcu_.counts().frames);
        ok = ok && survey_.ask_capability();
        if (ok && depth >= Depth::Scan) ok = survey_.scan();
        ok = survey_.report() && ok;
        const bool stopped = mcu_.rings().stop();
        MT6893_RADIO_LOG(bus_, "DMA with our rings: %s\n", stopped ? "stopped" : "STILL BUSY");
        return ok && stopped;
    }

    /* A write to protected memory may also reset the machine: the line before tells where it was. */
    bool memory_works() noexcept {
        MT6893_RADIO_LOG(bus_, "writing a word to %#x\n", kProbeWord);
        const uint32_t patterns[2] = {0x5AA5C33Cu, 0u};
        for (const uint32_t want : patterns) {
            uint32_t got = ~want;
            bus_.to_memory(kProbeWord, &want, 4u);
            bus_.barrier();
            bus_.from_memory(&got, kProbeWord, 4u);
            if (got != want) {
                MT6893_RADIO_LOG(bus_, "DMA memory: wrote %#x, read %#x\n", want, got);
                return false;
            }
        }
        MT6893_RADIO_LOG(bus_, "DMA memory can be written\n");
        return true;
    }

    Bus &bus_;
    Subsystem<Bus> chip_;
    Mcu<Bus> mcu_;
    Survey<Bus> survey_;
};

} // namespace malum::mt6893_wifi
