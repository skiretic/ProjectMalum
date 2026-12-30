// SPDX-License-Identifier: MIT
#pragma once
/* Pure, host-testable storage layout and write protection of the MT6893 microSD driver. The card may hold another
 * system, so macOS gets one partition of it, the outer partition. That one contains a complete disk of its own, the
 * nested disk, with its own GPT and 4096-byte blocks, and macOS sees only this disk.
 *
 * The outer partition is named by its unique GUID in the boot-args and looked up in the card's own GPT (UEFI 2.10,
 * chapter 5). Any doubt about the card's table means no disk at all. Independently of how a request got its place on the
 * card, writes are confined to the outer partition.
 */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_msdc_proto.hpp"
#include "partition_map.hpp"

namespace malum::mt6893_msdc {

/* CRC-32 as zlib, Python's zlib.crc32 and the GPT compute it. Start with 0. */
inline uint32_t crc32(uint32_t crc, const uint8_t *data, size_t len) noexcept {
    uint32_t table[256];
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint32_t v = i;
        for (uint32_t bit = 0u; bit < 8u; ++bit)
            v = (v >> 1) ^ ((v & 1u) ? 0xEDB88320u : 0u);
        table[i] = v;
    }
    crc = ~crc;
    for (size_t i = 0u; i < len; ++i)
        crc = (crc >> 8) ^ table[(crc ^ data[i]) & 0xFFu];
    return ~crc;
}

struct Guid {
    uint8_t bytes[16]; /* in GPT order: the first three groups are little-endian */
};

/* "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX", exactly 36 characters and not all zero. */
inline constexpr bool parse_guid(const char *text, uint32_t len, Guid &out) noexcept {
    constexpr uint8_t order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    if (len != 36u) return false;
    uint32_t digits = 0u, value = 0u, any = 0u;
    for (uint32_t i = 0u; i < 36u; ++i) {
        const char c = text[i];
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (c != '-') return false;
            continue;
        }
        const bool number = c >= '0' && c <= '9';
        const bool upper = c >= 'A' && c <= 'F', lower = c >= 'a' && c <= 'f';
        if (!number && !upper && !lower) return false;
        value = (value << 4) | static_cast<uint32_t>(c - (number ? '0' : upper ? 'A' - 10 : 'a' - 10));
        if ((++digits & 1u) == 0u) {
            out.bytes[order[digits / 2u - 1u]] = static_cast<uint8_t>(value & 0xFFu);
            any |= value & 0xFFu;
        }
    }
    return any != 0u;
}

/* The partition type of the outer partition, E6A24632-D35E-4B1C-AB80-D920F695FDF8. It is ours alone, so no system mounts it, and
 * neither Debian's partition nor any other can be chosen by mistake. */
inline constexpr uint8_t kOuterType[16] = {0x32, 0x46, 0xA2, 0xE6, 0x5E, 0xD3, 0x1C, 0x4B,
                                           0xAB, 0x80, 0xD9, 0x20, 0xF6, 0x95, 0xFD, 0xF8};

enum class DiskArg : uint8_t { None, Invalid, Read, Write };

inline constexpr uint32_t text_length(const char *text) noexcept {
    uint32_t n = 0u;
    while (text[n])
        ++n;
    return n;
}

/* malum_sd_read=GUID or malum_sd_write=GUID, once. Any other form of these arguments, or a second one, is Invalid. */
inline constexpr DiskArg disk_argument(const char *args, Guid &out, const char *write_name = "malum_sd_write",
                                       const char *read_name = "malum_sd_read") noexcept {
    const uint32_t write_len = text_length(write_name), read_len = text_length(read_name);
    DiskArg result = DiskArg::None;
    while (args && *args) {
        if (*args == ' ' || *args == '\t') {
            ++args;
            continue;
        }
        uint32_t len = 0u;
        while (args[len] && args[len] != ' ' && args[len] != '\t')
            ++len;
        const auto is = [&](const char *name, uint32_t name_len) {
            for (uint32_t i = 0u; i < name_len; ++i)
                if (i >= len || args[i] != name[i]) return false;
            return len == name_len || args[name_len] == '=';
        };
        const bool write = is(write_name, write_len);
        const uint32_t name_len = write ? write_len : is(read_name, read_len) ? read_len : 0u;
        if (name_len != 0u) {
            if (result != DiskArg::None || len == name_len ||
                !parse_guid(args + name_len + 1u, len - name_len - 1u, out))
                return DiskArg::Invalid;
            result = write ? DiskArg::Write : DiskArg::Read;
        }
        args += len;
    }
    return result;
}

/* The outer partition: the only sectors that may be written, and only while `open`. */
struct WriteWindow {
    uint64_t first = 0u, last = 0u;
    bool open = false;
    uint32_t partition = 0u; /* counted from 1 */
    char name[37] = {};      /* its GPT name, other than ASCII as '?' */

    constexpr bool allows(uint64_t lba, uint64_t count) const noexcept {
        return open && count != 0u && lba >= first && lba <= last && count - 1u <= last - lba;
    }
};

inline constexpr uint32_t kGptEntries = 128u;
inline constexpr uint32_t kGptEntryBytes = 128u;
inline constexpr uint32_t kGptTableBlocks = 32u;
inline constexpr uint32_t kNestedTableBlocks = 4u;                  /* the same table in 4096-byte blocks */
inline constexpr uint32_t kGptPrimaryBlocks = 2u + kGptTableBlocks; /* MBR, header, table */
inline constexpr uint32_t kGptBackupBlocks = kGptTableBlocks + 1u;  /* table, header */
/* The window must start on a 4 MiB boundary. A card rewrites whole flash blocks, so a window that starts inside a
 * flash block could take its neighbour's data with it when the power fails. */
inline constexpr uint64_t kWindowAlignBlocks = 8192u;

inline bool gpt_header_ok(const uint8_t *header, uint64_t self, uint64_t other, uint64_t table,
                          uint64_t disk_blocks, uint32_t table_blocks) noexcept {
    using storage::gpt::read;
    const uint32_t size = read<uint32_t>(header + 12);
    if (read<uint64_t>(header) != 0x5452415020494645ULL || read<uint32_t>(header + 8) != 0x00010000u ||
        size < 92u || size > kBlockSize)
        return false;
    uint8_t copy[kBlockSize];
    for (uint32_t i = 0u; i < kBlockSize; ++i)
        copy[i] = i >= 16u && i < 20u ? 0u : header[i];
    return crc32(0u, copy, size) == read<uint32_t>(header + 16) && read<uint64_t>(header + 24) == self &&
           read<uint64_t>(header + 32) == other && read<uint64_t>(header + 40) >= 2u + table_blocks &&
           read<uint64_t>(header + 40) <= read<uint64_t>(header + 48) &&
           read<uint64_t>(header + 48) < disk_blocks - 1u - table_blocks &&
           read<uint64_t>(header + 72) == table && read<uint32_t>(header + 80) == kGptEntries &&
           read<uint32_t>(header + 84) == kGptEntryBytes;
}

inline bool bytes_equal(const uint8_t *a, const uint8_t *b, size_t len) noexcept {
    uint32_t different = 0u;
    for (size_t i = 0u; i < len; ++i)
        different |= static_cast<uint32_t>(a[i] ^ b[i]);
    return different == 0u;
}

inline bool bytes_zero(const uint8_t *p, size_t len) noexcept {
    uint32_t any = 0u;
    for (size_t i = 0u; i < len; ++i)
        any |= p[i];
    return any == 0u;
}

/* `primary` holds the card's first 34 blocks, `backup` its last 33. Opens the window and returns null, or returns why
 * there is none. */
inline const char *find_write_window(const uint8_t *primary, const uint8_t *backup, uint64_t card_blocks,
                                     const Guid &wanted, WriteWindow &window) noexcept {
    using storage::gpt::read;
    window = {};
    if (card_blocks < 2u * kWindowAlignBlocks || card_blocks > (1ULL << 32)) return "unsupported card size";
    const uint8_t *mbr = primary + 446;
    if (primary[510] != 0x55u || primary[511] != 0xAAu || mbr[4] != 0xEEu || read<uint32_t>(mbr + 8) != 1u ||
        !bytes_zero(mbr + 16, 48u))
        return "no plain protective MBR";
    const uint8_t *header = primary + kBlockSize, *table = primary + 2u * kBlockSize;
    const uint8_t *header2 = backup + kGptTableBlocks * kBlockSize;
    const uint64_t end = card_blocks - 1u;
    if (!gpt_header_ok(header, 1u, end, 2u, card_blocks, kGptTableBlocks))
        return "the primary GPT header is not valid";
    if (!gpt_header_ok(header2, end, 1u, end - kGptTableBlocks, card_blocks, kGptTableBlocks))
        return "the backup GPT header is not valid";
    constexpr size_t kTableBytes = kGptEntries * kGptEntryBytes;
    if (crc32(0u, table, kTableBytes) != read<uint32_t>(header + 88) ||
        crc32(0u, backup, kTableBytes) != read<uint32_t>(header2 + 88))
        return "a GPT table has a wrong CRC";
    if (!bytes_equal(header + 40, header2 + 40, 32u) || !bytes_equal(table, backup, kTableBytes))
        return "the two GPTs differ";

    const uint64_t usable_first = read<uint64_t>(header + 40), usable_last = read<uint64_t>(header + 48);
    const uint8_t *found = nullptr;
    for (uint32_t i = 0u; i < kGptEntries; ++i) {
        const uint8_t *e = table + i * kGptEntryBytes;
        if (bytes_zero(e, 16u)) {
            if (!bytes_zero(e, kGptEntryBytes)) return "an unused GPT entry is not empty";
            continue;
        }
        const uint64_t first = read<uint64_t>(e + 32), last = read<uint64_t>(e + 40);
        if (bytes_zero(e + 16, 16u)) return "a partition has no GUID";
        if (first > last || first < usable_first || last > usable_last) return "a partition is out of range";
        for (uint32_t j = 0u; j < i; ++j) {
            const uint8_t *o = table + j * kGptEntryBytes;
            if (bytes_zero(o, 16u)) continue;
            if (bytes_equal(e + 16, o + 16, 16u)) return "two partitions have the same GUID";
            if (first <= read<uint64_t>(o + 40) && read<uint64_t>(o + 32) <= last)
                return "partitions overlap";
        }
        if (bytes_equal(e + 16, wanted.bytes, 16u)) {
            found = e;
            window.partition = i + 1u;
        }
    }
    if (!found) return "no partition has this GUID";
    if (!bytes_equal(found, kOuterType, 16u)) return "the partition is not of our own type";
    const uint64_t first = read<uint64_t>(found + 32), last = read<uint64_t>(found + 40);
    if (first % kWindowAlignBlocks != 0u) return "the partition does not start on a 4 MiB boundary";
    if ((last + 1u) % 8u != 0u) return "the partition does not end on a 4 KiB boundary";
    for (uint32_t i = 0u; i < 36u; ++i) {
        const uint16_t c = read<uint16_t>(found + 56 + i * 2u);
        if (c == 0u) break;
        window.name[i] = c >= 0x20u && c < 0x7Fu ? static_cast<char>(c) : '?';
    }
    window.first = first;
    window.last = last;
    window.open = true;
    return nullptr;
}

/* The disk that macOS sees. The only place where its block numbers become sectors of the card. */
struct Disk {
    uint64_t offset = 0u; /* its first sector */
    uint64_t blocks = 0u;
    uint32_t block_sectors = 1u; /* 1 or 8 */

    constexpr uint32_t block_bytes() const noexcept { return block_sectors * kBlockSize; }

    /* False if the request does not lie on the disk, or its buffer does not hold exactly these blocks. */
    constexpr bool to_card(uint64_t block, uint64_t count, uint64_t buffer_bytes, uint64_t &sector,
                           uint64_t &sectors) const noexcept {
        if (count == 0u || block >= blocks || count > blocks - block) return false;
        if (buffer_bytes % block_bytes() != 0u || buffer_bytes / block_bytes() != count) return false;
        sector = offset + block * block_sectors;
        sectors = count * block_sectors;
        return true;
    }
};

inline constexpr uint32_t kNestedBlockSectors = 8u;
inline constexpr uint64_t kNestedMinBlocks = 64u;

/* `start` holds the first 16 sectors of the outer partition. The nested disk's own GPT says how large it is. Returns
 * null and the disk, or why there is none. Only its primary header is checked: what is inside is macOS's business. */
inline const char *find_nested_disk(const uint8_t *start, const WriteWindow &outer, Disk &disk) noexcept {
    using storage::gpt::read;
    disk = {};
    const uint8_t *header = start + static_cast<size_t>(kNestedBlockSectors) * kBlockSize;
    if (read<uint64_t>(start + kBlockSize) == 0x5452415020494645ULL)
        return "the nested disk has 512-byte blocks";
    if (read<uint64_t>(header) != 0x5452415020494645ULL) return "the partition holds no nested disk";
    const uint64_t room = (outer.last - outer.first + 1u) / kNestedBlockSectors;
    const uint64_t last = read<uint64_t>(header + 32);
    if (last >= room) return "the nested disk is larger than its partition";
    if (last + 1u < kNestedMinBlocks || !gpt_header_ok(header, 1u, last, 2u, last + 1u, kNestedTableBlocks))
        return "the nested disk's GPT header is not valid";
    disk = {outer.first, last + 1u, kNestedBlockSectors};
    return nullptr;
}

/* CMD6: function 1 or 4 of group 1, leave the other groups. Without bit 31 the card only says whether it could. */
inline constexpr uint32_t kSwitchToHighSpeed = 0x80FFFFF1u;
inline constexpr uint32_t kSwitchToDdr50 = 0x80FFFFF4u;
inline constexpr uint32_t kAskForDdr50 = 0x00FFFFF4u;

/* The last check, on the register values that are about to act: the raw command word, its argument and the block
 * count. The word must be exactly one that this driver builds, so no other bit of it (automatic commands and the like)
 * can be set. Of the commands that change the card, only CMD24 and CMD25 inside the window pass. `app`: the previous
 * command was CMD55, which gives most numbers another meaning. */
inline constexpr bool command_allowed(uint32_t raw, uint32_t arg, uint32_t blocks, bool app,
                                      bool block_addressed, const WriteWindow &window) noexcept {
    const auto index = static_cast<uint8_t>(raw & 63u);
    const auto plain = [&](RespType resp) { return raw == encode_cmd(index, resp); };
    const auto data = [&](bool write, uint32_t bytes) {
        return raw == encode_data_cmd(index, write, bytes, blocks);
    };
    const bool one = blocks == 1u, many = blocks > 1u && blocks <= kMaxChunkBlocks;
    if (app) {
        switch (index) {
        case 6u:
            return plain(RespType::R1) && (arg == 0u || arg == 2u); /* bus width */
        case 41u:
            return plain(RespType::R3);
        case 51u:
            return data(false, 8u) && one;
        default:
            return false;
        }
    }
    switch (index) {
    case 0u:
        return plain(RespType::None);
    case 2u:
    case 9u:
        return plain(RespType::R2);
    case 3u:
    case 8u:
    case 13u:
    case 55u:
        return plain(RespType::R1);
    case 11u: /* to 1.8 V signalling */
        return plain(RespType::R1) && arg == 0u;
    case 7u:
        return plain(RespType::R1b);
    case 12u:
        return plain(RespType::R1) || plain(RespType::R1b);
    case 16u:
        return plain(RespType::R1) && arg == kBlockSize;
    case 23u: /* the block count of the next CMD25 */
        return plain(RespType::R1) && arg > 1u && arg <= kMaxChunkBlocks;
    case 6u:
        return data(false, 64u) && one &&
               (arg == kSwitchToHighSpeed || arg == kSwitchToDdr50 || arg == kAskForDdr50);
    case 17u:
        return data(false, kBlockSize) && one;
    case 18u:
        return data(false, kBlockSize) && many;
    case 24u:
        return data(true, kBlockSize) && one && block_addressed && window.allows(arg, blocks);
    case 25u:
        return data(true, kBlockSize) && many && block_addressed && window.allows(arg, blocks);
    default:
        return false;
    }
}

/* For a card that is to run in SDR104, which command_allowed() knows nothing of: the two CMD6 that ask for it and choose
 * it. They store nothing. Everything else is still up to command_allowed(). */
inline constexpr uint32_t kSwitchToSdr104 = 0x80FFFFF3u;
inline constexpr uint32_t kAskForSdr104 = 0x00FFFFF3u;
inline constexpr bool chooses_sdr104(uint32_t raw, uint32_t arg, uint32_t blocks, bool app) noexcept {
    return !app && raw == encode_data_cmd(6u, false, 64u, 1u) && blocks == 1u &&
           (arg == kSwitchToSdr104 || arg == kAskForSdr104);
}

/* malum_sd_write_test=N, once, N from 1 to 999999999. Anything else is 0: no test. */
inline constexpr uint32_t test_run_argument(const char *args,
                                            const char *name = "malum_sd_write_test") noexcept {
    const uint32_t name_len = text_length(name);
    uint32_t run = 0u;
    bool seen = false;
    while (args && *args) {
        if (*args == ' ' || *args == '\t') {
            ++args;
            continue;
        }
        uint32_t len = 0u, same = 0u;
        for (; args[len] && args[len] != ' ' && args[len] != '\t'; ++len)
            if (same == len && len < name_len && args[len] == name[len]) ++same;
        if (same == name_len && (len == name_len || args[name_len] == '=')) {
            if (seen || len < name_len + 2u || len > name_len + 10u) return 0u;
            seen = true;
            for (uint32_t i = name_len + 1u; i < len; ++i) {
                if (args[i] < '0' || args[i] > '9') return 0u;
                run = run * 10u + static_cast<uint32_t>(args[i] - '0');
            }
        }
        args += len;
    }
    return run;
}

/* What the write test puts into word `i` of sector `lba`. The mark, the sector's own number and the number of the run
 * come back every 64 bytes, so that even a piece of such a sector is recognised wherever it lies. */
inline constexpr uint64_t kTestMark = 0x3154574D554C414DULL; /* "MALUMWT1" */
inline constexpr uint64_t test_word(uint64_t lba, uint32_t run, uint32_t i) noexcept {
    if (i % 8u == 0u) return kTestMark;
    if (i % 8u == 1u) return lba;
    if (i % 8u == 2u) return run;
    uint64_t v = ((lba << 6) | i) + (static_cast<uint64_t>(run) << 40) + 0x9E3779B97F4A7C15ULL;
    v = (v ^ (v >> 30)) * 0xBF58476D1CE4E5B9ULL;
    return v ^ (v >> 27);
}

struct Range {
    uint64_t lba, count;
};
inline constexpr uint32_t kTestRanges = 6u;
/* Both edges, single sectors, odd places, and 8 MiB in the middle. Known to the checker, too. */
inline constexpr Range test_range_at(const WriteWindow &w, uint32_t n) noexcept {
    const uint64_t middle = w.first + (w.last - w.first) / 2u;
    const Range all[kTestRanges] = {{w.first, 1u},         {w.first + 1u, 2u},    {w.first + 3u, 300u},
                                    {middle + 5u, 16384u}, {w.last - 127u, 127u}, {w.last, 1u}};
    return all[n];
}

inline constexpr char kScratchName[] = "MALUM-SCRATCH";
inline constexpr bool is_scratch(const WriteWindow &window) noexcept {
    for (uint32_t i = 0u; i < sizeof(kScratchName); ++i)
        if (window.name[i] != kScratchName[i]) return false;
    return window.open;
}

} // namespace malum::mt6893_msdc
