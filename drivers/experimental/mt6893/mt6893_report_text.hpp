// SPDX-License-Identifier: MIT
#pragma once
/* The file with the reports: text only, no kernel calls (tests/mt6893_report_text_test.cpp). The page that they come from is
 * boards/experimental/retroid-pocket-4-pro/boot/crash_report.h. */

#include <stdint.h>

#include "../../../boards/experimental/retroid-pocket-4-pro/boot/crash_report.h"

namespace malum::mt6893_report {

inline constexpr uint32_t kFileBytes = 96u * 1024u; /* the oldest reports fall off its end */
inline constexpr char kFirstLine[] =
    "Why macOS on this device ended badly, the newest first. Nothing private.\n";
inline constexpr uint32_t kFirstBytes = sizeof(kFirstLine) - 1u;

/* Text that never leaves its room. */
class Writer {
  public:
    Writer(char *to, uint32_t room) noexcept : to_(to), room_(room) {}
    void character(char c) noexcept {
        if (used_ < room_) to_[used_++] = c;
    }
    void word(const char *s) noexcept {
        while (*s)
            character(*s++);
    }
    void number(uint64_t v, uint32_t digits = 1u) noexcept {
        char text[20];
        uint32_t n = 0u;
        for (; v != 0u || n < digits; v /= 10u)
            text[n++] = static_cast<char>('0' + v % 10u);
        while (n != 0u)
            character(text[--n]);
    }
    /* Unix time as 2026-12-29 22:45:34 UTC. The date: civil_from_days by Howard Hinnant, public domain. */
    void time(uint64_t t) noexcept {
        const uint64_t days = t / 86400u + 719468u, era = days / 146097u, of_era = days % 146097u;
        const uint64_t year =
            (of_era - of_era / 1460u + of_era / 36524u - of_era / 146096u) / 365u; /* from March on */
        const uint64_t of_year = of_era - (365u * year + year / 4u - year / 100u),
                       m = (5u * of_year + 2u) / 153u;
        const uint64_t month = m < 10u ? m + 3u : m - 9u;
        number(year + era * 400u + (month <= 2u));
        character('-');
        number(month, 2u);
        character('-');
        number(of_year - (153u * m + 2u) / 5u + 1u, 2u);
        const uint64_t parts[]{t / 3600u % 24u, t / 60u % 60u, t % 60u};
        for (uint32_t i = 0u; i < 3u; ++i) {
            character(i == 0u ? ' ' : ':');
            number(parts[i], 2u);
        }
        word(" UTC");
    }
    uint32_t used() const noexcept { return used_; }

  private:
    char *to_;
    uint32_t room_, used_ = 0u;
};

/* One report. `now`: Unix time of this writing; when the end was, nobody knows but the panic's own text. */
inline void write(Writer &out, cr_bytes page, uint64_t now) noexcept {
    out.word("\n=== ");
    out.time(now);
    out.word(", found after the next start: ");
    out.word(cr_cause(cr_get(page, CR_CAUSE)));
    out.word(", ");
    out.number(cr_get(page, CR_ALIVE));
    out.word(" s after its start\n");
    const auto text = [&](uint32_t at) {
        const auto c = static_cast<char>(page[at]);
        out.character(c == '\n' || (c >= ' ' && c <= '~') ? c : '?');
    };
    if (page[CR_REASON]) {
        out.word("=== ");
        for (uint32_t i = 0u; i < CR_REASON_SIZE && page[CR_REASON + i]; ++i)
            text(CR_REASON + i);
        out.character('\n');
    }
    if (const uint64_t lost = cr_get(page, CR_LOST)) {
        out.word("=== ends before this one of which nothing is left: ");
        out.number(lost);
        out.character('\n');
    }
    const uint64_t count = cr_get(page, CR_COUNT);
    uint64_t i = count > CR_TEXT_SIZE ? count - CR_TEXT_SIZE : 0u;
    if (i != 0u) /* the first line has lost its beginning */
        while (i < count && page[CR_TEXT + i++ % CR_TEXT_SIZE] != '\n') {
        }
    for (; i < count; ++i)
        text(CR_TEXT + static_cast<uint32_t>(i % CR_TEXT_SIZE));
}

/* `file` holds kFirstLine and a new report, `used` bytes in all, and the old file is `old`. Puts the old reports behind the
 * new one, as many bytes as fit. Returns the size of the file. Never less than the old one had: it is written over it. */
inline uint32_t append_old(char *file, uint32_t used, const char *old, uint32_t bytes) noexcept {
    for (uint32_t i = kFirstBytes; i < bytes && used < kFileBytes; ++i)
        file[used++] = old[i];
    return used;
}
/* Only a file of ours is written over. An empty one is what a crash during the first writing leaves. */
inline bool is_ours(const char *file, uint32_t bytes) noexcept {
    if (bytes == 0u) return true;
    if (bytes < kFirstBytes) return false;
    for (uint32_t i = 0u; i < kFirstBytes; ++i)
        if (file[i] != kFirstLine[i]) return false;
    return true;
}

} // namespace malum::mt6893_report
