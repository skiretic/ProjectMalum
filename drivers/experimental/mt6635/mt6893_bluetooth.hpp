// SPDX-License-Identifier: MIT
#pragma once
/* Bluetooth on the MT6893: start its processor in the radio subsystem that it shares with Wi-Fi, load the firmware, and
 * carry HCI packets. The Bluetooth stack above it is macOS's.
 *
 * The caller holds the subsystem's lock around start() and stop(); send() and service() need none.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/misc/mediatek/connectivity/bt/mt66xx, the vendor's, not in mainline;
 * the firmware's download also in drivers/bluetooth/btmtk.c and btmtk.h (ISC). No code taken. */

#include "mt6893_btif.hpp"
#include "mt6893_connsys_shared.hpp"
#include "mt6893_radio_files.hpp"

namespace malum::mt6893_bluetooth {

/* The device's address file, lowest byte first as the firmware wants it. The original has 440 bytes and begins with the
 * highest byte; the copy for Linux has six and is turned already. */
inline bool parse_address(Bytes file, uint8_t (&out)[6]) noexcept {
    if (file.count != 6u && file.count != 440u) return false;
    bool all_ones = true, all_zero = true;
    for (unsigned i = 0u; i < 6u; ++i) {
        out[i] = file.data[file.count == 6u ? i : 5u - i];
        all_ones = all_ones && out[i] == 0xFFu;
        all_zero = all_zero && out[i] == 0u;
    }
    return !all_ones && !all_zero && (out[5] & 1u) == 0u;
}

struct Files {
    mt6893_radio::MemoryImage mcu, main;
    uint8_t address[6];

    /* Null, or what is wrong. */
    const char *open(const mt6893_radio::Package &package) noexcept {
        using mt6893_radio::File;
        constexpr uint32_t kMainAt = 0x100000u, kWifiAt = 0x230000u; /* in the firmware memory */
        if (!mt6893_radio::parse_memory_image(package.find(File::BluetoothMcu), mcu) || mcu.offset != 0u ||
            mcu.body.count > kMainAt)
            return "soc3_0_ram_mcu";
        if (!mt6893_radio::parse_memory_image(package.find(File::BluetoothMain), main) ||
            main.offset != kMainAt || main.body.count > kWifiAt - kMainAt)
            return "soc3_0_ram_bt";
        return parse_address(package.find(File::BluetoothAddress), address) ? nullptr : "BT_Addr";
    }
};

template <class Bus> class Bluetooth {
  public:
    using Power = mt6893_connsys::Power<Bus>;
    using Deliver = PacketReader::Deliver;

    Bluetooth(Bus &bus, Power &power) noexcept : bus_(bus), power_(power), clocks_(bus, power), link_(bus) {}

    /* Afterwards the firmware takes HCI commands. `deliver` gets every packet from it, out of service(). */
    bool start(const Files &files, Deliver deliver, void *context) noexcept {
        if (running_) return true;
        deliver_ = deliver;
        context_ = context;
        if (!power_.switch_on(kRadio)) return false;
        const uint64_t start = bus_.now_us();
        const char *failed = processor_on(files);
        if (!failed) failed = talk(files);
        if (!failed) {
            running_ = true;
            MT6893_RADIO_LOG(bus_, "Bluetooth firmware runs after %u ms\n",
                             static_cast<unsigned>((bus_.now_us() - start) / 1000u));
            return true;
        }
        MT6893_RADIO_LOG(bus_, "Bluetooth start failed: %s\n", failed);
        (void)stop();
        return false;
    }

    /* Also after a crash. False: some of it stays on, and the next call tries again. */
    bool stop() noexcept {
        if (!power_.has(kRadio)) return power_.switch_off(kRadio);
        if (running_) {
            uint8_t answer[16];
            (void)ask(kOff, sizeof(kOff), 0xE4u, answer, sizeof(answer), 1000u);
        }
        running_ = false;
        const bool ok = link_.stop();
        if (!ok) MT6893_RADIO_LOG(bus_, "the serial link's DMA DOES NOT STOP\n");
        processor_off();
        return power_.switch_off(kRadio) && ok;
    }

    /* For the first tests on a device: what the firmware says while it starts is logged so often. The memory that keeps the
     * log flips bits. */
    void log_copies(unsigned n) noexcept { copies_ = n; }

    /* For the end of macOS, from any thread. */
    bool quiet() noexcept { return link_.quiet(); }

    /* A whole packet with its type in front. False: no room now, or not running. */
    bool send(Bytes packet) noexcept { return running_ && link_.send(packet); }

    /* The most that one service() hands on: what it reads, and the packet that had begun before. */
    static constexpr uint32_t kReads = 5u, kReadBytes = 512u,
                              kServiceBytes = kReads * kReadBytes + PacketReader::kMax;

    /* False: it has to be started again. */
    bool service() noexcept {
        if (!running_) return false;
        for (unsigned i = 0u; i < kReads; ++i) {
            const uint32_t n = link_.receive(buffer_, sizeof(buffer_));
            if (n == 0u) return link_.running();
            if (!reader_.feed({buffer_, n}, on_packet, this)) {
                MT6893_RADIO_LOG(bus_, "Bluetooth: bytes that are no packet\n");
                return false;
            }
        }
        return true;
    }

  private:
    using Radio = mt6893_connsys::Radio;
    static constexpr Radio kRadio = Radio::Bluetooth;
    static constexpr uint32_t kOwn = 0x18060030u;
    /* The firmware's own commands: direction, operation 6 (a function), length, function 0, on or off. */
    static constexpr uint8_t kOn[10] = {1, 0x6F, 0xFC, 6, 1, 6, 2, 0, 0, 1};
    static constexpr uint8_t kOff[10] = {1, 0x6F, 0xFC, 6, 1, 6, 2, 0, 0, 0};
    struct Gate {
        uint32_t at, open, closed; /* bit to clear for "open", bit that shows "closed" */
    };
    static constexpr Gate kGates[4] = {
        {0x18001610u, 4u, 7u}, {0x18001610u, 0u, 3u}, {0x18001614u, 4u, 7u}, {0x18001614u, 0u, 3u}};

    /* Its log and its memory dump come as data for links that do not exist, and its answers as events that macOS would
     * take for another maker's (Linux's btmtk.c). */
    static bool firmware_talk(Bytes p) noexcept {
        const uint32_t link = mt6893_wifi::le16(p.data + 1);
        if (p.data[0] == 2u) return link == 0x05FFu || link == 0x05FEu || link == 0xFC6Fu;
        return p.data[0] == 4u && (p.data[1] == 0xE4u || p.data[1] == 0xFFu);
    }

    static void on_packet(void *self, Bytes p) noexcept {
        auto &b = *static_cast<Bluetooth *>(self);
        /* The answer to our own address command may come this late. macOS did not ask for it. */
        if (b.address_open_ && p.count >= 7u && p.data[0] == 4u && p.data[1] == 0x0Eu && p.data[4] == 0x1Au &&
            p.data[5] == 0xFCu) {
            b.address_open_ = false;
            return;
        }
        if (firmware_talk(p)) {
            if (b.talk_++ == 0u)
                MT6893_RADIO_LOG(
                    b.bus_,
                    "Bluetooth: the firmware's own messages are kept from macOS, first %02x%02x%02x\n",
                    p.data[0], p.data[1], p.data[2]);
            return;
        }
        b.deliver_(b.context_, p);
    }

    bool wait(uint32_t at, uint32_t mask, uint32_t value, unsigned tries, unsigned every_us) noexcept {
        uint32_t now = 0u;
        if (poll(bus_, tries, every_us, [&] { return ((now = bus_.rd(at)) & mask) == value; })) return true;
        MT6893_RADIO_LOG(bus_, "Bluetooth: %#x reads %#x, wanted %#x in %#x\n", at, now, value, mask);
        return false;
    }
    /* No more than 16 bytes, and once this device's address has been sent only those up to the status: an answer may
     * repeat it. The checksum is that of the bytes shown. */
    void show(const char *what, Bytes p) noexcept {
        uint8_t part[16] = {};
        const uint32_t limit = !address_sent_                       ? 16u
                               : p.count > 1u && p.data[1] == 0xE4u ? 8u
                                                                    : 7u,
                       n = p.count < limit ? p.count : limit;
        mt6893_wifi::copy(part, p.data, n);
        using mt6893_wifi::le32;
        for (unsigned i = 0u; i < copies_; ++i)
            MT6893_RADIO_LOG(bus_, "Bluetooth %s, %u bytes: %08x %08x %08x %08x, checksum of %u %#x\n", what,
                             p.count, le32(part), le32(part + 4), le32(part + 8), le32(part + 12), n,
                             mt6893_radio::crc32({part, n}));
    }

    /* Null, or the step that failed. */
    const char *processor_on(const Files &files) noexcept {
        bus_.to_memory(kFirmwareMemory + files.mcu.offset, files.mcu.body.data, files.mcu.body.count);
        bus_.to_memory(kFirmwareMemory + files.main.offset, files.main.body.data, files.main.body.count);
        bus_.barrier();
        const Awake<Bus> awake(power_, kRadio);
        if (!awake) return "wake-up";
        change(bus_, 0x18000014u, 1u, 0u);
        if (!clocks_.take()) return "bus clocks";
        const char *const failed = power_up();
        if (!failed) {
            change(bus_, 0x18800100u, bit(31), 0u);
            bus_.wr(0x18800104u, 0x4u);
            change(bus_, 0x1800001Cu, 1u, 0u);
            change(bus_, 0x18000014u, 1u, 1u);
        }
        clocks_.give_back();
        if (failed) return failed;
        bus_.wr(mt6893_radio_power::kBusWatchAddress, mt6893_radio_power::kBusWatchValue);
        return wait(0x1880016Cu, ~0u, 0x1D1Eu, 100u, 5000u) ? nullptr : "idle loop";
    }
    const char *power_up() noexcept {
        change(bus_, 0x18001874u, 1u, 1u);
        if (!wait(0x18000114u, 3u << 24, 3u << 24, 100u, 500u) ||
            !wait(0x18000124u, bit(24), bit(24), 100u, 500u) || !wait(0x18000124u, 3u, 3u, 100u, 500u))
            return "Bluetooth power";
        for (const Gate &g : kGates) {
            change(bus_, g.at, bit(g.open), 0u);
            if (!wait(g.at, bit(g.closed), 0u, 100u, 500u)) return "Bluetooth bus";
        }
        bus_.us(400u);
        const bool there = wait(0x18812000u, ~0u, 0x8A00u, 10u, 1000u);
        const uint32_t id[3] = {bus_.rd(0x18812004u), bus_.rd(0x18812008u), bus_.rd(0x18812010u)};
        if (there && id[0] == 0x8A00u && id[1] == 0u && id[2] == 0x20010000u) return nullptr;
        MT6893_RADIO_LOG(bus_, "Bluetooth ids: %#x %#x %#x\n", id[0], id[1], id[2]);
        return "Bluetooth id";
    }

    void processor_off() noexcept {
        const Awake<Bus> awake(power_, kRadio);
        if (!awake) return;
        (void)clocks_.settle();
        for (unsigned i = 4u; i-- != 0u;) {
            const Gate &g = kGates[i];
            change(bus_, g.at, bit(g.open), bit(g.open));
            if (!wait(g.at, bit(g.closed), bit(g.closed), 100u, 500u))
                MT6893_RADIO_LOG(bus_, "Bluetooth bus %#x does not close\n", g.at);
        }
        change(bus_, 0x18001874u, 1u, 0u);
        change(bus_, 0x18000014u, 1u, 0u);
        take_back_vote(bus_, power_, mt6893_radio_power::kVoteBluetooth);
        change(bus_, 0x1800001Cu, 1u, 0u);
        change(bus_, 0x18001C18u, 1u, 1u);
        for (unsigned b = 0u; b < 4u; ++b)
            change(bus_, 0x18001C18u, bit(b), 0u);
    }

    const char *talk(const Files &files) noexcept {
        reader_.reset();
        address_open_ = address_sent_ = false;
        if (!link_.start()) return "serial link";
        /* The driver takes the firmware's place as the owner, and keeps it. */
        bool ours = false;
        for (unsigned i = 0u; i < 250u && !ours; ++i) {
            bus_.wr(kOwn, 2u);
            ours = poll(bus_, 17u, 500u, [&] {
                const uint32_t v = bus_.rd(kOwn);
                return v != kDeadRead && (v & bit(2)) == 0u;
            });
        }
        if (!ours) return "ownership";
        bus_.wr(kOwn + 4u, 1u);

        /* Event E4: length, direction, operation, length (2), status. */
        uint8_t answer[16];
        if (ask(kOn, sizeof(kOn), 0xE4u, answer, sizeof(answer), 2000u) < 8 || answer[4] != 6u ||
            answer[7] != 0u)
            return "the firmware does not switch Bluetooth on";
        const uint8_t reset[4] = {1, 0x03, 0x0C, 0};
        if (!command(reset, sizeof(reset), 2000u)) return "HCI reset";
        /* This one may stay without an answer this early. */
        uint8_t address[10] = {1, 0x1A, 0xFC, 6};
        mt6893_wifi::copy(address + 4, files.address, 6u);
        address_sent_ = true;
        if (!command(address, sizeof(address), 500u)) {
            address_open_ = true;
            MT6893_RADIO_LOG(bus_, "Bluetooth: no answer to the address\n");
        }
        return nullptr;
    }

    /* An HCI command that ends with "command complete" and status 0. */
    bool command(const uint8_t *packet, uint32_t bytes, uint32_t limit_ms) noexcept {
        uint8_t answer[16];
        const int32_t n = ask(packet, bytes, 0x0Eu, answer, sizeof(answer), limit_ms);
        return n >= 7 && answer[4] == packet[1] && answer[5] == packet[2] && answer[6] == 0u;
    }

    struct Wanted {
        uint8_t event;
        uint8_t *to;
        uint32_t space;
        int32_t count;
        Bluetooth *owner;
    };
    static void on_answer(void *self, Bytes p) noexcept {
        auto &w = *static_cast<Wanted *>(self);
        w.owner->show("says", p);
        if (p.data[0] != 4u || p.data[1] != w.event || w.count >= 0) return;
        const uint32_t n = p.count < w.space ? p.count : w.space;
        mt6893_wifi::copy(w.to, p.data, n);
        w.count = static_cast<int32_t>(n);
    }
    /* Only before and after the time in which macOS uses the link. Returns the length of the event, or -1. */
    int32_t ask(const uint8_t *packet, uint32_t bytes, uint8_t event, uint8_t *answer, uint32_t space,
                uint32_t limit_ms) noexcept {
        Wanted wanted{event, answer, space, -1, this};
        if (!link_.send({packet, bytes})) return -1;
        const uint64_t start = bus_.now_us();
        while (wanted.count < 0 && bus_.now_us() - start < limit_ms * 1000ull) {
            const uint32_t n = link_.receive(buffer_, sizeof(buffer_));
            if (n == 0u) {
                if (!link_.running()) return -1;
                bus_.ms(1u);
            } else if (!reader_.feed({buffer_, n}, on_answer, &wanted)) {
                show("sends no packet", {buffer_, n});
                return -1;
            }
        }
        return wanted.count;
    }

    Bus &bus_;
    Power &power_;
    StartClocks<Bus> clocks_;
    SerialLink<Bus> link_;
    PacketReader reader_;
    Deliver deliver_ = nullptr;
    void *context_ = nullptr;
    bool running_ = false, address_open_ = false, address_sent_ = false;
    unsigned copies_ = 1u;
    uint32_t talk_ = 0u;
    uint8_t buffer_[kReadBytes];
};

} // namespace malum::mt6893_bluetooth
