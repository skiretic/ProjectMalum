// SPDX-License-Identifier: MIT
//
// What the three tests share: a check that ends the test with its name, and
// numbers that are the same in every run.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>

inline const char *current_case = "";

// The first failure ends everything. The name in brackets is what LOG.md quotes.
#define REQUIRE(condition, name, ...)                                                                        \
    do {                                                                                                     \
        if (!(condition)) {                                                                                  \
            std::printf("FAIL [%s] in case \"%s\": ", name, current_case);                                   \
            std::printf(__VA_ARGS__);                                                                        \
            std::printf("\n");                                                                               \
            std::fflush(stdout);                                                                             \
            std::_Exit(1);                                                                                   \
        }                                                                                                    \
    } while (0)

// Constant expressions are also checked by the compiler. faults.py switches that
// off, so that a check with a name has to find the mistake.
#ifdef PLANTED
#define AT_COMPILE_TIME(...) static_assert(true)
#else
#define AT_COMPILE_TIME(...) static_assert(__VA_ARGS__)
#endif

struct Random {
    uint64_t state;
    explicit Random(uint64_t seed) : state(seed * 0x9E3779B97F4A7C15ull + 1) {}
    uint32_t next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return static_cast<uint32_t>(state >> 16);
    }
    uint32_t below(uint32_t limit) { return next() % limit; }
};
