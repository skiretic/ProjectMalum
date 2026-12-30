// SPDX-License-Identifier: MIT
//
// The few helpers that the tests share. The first thing that is wrong ends
// the test with exit code 1 and one line of text.

#pragma once

#include <initializer_list>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

inline const char *current_case = "";
inline long checks_done = 0;

[[noreturn]] inline void wrong(const char *text) {
    printf("WRONG [%s] %s\n", current_case, text);
    fflush(stdout);
    exit(1);
}

inline void check(bool good, const char *text) {
    ++checks_done;
    if (!good) wrong(text);
}

// A small generator for nonsense values; always the same row of numbers.
struct Noise {
    uint32_t state = 0x1234567;
    uint32_t next() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    }
};
