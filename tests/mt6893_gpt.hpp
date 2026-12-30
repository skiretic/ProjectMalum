// SPDX-License-Identifier: MIT
#pragma once
/* Builds the GPT of a test card. Its own CRC and field writes, so that it does not share a mistake with the driver. */
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace testgpt {
inline const std::string kApfs = "7C3457EF-0000-11AA-AA11-00306543ECAC";
inline const std::string kOuter = "E6A24632-D35E-4B1C-AB80-D920F695FDF8";
inline const std::string kBasic = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7";
inline const std::string kLinux = "0FC63DAF-8483-4772-8E79-3D69D8477DE4";
inline const std::string kBootId = "11111111-2222-3333-4444-555555555501";
inline const std::string kDebianId = "11111111-2222-3333-4444-555555555502";
inline const std::string kMacId = "0A1B2C3D-4E5F-6071-8293-A4B5C6D7E8F9";

struct Part {
    std::string type, id;
    uint64_t first, last;
    std::string name;
};

inline uint32_t crc(const uint8_t *p, size_t n) {
    uint32_t c = ~0u;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; ++k)
            c = (c & 1u) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}
template <class T> void put(uint8_t *p, T v) {
    std::memcpy(p, &v, sizeof(v));
}
inline void put_guid(uint8_t *p, const std::string &s) {
    std::string h;
    for (char c : s)
        if (c != '-') h += c;
    uint8_t b[16];
    for (int i = 0; i < 16; ++i)
        b[i] = static_cast<uint8_t>(std::stoul(h.substr(static_cast<size_t>(i) * 2u, 2u), nullptr, 16));
    const int order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    for (int i = 0; i < 16; ++i)
        p[i] = b[order[i]];
}

struct Card {
    uint64_t blocks;
    std::vector<uint8_t> primary = std::vector<uint8_t>(34u * 512u),
                         backup = std::vector<uint8_t>(33u * 512u);

    uint8_t *header(bool second) { return second ? &backup[32u * 512u] : &primary[512u]; }
    uint8_t *entry(bool second, uint32_t i) { return (second ? backup.data() : &primary[1024u]) + i * 128u; }
    /* Make the CRCs right again after a change. */
    void seal() {
        for (bool second : {false, true}) {
            uint8_t *h = header(second);
            put<uint32_t>(h + 88, crc(entry(second, 0u), 16384u));
            put<uint32_t>(h + 16, 0u);
            put<uint32_t>(h + 16, crc(h, 92u));
        }
    }
};

inline Card make(uint64_t blocks, const std::vector<Part> &parts) {
    Card c{blocks};
    c.primary[446 + 4] = 0xEEu;
    put<uint32_t>(&c.primary[446 + 8], 1u);
    put<uint32_t>(&c.primary[446 + 12], static_cast<uint32_t>(blocks - 1u));
    c.primary[510] = 0x55u;
    c.primary[511] = 0xAAu;
    for (bool second : {false, true}) {
        uint8_t *h = c.header(second);
        std::memcpy(h, "EFI PART", 8u);
        put<uint32_t>(h + 8, 0x10000u);
        put<uint32_t>(h + 12, 92u);
        put<uint64_t>(h + 24, second ? blocks - 1u : 1u);
        put<uint64_t>(h + 32, second ? 1u : blocks - 1u);
        put<uint64_t>(h + 40, 34u);
        put<uint64_t>(h + 48, blocks - 34u);
        put_guid(h + 56, "99999999-8888-7777-6666-555555555555");
        put<uint64_t>(h + 72, second ? blocks - 33u : 2u);
        put<uint32_t>(h + 80, 128u);
        put<uint32_t>(h + 84, 128u);
        for (uint32_t i = 0u; i < parts.size(); ++i) {
            uint8_t *e = c.entry(second, i);
            put_guid(e, parts[i].type);
            put_guid(e + 16, parts[i].id);
            put<uint64_t>(e + 32, parts[i].first);
            put<uint64_t>(e + 40, parts[i].last);
            for (size_t k = 0; k < parts[i].name.size(); ++k)
                put<uint16_t>(e + 56 + k * 2u, static_cast<uint16_t>(parts[i].name[k]));
        }
    }
    c.seal();
    return c;
}

/* The first 16 sectors of a disk of `blocks` blocks of 4096 bytes. */
inline std::vector<uint8_t> nested(uint64_t blocks) {
    std::vector<uint8_t> d(16u * 512u);
    d[446 + 4] = 0xEEu;
    d[510] = 0x55u;
    d[511] = 0xAAu;
    uint8_t *h = &d[4096u];
    std::memcpy(h, "EFI PART", 8u);
    put<uint32_t>(h + 8, 0x10000u);
    put<uint32_t>(h + 12, 92u);
    put<uint64_t>(h + 24, 1u);
    put<uint64_t>(h + 32, blocks - 1u);
    put<uint64_t>(h + 40, 6u);
    put<uint64_t>(h + 48, blocks - 6u);
    put<uint64_t>(h + 72, 2u);
    put<uint32_t>(h + 80, 128u);
    put<uint32_t>(h + 84, 128u);
    put<uint32_t>(h + 16, crc(h, 92u));
    return d;
}

/* Like the shared card: boot, Debian, macOS, and a rest. */
inline std::vector<Part> shared(const std::string &name = "macOS") {
    return {{kBasic, kBootId, 8192u, 16383u, "boot"},
            {kLinux, kDebianId, 16384u, 24575u, "debian"},
            {kOuter, kMacId, 24576u, 98303u, name}};
}
} // namespace testgpt
