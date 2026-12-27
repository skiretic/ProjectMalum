// SPDX-License-Identifier: MIT
#pragma once
/* The GPT of a test unit with 4096-byte blocks, laid out like the machine's own: usable blocks from 34 although the
 * table ends at 5, a partition below that, and the backup table 7 blocks before the end. */
#include "mt6893_gpt.hpp"

namespace testgpt {
constexpr uint32_t kUfsBlock = 4096u;

struct Unit {
    uint64_t blocks;
    std::vector<uint8_t> primary = std::vector<uint8_t>(6u * kUfsBlock),
                         backup = std::vector<uint8_t>(64u * kUfsBlock);
    uint8_t *header(bool second) { return second ? &backup[63u * kUfsBlock] : &primary[kUfsBlock]; }
    uint8_t *entry(bool second, uint32_t i) {
        return (second ? &backup[56u * kUfsBlock] : &primary[2u * kUfsBlock]) + i * 128u;
    }
    void seal() {
        for (bool second : {false, true}) {
            uint8_t *h = header(second);
            put<uint32_t>(h + 88, crc(entry(second, 0u), 16384u));
            put<uint32_t>(h + 16, 0u);
            put<uint32_t>(h + 16, crc(h, 92u));
        }
    }
};

inline Unit make_unit(uint64_t blocks, const std::vector<Part> &parts) {
    const Card c = make(blocks, parts); /* headers and entries, to be moved to their places here */
    Unit u{blocks};
    std::memcpy(&u.primary[0], &c.primary[0], 512u);
    for (bool second : {false, true}) {
        Card from = c;
        std::memcpy(u.header(second), from.header(second), 512u);
        std::memcpy(u.entry(second, 0u), from.entry(second, 0u), 16384u);
        put<uint64_t>(u.header(second) + 48, blocks - 9u);
        put<uint64_t>(u.header(second) + 72, second ? blocks - 8u : 2u);
    }
    u.seal();
    return u;
}

inline std::vector<Part> ufs_parts(const std::string &name = "macOS") {
    return {{kBasic, kBootId, 8u, 135u, "misc"},
            {kBasic, kDebianId, 136u, 4095u, "firmware"},
            {kOuter, kMacId, 4096u, 36863u, name},
            {kBasic, "11111111-2222-3333-4444-555555555503", 36864u, 65000u, "userdata"}};
}
/* 60 partitions as on the device: the places of the last four are the real ones. */
inline std::vector<Part> device_parts() {
    std::vector<Part> v;
    const auto id = [](uint32_t i) {
        return "22222222-2222-3333-4444-5555555555" + std::string(1, static_cast<char>('0' + i / 10u)) +
               std::string(1, static_cast<char>('0' + i % 10u));
    };
    v.push_back({kBasic, id(1u), 8u, 135u, "misc"});
    for (uint32_t i = 2u; i <= 56u; ++i)
        v.push_back({kBasic, i == 2u ? kDebianId : id(i), i == 2u ? 136u : (i - 1u) * 6144u,
                     i == 56u ? 354303u : i * 6144u - 1u, "firmware" + std::to_string(i)});
    v.push_back({kBasic, id(57u), 354304u, 1927167u, "super"});
    v.push_back({kBasic, kMacId, 1927168u, 31231991u, "userdata"});
    v.push_back({kBasic, id(59u), 31231992u, 31236087u, "mrdump"});
    v.push_back({kBasic, id(60u), 31236088u, 31240183u, "flashinfo"});
    return v;
}
} // namespace testgpt
