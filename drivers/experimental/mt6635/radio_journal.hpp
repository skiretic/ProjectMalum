// SPDX-License-Identifier: MIT
#pragma once
/* The radio's lines once more, at the end of the log. The device keeps the first 64 and the last 16 KiB of the console
 * in memory, and a whole start of macOS prints more than that, much of it statistics of Apple's Wi-Fi: a join would be
 * in the part that is lost. With malum_radio_log=N, the newest lines of the Wi-Fi and Bluetooth drivers are kept, and
 * printed again every N seconds. One complete copy is then among the last 16 KiB, whenever the run ends. */
#include <stddef.h>
#include <stdint.h>

namespace malum::radio_journal {

/* The newest whole lines that fit. No kernel calls: tests/radio_journal_test.cpp. */
class Lines {
  public:
    static constexpr uint32_t kBytes = 5120;
    void add(const char *line,
             uint32_t bytes) noexcept { // Without its end; longer than all of the room is cut.
        while (bytes && (line[bytes - 1] == '\n' || line[bytes - 1] == '\r'))
            --bytes;
        if (!bytes) return;
        if (bytes > kBytes - 1) bytes = kBytes - 1;
        uint32_t drop = 0;
        while (used_ - drop + bytes + 1 > kBytes) {
            while (text_[drop++] != '\n') {
            }
            ++lost_;
        }
        for (uint32_t i = drop; i < used_; ++i)
            text_[i - drop] = text_[i];
        used_ -= drop;
        for (uint32_t i = 0; i < bytes; ++i)
            text_[used_++] = line[i] == '\n' ? ' ' : line[i];
        text_[used_++] = '\n';
    }
    const char *text() const noexcept { return text_; }
    uint32_t used() const noexcept { return used_; }
    uint32_t lost() const noexcept { return lost_; }

  private:
    char text_[kBytes];
    uint32_t used_, lost_; // Bytes; lines that had to make room.
};

/* A radio driver's line? Then `tag` is its short name, and what comes after the returned length is the message. */
inline uint32_t radio_line(const char *format, char &tag) noexcept {
    struct Kind {
        const char *prefix;
        char tag;
    };
    constexpr Kind kinds[]{
        {"[MALUM-WIFI-NATIVE] native ", 'W'},
        {"[MALUM-WIFI-NATIVE] ", 'W'},
        {"[MT6893-CONNSYS] ", 'C'},
        {"[MT6893-WIFI] ", 'C'},
        {"[MALUM-BT] ", 'B'},
    };
    for (const auto &k : kinds) {
        uint32_t n = 0;
        while (k.prefix[n] && format[n] == k.prefix[n])
            ++n;
        if (k.prefix[n]) continue;
        // While macOS looks for a network, these come every few seconds and would push out what matters.
        constexpr const char *kDull[]{"supported channels count", "WCL scan requested"};
        for (const char *dull : kDull) {
            uint32_t m = 0;
            while (dull[m] && format[n + m] == dull[m])
                ++m;
            if (!dull[m]) return 0;
        }
        return tag = k.tag, n;
    }
    return 0;
}

/* Before the first radio driver starts. Does nothing without the boot argument. */
void start() noexcept;

} // namespace malum::radio_journal
