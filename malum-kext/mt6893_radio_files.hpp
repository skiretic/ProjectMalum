#pragma once
/* The private files of the MT6893's radios: firmware, this device's calibration data, its rail voltages. They are neither in
 * this repository nor in the kext. malum-boot/mt6893/pack.py --radio-files packs them into an image, and the loader puts them
 * at the address that the device tree names. This is that package, and the formats of the firmware files.
 *
 * Everything here checks what it reads: a damaged package must end in a message, not in the radio's processor.
 *
 * SPDX-License-Identifier: BSD-3-Clause-Clear AND BSD-3-Clause AND MIT
 * Firmware formats from Linux's mt76 (mt76_connac_mcu.h, licenses/mediatek-bsd-clear.txt) and MediaTek's gen4m (fw_dl.h,
 * CFG_Wifi_File.h; under its BSD licence, licenses/mediatek-bsd.txt). */

#include "mt6893_connsys_regs.hpp"
#include "mt6893_wifi_frames.hpp"

namespace malum::mt6893_radio {

using namespace mt6893_connsys;
using mt6893_wifi::Bytes;
using mt6893_wifi::le16;
using mt6893_wifi::le32;

/* Package: "MRADIO01", count, total bytes; then for each file kind, offset, bytes, CRC-32. Little endian. */
enum class File : uint32_t {
    WifiMcuRom = 1, /* soc3_0_ram_wmmcu */
    WifiRom,        /* soc3_0_ram_wifi */
    WifiPatch,      /* soc3_0_patch_wmmcu */
    WifiMain,       /* WIFI_RAM_CODE_soc3_0 */
    BluetoothMcu,   /* soc3_0_ram_mcu */
    BluetoothMain,  /* soc3_0_ram_bt */
    WifiData,       /* WIFI: calibration data and address of this device */
    BluetoothAddress,
    Rails, /* four 16-bit voltage fields: VCN18, VCN13, VCN33_1, VCN33_2 */
};
inline constexpr uint32_t kPackageMax = 8u << 20;

inline uint32_t crc32(Bytes in) noexcept {
    uint32_t crc = ~0u;
    for (uint32_t i = 0u; i < in.count; ++i) {
        crc ^= in.data[i];
        for (unsigned k = 0u; k < 8u; ++k)
            crc = crc >> 1 ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

class Package {
  public:
    /* Checks all of it. The memory must stay. */
    bool open(Bytes in) noexcept {
        in_ = {};
        static constexpr uint8_t kMagic[8] = {'M', 'R', 'A', 'D', 'I', 'O', '0', '1'};
        if (in.count < 16u || !mt6893_wifi::same(in.data, kMagic, 8u)) return false;
        const uint32_t count = le32(in.data + 8), total = le32(in.data + 12);
        if (count == 0u || count > 32u || total > in.count || total < 16u + count * 16u) return false;
        for (uint32_t i = 0u; i < count; ++i) {
            const uint8_t *e = in.data + 16u + i * 16u;
            const uint32_t offset = le32(e + 4), bytes = le32(e + 8);
            if (offset < 16u + count * 16u || offset > total || bytes > total - offset || bytes == 0u)
                return false;
            if (crc32({in.data + offset, bytes}) != le32(e + 12)) return false;
        }
        in_ = {in.data, total};
        return true;
    }
    Bytes find(File kind) const noexcept {
        for (uint32_t i = 0u; in_.count != 0u && i < le32(in_.data + 8); ++i) {
            const uint8_t *e = in_.data + 16u + i * 16u;
            if (le32(e) == static_cast<uint32_t>(kind)) return {in_.data + le32(e + 4), le32(e + 8)};
        }
        return {};
    }

  private:
    Bytes in_{};
};

/* An image that the CPU copies into the firmware memory. */
struct MemoryImage {
    uint32_t offset; /* in the firmware memory */
    Bytes body;
};
inline constexpr bool fits_firmware_memory(uint32_t offset, uint32_t bytes) noexcept {
    return offset < kFirmwareMemoryBytes && bytes <= kFirmwareMemoryBytes - offset && bytes != 0u;
}

inline bool parse_memory_image(Bytes file, MemoryImage &out) noexcept {
    constexpr uint32_t kHeader = 48u;
    if (file.count <= kHeader) return false;
    const uint32_t address = le32(file.data + 24);
    out = {address & 0x00FFFF00u, {file.data + kHeader, file.count - kHeader}};
    return (address >> 24) == 0xF0u && fits_firmware_memory(out.offset, out.body.count);
}

inline constexpr uint32_t kPatchAddress = 0x00100000u;
/* The patch goes to kPatchAddress. Only the format without sections exists for this chip. */
inline bool parse_patch(Bytes file, Bytes &body) noexcept {
    constexpr uint32_t kHeader = 30u;
    if (file.count <= kHeader) return false;
    const uint8_t *v = file.data + 24;
    if ((v[0] & v[1] & v[2] & v[3]) == 0xFFu) return false;
    body = {file.data + kHeader, file.count - kHeader};
    return body.count <= 0x10000u;
}

struct Region {
    uint32_t address;
    Bytes body;
    bool to_memory; /* the address is an offset in the firmware memory */
};
struct MainFirmware {
    static constexpr unsigned kMax = 10u;
    Region regions[kMax];
    unsigned count;
};
inline bool parse_main(Bytes file, MainFirmware &out) noexcept {
    constexpr uint32_t kTrailer = 36u, kRecord = 40u;
    out = {};
    if (file.count < kTrailer + kRecord) return false;
    const uint32_t count = file.data[file.count - kTrailer + 2u];
    if (count == 0u || count > MainFirmware::kMax || file.count < kTrailer + count * kRecord) return false;
    const uint32_t records = file.count - kTrailer - count * kRecord;
    uint32_t at = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint8_t *r = file.data + records + i * kRecord;
        const uint32_t address = le32(r + 16), bytes = le32(r + 20);
        const uint8_t features = r[24];
        if (bytes == 0u || bytes > records - at) return false;
        if ((features & 0x09u) != 0u) return false; /* encrypted or compressed */
        const Bytes body = {file.data + at, bytes};
        at += bytes;
        if ((features & 0x40u) != 0u) continue; /* not to be loaded */
        const bool memory = (features & 0x80u) != 0u;
        const uint32_t to = memory ? address & 0x00FFFFFFu : address;
        /* The rest goes to the processor's own memory, below its registers. */
        if (memory ? !fits_firmware_memory(to, bytes) : (to >= 0x01000000u || bytes > 0x80000u)) return false;
        out.regions[out.count++] = {to, body, memory};
    }
    return out.count != 0u;
}

/* The device's data file: 256 bytes, then records of id, length (2) and data. */
class DeviceData {
  public:
    static constexpr uint32_t kHead = 256u, kRecordHeader = 3u;
    bool open(Bytes file) noexcept {
        file_ = {};
        if (file.count < kHead + kRecordHeader) return false;
        /* Every record must lie inside, up to the end mark or the end of the file. */
        for (uint32_t at = kHead; at + kRecordHeader <= file.count;) {
            const uint32_t bytes = le16(file.data + at + 1u);
            if (at != kHead && file.data[at] == 0u && bytes == 0u) break;
            if (bytes > file.count - at - kRecordHeader) return false;
            at += kRecordHeader + bytes;
            end_ = at;
        }
        file_ = file;
        return true;
    }
    bool valid() const noexcept { return file_.count != 0u; }
    const uint8_t *address() const noexcept { return file_.data + 4; }
    const uint8_t *country() const noexcept { return file_.data + 10; }
    /* A record with its header; the first call passes 0. Empty at the end. */
    Bytes next(uint32_t &at) const noexcept {
        const uint32_t here = kHead + at;
        if (file_.count == 0u || here >= end_) return {};
        const uint32_t bytes = kRecordHeader + le16(file_.data + here + 1u);
        at += bytes;
        return {file_.data + here, bytes};
    }
    Bytes head() const noexcept { return {file_.data, kHead}; }
    /* For the radio's calibration: the records 7, 8 and 9 in one piece, and record 21. */
    Bytes front_end() const noexcept {
        Bytes out{};
        uint32_t at = 0u;
        for (Bytes r = next(at); r.count != 0u; r = next(at)) {
            if (r.data[0] == 7u && out.count == 0u)
                out = r;
            else if (out.count != 0u && (r.data[0] == 8u || r.data[0] == 9u) &&
                     r.data == out.data + out.count)
                out.count += r.count;
        }
        return out;
    }
    Bytes six_ghz() const noexcept {
        uint32_t at = 0u;
        for (Bytes r = next(at); r.count != 0u; r = next(at))
            if (r.data[0] == 21u) return r;
        return {};
    }

  private:
    Bytes file_{};
    uint32_t end_ = 0u;
};

} // namespace malum::mt6893_radio
