// SPDX-License-Identifier: MIT
#pragma once
/* Finds the outer partition (mt6893_write_window.hpp) in the GPT of a UFS unit with 4096-byte blocks. No kernel
 * dependencies, host-tested.
 *
 * The machine's own table is not quite what UEFI asks for: its first partition begins below the first usable block, and its
 * backup table does not lie right before the backup header. Both are accepted, as long as no partition touches a table.
 * Everything else has to be right: any doubt means no disk.
 *
 * The partition has our own type, except in the build for the device's userdata (ufs_userdata.hpp): there the table must not
 * change, so the partition keeps its type, and its number, name and place have to be the known ones instead. */

#include "ufs_guard.hpp"

namespace malum::ufs {

inline constexpr uint32_t kTableBytes = mt6893_msdc::kGptEntries * mt6893_msdc::kGptEntryBytes;
inline constexpr uint32_t kTableBlocks = kTableBytes / kBlockBytes;
inline constexpr uint32_t kPrimaryBlocks = 2u + kTableBlocks; /* MBR, header, table */
inline constexpr uint32_t kBackupBlocks = 64u;  /* the end of the unit, with the backup table and header */
inline constexpr uint64_t kWindowAlign = 1024u; /* 4 MiB, more than a flash block that is shared could need */
static_assert(kTableBlocks == 4u);

inline bool header_ok(const uint8_t *h, uint64_t self, uint64_t other) noexcept {
    using storage::gpt::read;
    const uint32_t size = read<uint32_t>(h + 12);
    if (read<uint64_t>(h) != 0x5452415020494645ULL || read<uint32_t>(h + 8) != 0x00010000u || size < 92u ||
        size > 512u)
        return false;
    uint8_t copy[512];
    for (uint32_t i = 0u; i < 512u; ++i)
        copy[i] = i >= 16u && i < 20u ? uint8_t{0} : h[i];
    return mt6893_msdc::crc32(0u, copy, size) == read<uint32_t>(h + 16) && read<uint64_t>(h + 24) == self &&
           read<uint64_t>(h + 32) == other && read<uint32_t>(h + 80) == mt6893_msdc::kGptEntries &&
           read<uint32_t>(h + 84) == mt6893_msdc::kGptEntryBytes;
}

/* A partition's name in the table, all of it. */
inline bool name_is(const uint8_t *utf16, const char *name) noexcept {
    for (uint32_t i = 0u; i < 36u; ++i) {
        if (storage::gpt::read<uint16_t>(utf16 + i * 2u) != static_cast<uint8_t>(*name)) return false;
        if (*name != '\0') ++name;
    }
    return *name == '\0';
}

/* `primary` holds the unit's first 6 blocks, `backup` its last 64. Opens the window and returns null, or says why not. */
inline const char *find_window(const uint8_t *primary, const uint8_t *backup, uint64_t blocks,
                               const Guid &wanted, WriteWindow &window) noexcept {
    using mt6893_msdc::bytes_equal;
    using mt6893_msdc::bytes_zero;
    using storage::gpt::read;
    window = {};
    if (blocks < 4u * kWindowAlign || blocks > (1ULL << 32)) return "unsupported size";
    const uint8_t *mbr = primary + 446;
    if (primary[510] != 0x55u || primary[511] != 0xAAu || mbr[4] != 0xEEu || read<uint32_t>(mbr + 8) != 1u ||
        !bytes_zero(mbr + 16, 48u))
        return "no plain protective MBR";
    const uint64_t end = blocks - 1u, backup_first = blocks - kBackupBlocks;
    const uint8_t *header = primary + kBlockBytes, *table = primary + 2u * kBlockBytes;
    const uint8_t *header2 = backup + (kBackupBlocks - 1u) * kBlockBytes;
    if (!header_ok(header, 1u, end) || read<uint64_t>(header + 72) != 2u)
        return "the primary GPT header is not valid";
    if (!header_ok(header2, end, 1u)) return "the backup GPT header is not valid";
    const uint64_t usable_first = read<uint64_t>(header + 40), usable_last = read<uint64_t>(header + 48);
    const uint64_t table2_at = read<uint64_t>(header2 + 72);
    if (table2_at < backup_first || table2_at > end - kTableBlocks || usable_last >= table2_at ||
        usable_first < kPrimaryBlocks || usable_first > usable_last)
        return "a GPT table lies in a wrong place";
    const uint8_t *table2 = backup + (table2_at - backup_first) * kBlockBytes;
    if (mt6893_msdc::crc32(0u, table, kTableBytes) != read<uint32_t>(header + 88) ||
        mt6893_msdc::crc32(0u, table2, kTableBytes) != read<uint32_t>(header2 + 88))
        return "a GPT table has a wrong CRC";
    if (!bytes_equal(header + 40, header2 + 40, 32u) || !bytes_equal(table, table2, kTableBytes))
        return "the two GPTs differ";

    const uint8_t *found = nullptr;
    uint32_t number = 0u, used = 0u;
    for (uint32_t i = 0u; i < mt6893_msdc::kGptEntries; ++i) {
        const uint8_t *e = table + i * mt6893_msdc::kGptEntryBytes;
        if (bytes_zero(e, 16u)) {
            if (!bytes_zero(e, mt6893_msdc::kGptEntryBytes)) return "an unused GPT entry is not empty";
            continue;
        }
        const uint64_t first = read<uint64_t>(e + 32), last = read<uint64_t>(e + 40);
        ++used;
        if (bytes_zero(e + 16, 16u)) return "a partition has no GUID";
        if (first > last || first < kPrimaryBlocks || last > usable_last)
            return "a partition is out of range";
        for (uint32_t j = 0u; j < i; ++j) {
            const uint8_t *o = table + j * mt6893_msdc::kGptEntryBytes;
            if (bytes_zero(o, 16u)) continue;
            if (bytes_equal(e + 16, o + 16, 16u)) return "two partitions have the same GUID";
            if (first <= read<uint64_t>(o + 40) && read<uint64_t>(o + 32) <= last)
                return "partitions overlap";
        }
        if (bytes_equal(e + 16, wanted.bytes, 16u)) {
            found = e;
            number = i + 1u;
        }
    }
    if (!found) return "no partition has this GUID";
    const uint64_t first = read<uint64_t>(found + 32), end_of_it = read<uint64_t>(found + 40);
    uint64_t last = end_of_it;
    if (kUserdataBuild) {
        if (blocks != userdata::kUnitBlocks || used != userdata::kPartitions)
            return "this is not the table that the build was made for";
        if (number != userdata::kPartition || first != userdata::kFirst || end_of_it != userdata::kLast ||
            !name_is(found + 56, userdata::kName))
            return "the partition is not userdata, or lies elsewhere";
        last = userdata::kWriteLast;
    } else if (!bytes_equal(found, mt6893_msdc::kOuterType, 16u)) {
        return "the partition is not of our own type";
    }
    if (first < usable_first || first % kWindowAlign != 0u)
        return "the partition does not start on a 4 MiB boundary";
    for (uint32_t i = 0u; i < 36u; ++i) {
        const uint16_t c = read<uint16_t>(found + 56 + i * 2u);
        if (c == 0u) break;
        window.name[i] = c >= 0x20u && c < 0x7Fu ? static_cast<char>(c) : '?';
    }
    window.partition = number;
    window.first = first;
    window.last = last;
    window.open = true;
    return nullptr;
}

/* The disk that macOS sees, in blocks of the unit. */
struct Disk {
    uint64_t offset = 0u, blocks = 0u;
    bool nested = false;

    /* False if the request does not lie on the disk, or its buffer does not hold exactly these blocks. */
    constexpr bool to_unit(uint64_t block, uint64_t count, uint64_t buffer_bytes,
                           uint64_t &lba) const noexcept {
        if (count == 0u || block >= blocks || count > blocks - block) return false;
        if (buffer_bytes % kBlockBytes != 0u || buffer_bytes / kBlockBytes != count) return false;
        lba = offset + block;
        return true;
    }
};

/* `start` holds the first 2 blocks of the outer partition. */
inline const char *find_nested_disk(const uint8_t *start, const WriteWindow &outer, Disk &disk) noexcept {
    using storage::gpt::read;
    disk = {};
    const uint8_t *header = start + kBlockBytes;
    if (read<uint64_t>(start + 512) == 0x5452415020494645ULL) return "the nested disk has 512-byte blocks";
    if (read<uint64_t>(header) != 0x5452415020494645ULL) return "the partition holds no nested disk";
    const uint64_t last = read<uint64_t>(header + 32);
    if (last > outer.last - outer.first) return "the nested disk is larger than its partition";
    if (last + 1u < mt6893_msdc::kNestedMinBlocks ||
        !mt6893_msdc::gpt_header_ok(header, 1u, last, 2u, last + 1u, mt6893_msdc::kNestedTableBlocks))
        return "the nested disk's GPT header is not valid";
    disk = {outer.first, last + 1u, true};
    return nullptr;
}

/* Any sign of a disk or container of macOS in the first 2 blocks of a partition, valid or not. */
inline bool may_hold_macos(const uint8_t *start) noexcept {
    using storage::gpt::read;
    return read<uint64_t>(start + 512) == 0x5452415020494645ULL ||
           read<uint64_t>(start + kBlockBytes) == 0x5452415020494645ULL ||
           read<uint32_t>(start + 32) == 0x4253584Eu; /* "NXSB" */
}

} // namespace malum::ufs
