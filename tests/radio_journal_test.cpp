// SPDX-License-Identifier: MIT
/* Host test: the newest radio lines stay whole, and only a radio driver's lines are taken. */
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>

#include "radio_journal.hpp"

using namespace malum::radio_journal;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char *what) {
        if (!ok) std::fprintf(stderr, "FAIL %s\n", what), ++failures;
    };
    Lines lines{};
    std::deque<std::string> kept;
    size_t bytes = 0;
    unsigned dropped = 0, x = 1;
    for (unsigned i = 0; i < 5000; ++i) {
        x = x * 1103515245u + 12345u;
        const std::string s =
            std::to_string(i) + std::string(1 + (x >> 16) % 190, static_cast<char>('a' + i % 26));
        lines.add((s + "\n").c_str(), static_cast<uint32_t>(s.size() + 1));
        kept.push_back(s);
        for (bytes += s.size() + 1; bytes > Lines::kBytes; kept.pop_front(), ++dropped)
            bytes -= kept.front().size() + 1;
        std::string all;
        for (const auto &k : kept)
            all += k + "\n";
        if (std::string(lines.text(), lines.used()) != all || lines.lost() != dropped) {
            check(false, "the newest lines, whole and in order");
            break;
        }
    }
    const std::string huge(9000, 'z');
    lines.add(huge.data(), 9000);
    check(lines.used() == Lines::kBytes && lines.text()[Lines::kBytes - 1] == '\n',
          "a line longer than the room");
    const uint32_t before = lines.used();
    lines.add("\n", 1);
    check(lines.used() == before, "an empty line");
    char tag = 0;
    check(radio_line("[MALUM-WIFI-NATIVE] native WCL scan complete", tag) == 27 && tag == 'W',
          "macOS's side");
    check(radio_line("[MALUM-WIFI-NATIVE] SAE started", tag) == 20 && tag == 'W', "macOS's side, short");
    check(radio_line("[MT6893-CONNSYS] join: ", tag) == 17 && tag == 'C', "the chip's side");
    check(radio_line("[MALUM-BT] x", tag) == 11 && tag == 'B', "Bluetooth");
    check(!radio_line("[MALUM-WIFI-NATIVE] native WCL scan requested type=1", tag), "dull lines");
    check(!radio_line("[MT6893-SD] x", tag) && !radio_line("[MALUM", tag) && !radio_line("", tag), "others");
    if (!failures) std::puts("radio journal: OK");
    return failures != 0;
}
