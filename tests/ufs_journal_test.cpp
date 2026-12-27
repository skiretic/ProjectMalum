// SPDX-License-Identifier: MIT
/* Prints sealed lines for test_mt6893_ufs.py, which damages them and reads them with ufs_lines.py. */
#include <cstdio>
#include <string>

#include "ufs_journal.hpp"

using namespace malum::ufs_journal;

int main() {
    if (prefix("[UFS] x") != 6u || prefix("[UFS]") != 0u || prefix("[U] x") != 0u || prefix("") != 0u)
        return 1;
    char out[kSealed];
    const std::string texts[] = {"link: gear 1/1\n", "  the clock: 0x3 0\n", "", std::string(400, 'x')};
    uint32_t number = 0;
    for (const auto &text : texts) {
        const uint32_t n = seal(out, number++, text.c_str());
        if (n >= kSealed || out[n] != '\0') return 1;
        std::printf("[U] %s\n", out);
    }
}
