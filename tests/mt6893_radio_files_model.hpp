// SPDX-License-Identifier: MIT
/* Made-up firmware and calibration files in the formats of the real ones. */
#pragma once
#include "mt6893_connsys_cold_model.hpp"

namespace model {
using malum::mt6893_wifi::Bytes;

inline Bytes view(const Buffer &b) { return {b.data(), static_cast<uint32_t>(b.size())}; }

/* Made-up files in the real formats. */
inline Buffer filler(size_t n, uint8_t seed) {
    Buffer b(n);
    for (size_t i = 0; i < n; ++i) b[i] = static_cast<uint8_t>(seed + i * 7 + i / 251);
    return b;
}
inline Buffer rom(uint32_t address, size_t n, uint8_t seed) {
    Buffer b(48);
    put32(b, 24, address);
    const Buffer body = filler(n, seed);
    b.insert(b.end(), body.begin(), body.end());
    return b;
}
inline Buffer patch() {
    Buffer b(30);
    b[26] = 1;
    const Buffer body = filler(5698, 9);
    b.insert(b.end(), body.begin(), body.end());
    return b;
}
struct MainPart {
    uint32_t address, bytes;
    uint8_t features;
};
inline Buffer main_file(const std::vector<MainPart> &parts) {
    Buffer b;
    for (const MainPart &p : parts) {
        const Buffer body = filler(p.bytes, static_cast<uint8_t>(p.address >> 12));
        b.insert(b.end(), body.begin(), body.end());
    }
    b.resize(b.size() + 0x6C, 'v');
    for (const MainPart &p : parts) {
        const size_t at = b.size();
        b.resize(at + 40);
        put32(b, at + 16, p.address);
        put32(b, at + 20, p.bytes);
        b[at + 24] = p.features;
    }
    b.resize(b.size() + 36);
    b[b.size() - 34] = static_cast<uint8_t>(parts.size());
    return b;
}
inline const std::vector<MainPart> kParts = {{0x00104000, 0x1650, 0}, {0x00201C00, 0x1401, 0}, {0x00404000, 0x72E0, 0},
                                         {0xF031E000, 0x8000, 0x80}, {0xF03C1800, 0x3003, 0x80}};
inline Buffer device_data() {
    Buffer b(256);
    const uint8_t address[6] = {2, 0x11, 0x22, 0x33, 0x44, 0x55};
    std::memcpy(&b[4], address, 6);
    for (uint8_t id = 0; id < 12; ++id) {
        const uint8_t n = id == 0 ? 3 : static_cast<uint8_t>(50 + id);
        b.push_back(id);
        b.push_back(n);
        b.push_back(0);
        b.insert(b.end(), n, id);
    }
    b.resize(b.size() + 100);
    return b;
}
inline Buffer package(const std::vector<std::pair<File, Buffer>> &files) {
    Buffer b(16 + files.size() * 16);
    std::memcpy(&b[0], "MRADIO01", 8);
    put32(b, 8, static_cast<uint32_t>(files.size()));
    for (size_t i = 0; i < files.size(); ++i) {
        const size_t at = 16 + i * 16;
        put32(b, at, static_cast<uint32_t>(files[i].first));
        put32(b, at + 4, static_cast<uint32_t>(b.size()));
        put32(b, at + 8, static_cast<uint32_t>(files[i].second.size()));
        put32(b, at + 12, crc32(view(files[i].second)));
        b.insert(b.end(), files[i].second.begin(), files[i].second.end());
    }
    put32(b, 12, static_cast<uint32_t>(b.size()));
    return b;
}
inline std::vector<std::pair<File, Buffer>> good_files() {
    return {{File::WifiMcuRom, rom(0xF0230000, 1001, 1)},
                    {File::WifiRom, rom(0xF02B0000, 5000, 2)},
                    {File::WifiPatch, patch()},
                    {File::WifiMain, main_file(kParts)},
                    {File::WifiData, device_data()}};
}
inline Buffer good_package() { return package(good_files()); }

} // namespace model
