// SPDX-License-Identifier: MIT
#pragma once
/* The UFS driver's lines with a number and a checksum. The device's console is read from memory after a reset, which turns
 * over single bits in it. With malum_ufs_log=1 each line is printed a second time at once, as "[U] NNN text ~CRC", and all
 * of them again after the start and later. boards/experimental/retroid-pocket-4-pro/boot/ufs_lines.py finds the good copies.
 * No kernel calls here: tests/ufs_journal_test.cpp. */
#include <stddef.h>
#include <stdint.h>

#include "mt6893_write_window.hpp"

namespace malum::ufs_journal {

inline constexpr char kPrefix[] = "[UFS] ";
inline constexpr uint32_t kText = 160u, kSealed = kText + 16u;

/* What comes before a driver line's message, or 0 for another driver's line. */
inline uint32_t prefix(const char *format) noexcept {
    uint32_t n = 0u;
    while (kPrefix[n] != '\0' && format[n] == kPrefix[n])
        ++n;
    return kPrefix[n] == '\0' ? n : 0u;
}

/* "NNN text ~CRC": the CRC-32 of everything before " ~". A longer text is cut. Returns the length. */
inline uint32_t seal(char (&out)[kSealed], uint32_t number, const char *text) noexcept {
    uint32_t n = 0u;
    for (uint32_t unit = 100u; unit != 0u; unit /= 10u)
        out[n++] = static_cast<char>('0' + number / unit % 10u);
    out[n++] = ' ';
    for (; *text != '\0' && *text != '\n' && n < kText; ++text)
        out[n++] = *text;
    const uint32_t crc = mt6893_msdc::crc32(0u, reinterpret_cast<const uint8_t *>(out), n);
    out[n++] = ' ';
    out[n++] = '~';
    for (uint32_t shift = 32u; shift != 0u;) {
        shift -= 4u;
        out[n++] = "0123456789abcdef"[crc >> shift & 0xFu];
    }
    out[n] = '\0';
    return n;
}

/* With malum_ufs_log=1. Before the driver's first line. */
void start() noexcept;
/* A line for the console, after it was printed. */
void note(const char *format, const uint64_t *arguments, size_t count) noexcept;

} // namespace malum::ufs_journal
