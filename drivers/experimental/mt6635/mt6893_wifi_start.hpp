// SPDX-License-Identifier: BSD-3-Clause AND MIT
#pragma once
/* From a radio subsystem with power (mt6893_radio_power.hpp) to a running Wi-Fi firmware: the processor's ROM additions, the
 * patch, the radio's calibration, the main firmware; and back.
 *
 * The order follows MediaTek's gen4m driver (soc3_0.c, fw_dl.c), used under its BSD license: licenses/mediatek-bsd.txt.
 * The values in set_scheduler() are facts from gen4m's hal_dmashdl_soc3_0.h (GPL-2.0), from a written description; no code
 * taken.
 *
 * The chip has no protection against a wrong order: a second load into a running firmware ends in a dead processor, so
 * start() always begins with the processor off. The caller holds the subsystem's lock. */

#include "mt6893_connsys_shared.hpp"
#include "mt6893_radio_files.hpp"
#include "mt6893_wifi_mcu.hpp"

namespace malum::mt6893_wifi {

/* How the chip's packet memory is shared between the send queues. */
inline constexpr uint32_t kScheduler = 0x18026000u;

template <class Bus> void set_scheduler(Bus &bus) noexcept {
    constexpr uint32_t kUsedGroups = bit(0) | bit(2) | bit(4); /* one for each data ring */
    change(bus, kScheduler + 0x1Cu, 0x0FFF0FFFu, 1u);
    change(bus, kScheduler + 0x10u, 0xFFFF0000u, ~kUsedGroups << 16);
    for (unsigned g = 0u; g < 16u; ++g)
        change(bus, kScheduler + 0x20u + g * 4u, 0x0FFF0FFFu,
               (kUsedGroups >> g & 1u) != 0u ? 0x015D0010u : 0u);
    for (unsigned k = 0u; k < 4u; ++k) {
        uint32_t groups = 0u;
        for (unsigned q = 0u; q < 8u; ++q) {
            const unsigned queue = k * 8u + q;
            const bool second = queue < 16u ? (queue & 4u) != 0u : (queue & 7u) > 2u;
            groups |= (second ? 2u : 0u) << q * 4u;
        }
        bus.wr(kScheduler + 0xD0u + k * 4u, groups);
    }
    bus.wr(kScheduler + 0xB0u, 0x76543210u);
    bus.wr(kScheduler + 0xB4u, 0xFEDCBA98u);
    change(bus, kScheduler + 0x0Cu, bit(17), 0u);
    change(bus, kScheduler + 0x08u, 0x00FFFFFFu, 0x00030015u);
}

struct WifiFiles {
    mt6893_radio::MemoryImage mcu_rom, rom;
    Bytes patch;
    mt6893_radio::MainFirmware main;
    mt6893_radio::DeviceData data;

    /* Null, or what is wrong. */
    const char *open(const mt6893_radio::Package &package) noexcept {
        using mt6893_radio::File;
        if (!mt6893_radio::parse_memory_image(package.find(File::WifiMcuRom), mcu_rom))
            return "soc3_0_ram_wmmcu";
        if (!mt6893_radio::parse_memory_image(package.find(File::WifiRom), rom)) return "soc3_0_ram_wifi";
        if (!mt6893_radio::parse_patch(package.find(File::WifiPatch), patch)) return "soc3_0_patch_wmmcu";
        if (!mt6893_radio::parse_main(package.find(File::WifiMain), main)) return "WIFI_RAM_CODE_soc3_0";
        if (!data.open(package.find(File::WifiData))) return "the device's Wi-Fi data";
        return nullptr;
    }
};

/* As MediaTek's driver: the address in the device's data comes first, then the firmware's. This chip's firmware has been seen
 * to give none. */
inline bool choose_address(const mt6893_radio::DeviceData &data, const Capability &able,
                           uint8_t (&out)[6]) noexcept {
    const bool ours = data.valid() && station_address(data.address());
    if (!ours && !able.has_address) return false;
    copy(out, ours ? data.address() : able.address, sizeof(out));
    return true;
}

inline constexpr uint32_t kCalibrationMagic = 0x556789AAu;
inline constexpr uint32_t kCalibrationMax = 8u + 4u * 4u + 4u + 512u + 104u + 40u;
/* The one command of the radio's calibration. Returns its length, 0 if the data does not fit. */
inline uint32_t encode_calibration(uint8_t (&out)[kCalibrationMax],
                                   const mt6893_radio::DeviceData &data) noexcept {
    const Bytes front = data.front_end(), six = data.six_ghz();
    const uint32_t bytes = (front.count + six.count + 3u) & ~3u;
    if (front.count == 0u || bytes > 512u) return 0u;
    clear(out, sizeof(out));
    uint32_t at = 8u;
    const auto record = [&](uint32_t tag, uint32_t count) {
        put16(out + at, tag);
        put16(out + at + 2u, count);
        uint8_t *const body = out + at + 4u;
        at += 4u + count;
        return body;
    };
    record(1u, 4u)[0] = 1u; /* calibrate now */
    uint8_t *const body = record(0u, bytes);
    copy(body, front.data, front.count);
    copy(body + front.count, six.data, six.count);
    record(2u, 104u); /* no description of the front end module: Linux has none for this device either */
    record(3u, 40u);
    put32(out, kCalibrationMagic);
    out[4] = 4u;
    out[5] = 1u;
    put16(out + 6, at - 8u);
    return at;
}

/* The answer has the header and the record form of the command. */
struct Calibrated {
    uint8_t status; /* 0 good, 1 failed, 2 calibrated again, 3 front end */
    uint32_t address, bytes, temperature;
    bool good() const noexcept { return status == 0u || status == 2u; }
};
inline bool decode_calibrated(Bytes in, Calibrated &out) noexcept {
    if (in.count < 28u || le32(in.data) != kCalibrationMagic || in.data[4] == 0u) return false;
    if (le16(in.data + 8) != 1u || le16(in.data + 10) < 16u || in.data[12] != 0x81u) return false;
    out = {in.data[13], le32(in.data + 16), le32(in.data + 20), le32(in.data + 24)};
    return true;
}

/* What a failed calibration means: the driver stops, because it would send with an unknown front end. A test that only
 * listens goes on, as Linux does, to learn more from one run. */
enum class Calibration : uint8_t { Required, Observed };

template <class Bus> class WifiStart {
  public:
    using Power = mt6893_connsys::Power<Bus>;
    WifiStart(Bus &bus, Power &power, Mcu<Bus> &mcu) noexcept
        : bus_(bus), power_(power), clocks_(bus, power), mcu_(mcu) {}

    bool running() const noexcept { return running_; }
    /* The last start had a good calibration. */
    bool calibrated() const noexcept { return calibrated_; }
    /* The DMA engines may run, also in the middle of start(). */
    bool uses_dma() const noexcept { return __atomic_load_n(&owned_, __ATOMIC_ACQUIRE); }

    /* For a test on the device: the next starts do not get the chip from its processor, as once after Linux. */
    void refuse(uint32_t starts) noexcept { refused_ = starts; }

    /* Power, firmware, rings. On failure Wi-Fi is off again. */
    bool start(const WifiFiles &files, bool interrupts,
               Calibration calibration = Calibration::Required) noexcept {
        if (running_) return true;
        calibration_ = calibration;
        calibrated_ = false;
        const uint64_t start = bus_.now_us();
        if (!power_.switch_on(Radio::Wifi)) return false;
        const char *const failed = bring_up(files, interrupts);
        if (!failed) {
            running_ = true;
            MT6893_RADIO_LOG(bus_, "Wi-Fi firmware runs after %u ms\n",
                             static_cast<unsigned>((bus_.now_us() - start) / 1000u));
            return true;
        }
        MT6893_RADIO_LOG(bus_, "Wi-Fi start failed: %s\n", failed);
        (void)stop();
        power_.rest_longer();
        return false;
    }

    /* Also after a crash: every wait is bounded, and what does not answer is switched off anyway. False: some of it
     * stays on, and the next call tries again. */
    bool stop() noexcept {
        running_ = false;
        if (!power_.has(Radio::Wifi)) return power_.switch_off(Radio::Wifi);
        if (owned_) (void)mcu_.rings().stop();
        __atomic_store_n(&owned_, false, __ATOMIC_RELEASE);
        processor_off();
        return power_.switch_off(Radio::Wifi);
    }

    /* For a subsystem that hangs: no access inside it. Bluetooth is off afterwards too. */
    bool abandon() noexcept {
        running_ = owned_ = false;
        mcu_.rings().forget();
        return power_.force_off();
    }

  private:
    using Radio = mt6893_connsys::Radio;
    static constexpr uint32_t kIdleLoop = 0x184C1604u; /* 0x1D1E once the processor waits for us */
    static constexpr uint32_t kWindow = 0x18500000u, kWindowTarget = 0x18001120u, kWindowBytes = 0x10000u;

    /* Null, or the step that failed. */
    const char *bring_up(const WifiFiles &files, bool interrupts) noexcept {
        if (const char *const failed = processor_on(files)) return failed;
        {
            /* Nothing sleeps until the chip is ours. One start on the device waited for it in vain. */
            const Awake<Bus> awake(power_, Radio::Wifi);
            if (!awake) return "wake-up for ownership";
            if (refused_ != 0u) {
                --refused_;
                return "ownership, refused by malum_wifi_refuse";
            }
            if (!Subsystem<Bus>(bus_).own()) {
                MT6893_RADIO_LOG(bus_, "its processor reads %#x\n", bus_.rd(kIdleLoop));
                return "ownership";
            }
        }
        __atomic_store_n(&owned_, true, __ATOMIC_RELEASE);
        if ((bus_.rd(kWifiReady) & 3u) == 3u) return "a firmware runs already";
        set_scheduler(bus_);
        if (!mcu_.rings().start(interrupts)) return "rings";
        const uint8_t zero[8] = {};
        if (!load(mt6893_radio::kPatchAddress, files.patch)) return "patch, read back";
        if (!done(LoaderCommand::PatchDone, {zero, 4u})) return "patch refused";
        if (!calibrate(files.data)) return "calibration";
        for (unsigned i = 0u; i < files.main.count; ++i) {
            const mt6893_radio::Region &r = files.main.regions[i];
            if (r.to_memory)
                store({r.address, r.body});
            else if (!load(r.address, r.body))
                return "firmware, read back";
        }
        bus_.barrier();
        if (!done(LoaderCommand::FirmwareDone, {zero, 8u})) return "firmware refused";
        if (!poll(bus_, 1000u, 5000u, [&] { return (bus_.rd(kWifiReady) & 3u) == 3u; }))
            return "firmware not ready";
        return nullptr;
    }

    const char *processor_on(const WifiFiles &files) noexcept {
        const Awake<Bus> awake(power_, Radio::Wifi);
        if (!awake) return "wake-up";
        change(bus_, 0x18000010u, 1u, 0u);
        if (!clocks_.take()) return "bus clocks";
        const char *failed = nullptr;
        bus_.wr(0x18000000u, (bus_.rd(0x18000000u) & 0xFF7Fu) | 0x57460080u);
        if (!poll(bus_, 10u, 500u, [&] { return (bus_.rd(0x180602CCu) & bit(2)) != 0u; }))
            failed = "Wi-Fi power";
        for (const uint32_t at : kGates) {
            if (failed) break;
            change(bus_, at, 1u, 0u);
            if (!poll(bus_, 100u, 500u, [&] { return (bus_.rd(at) & bit(3)) == 0u; })) failed = "Wi-Fi bus";
        }
        if (!failed) {
            change(bus_, 0x1800E06Cu, 1u, 1u);
            if (!poll(bus_, 10u, 500u, [&] { return bus_.rd(0x184B0010u) == 0x20010000u; }))
                failed = "Wi-Fi id";
        }
        if (!failed) {
            store(files.mcu_rom);
            store(files.rom);
            bus_.barrier();
            bus_.wr(kWindowTarget, 0x89040000u);
            bus_.wr(0x185001DCu, 0u);
            bus_.wr(0x185001E0u, 0u);
            change(bus_, 0x18000018u, 1u, 0u);
            change(bus_, 0x18000010u, 1u, 1u);
            if (!poll(bus_, 100u, 1000u, [&] { return bus_.rd(kIdleLoop) == 0x1D1Eu; })) failed = "idle loop";
        }
        bus_.wr(mt6893_radio_power::kBusWatchAddress, mt6893_radio_power::kBusWatchValue);
        clocks_.give_back();
        return failed;
    }

    void processor_off() noexcept {
        {
            const Awake<Bus> awake(power_, Radio::Wifi);
            if (awake) {
                (void)clocks_.settle();
                change(bus_, 0x1800F004u, 1u, 1u);
                for (const uint32_t at : kGates) {
                    change(bus_, at, 1u, 1u);
                    if (!poll(bus_, 100u, 500u, [&] { return (bus_.rd(at) & bit(3)) != 0u; }))
                        MT6893_RADIO_LOG(bus_, "Wi-Fi bus %#x does not close\n", at);
                }
                change(bus_, 0x18000018u, 1u, 0u);
                bus_.wr(0x18000000u, (bus_.rd(0x18000000u) & 0xFF7Fu) | 0x57460000u);
                if (!poll(bus_, 10u, 500u, [&] { return (bus_.rd(0x180602CCu) & bit(2)) == 0u; }))
                    MT6893_RADIO_LOG(bus_, "Wi-Fi power stays on\n");
                change(bus_, 0x1800F004u, 1u, 0u);
                change(bus_, 0x18001C14u, 1u, 1u);
                change(bus_, 0x18001C14u, 1u, 0u);
                take_back_vote(bus_, power_, mt6893_radio_power::kVoteWifi);
            }
        }
    }

    void store(const mt6893_radio::MemoryImage &image) noexcept {
        bus_.to_memory(kFirmwareMemory + image.offset, image.body.data, image.body.count);
    }

    /* Into the processor's own memory, through a window that slides over it. */
    bool load(uint32_t address, Bytes body) noexcept {
        for (uint32_t done = 0u; done < body.count;) {
            const uint32_t n = body.count - done < kWindowBytes ? body.count - done : kWindowBytes;
            bus_.wr(kWindowTarget, address + done);
            uint32_t last = 0u;
            for (uint32_t i = 0u; i < n; i += 4u) {
                last = 0u;
                for (uint32_t k = 0u; k < 4u && i + k < n; ++k)
                    last |= static_cast<uint32_t>(body.data[done + i + k]) << k * 8u;
                bus_.wr(kWindow + i, last);
            }
            if (bus_.rd(kWindow + ((n - 1u) & ~3u)) != last) return false;
            done += n;
        }
        return true;
    }

    bool done(LoaderCommand id, Bytes payload) noexcept {
        uint8_t answer[64];
        const int32_t n = mcu_.ask_loader(id, payload, LoaderEvent::Result, answer, sizeof(answer), 2000u);
        if (n < 1) return false;
        if (answer[0] != 0u)
            MT6893_RADIO_LOG(bus_, "loader command %#x: status %u\n", static_cast<unsigned>(id), answer[0]);
        return answer[0] == 0u;
    }

    bool calibrate(const mt6893_radio::DeviceData &data) noexcept {
        uint8_t command[kCalibrationMax], answer[128];
        const uint32_t bytes = encode_calibration(command, data);
        if (bytes == 0u) return false;
        const uint64_t start = bus_.now_us();
        const int32_t n = mcu_.ask_loader(LoaderCommand::Calibrate, {command, bytes}, LoaderEvent::Calibrated,
                                          answer, sizeof(answer), 5000u);
        if (n < 0) return false;
        const auto ms = static_cast<unsigned>((bus_.now_us() - start) / 1000u);
        const Bytes in{answer, static_cast<uint32_t>(n)};
        const bool observed = calibration_ == Calibration::Observed;
        /* The memory that keeps the log flips bits: three copies and a checksum. */
        for (unsigned i = 0u; i < (observed ? 3u : 1u); ++i)
            log_answer(in);
        Calibrated c{};
        if (!decode_calibrated(in, c)) {
            MT6893_RADIO_LOG(bus_, "calibration: an answer of another form after %u ms\n", ms);
        } else {
            calibrated_ = c.good();
            MT6893_RADIO_LOG(bus_, "calibration: status %u after %u ms, result %#x + %#x, temperature %u\n",
                             c.status, ms, c.address, c.bytes, c.temperature);
        }
        if (!calibrated_ && observed)
            MT6893_RADIO_LOG(bus_, "calibration NOT GOOD: going on, only to listen\n");
        return calibrated_ || observed;
    }
    /* Little-endian words, for comparing them with the specification. Nothing private is in it. */
    void log_answer(Bytes in) noexcept {
        MT6893_RADIO_LOG(bus_, "calibration answer: %u bytes, checksum %#x\n", in.count,
                         mt6893_radio::crc32(in));
        for (uint32_t at = 0u; at < in.count; at += 16u) {
            uint8_t part[16] = {};
            copy(part, in.data + at, in.count - at < 16u ? in.count - at : 16u);
            MT6893_RADIO_LOG(bus_, "calibration answer +%u: %08x %08x %08x %08x\n", at, le32(part),
                             le32(part + 4), le32(part + 8), le32(part + 12));
        }
    }

    static constexpr uint32_t kGates[2] = {0x18001620u, 0x18001624u};
    Bus &bus_;
    Power &power_;
    mt6893_connsys::StartClocks<Bus> clocks_;
    Mcu<Bus> &mcu_;
    bool running_ = false, owned_ = false, calibrated_ = false;
    uint32_t refused_ = 0u;
    Calibration calibration_ = Calibration::Required;
};

} // namespace malum::mt6893_wifi
