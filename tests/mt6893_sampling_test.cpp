// SPDX-License-Identifier: MIT
// Test of mt6893_sampling.hpp against a slow check that follows the wording of
// the requirement instead of the method of the code.

#include "mt6893_sampling.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>

using namespace malum::mt6893_sampling;

static_assert(choose(0xFFFFFFFFu).usable && choose(0xFFFFFFFFu).room == 32);
static_assert(!choose(0).usable && choose(0).room == 0);
static_assert(noexcept(choose(0)));

namespace {

unsigned long checked = 0;

[[noreturn]] void fail(uint32_t word, const char *why) {
    const Choice c = choose(word);
    std::printf("FAILED 0x%08x: %s (usable %d step %u room %u)\n", word, why, c.usable, c.step, c.room);
    std::exit(1);
}

bool works(uint32_t word, int step) {
    return step >= 0 && step < 32 && ((word >> step) & 1u);
}

int distance(uint32_t word, int step) {
    int d = 0;
    while (works(word, step - d) && works(word, step + d))
        ++d;
    return d; // 0 for a step that failed
}

int range_around(uint32_t word, int step) {
    if (!works(word, step)) return 0;
    int first = step, last = step;
    while (works(word, first - 1))
        --first;
    while (works(word, last + 1))
        ++last;
    return last - first + 1;
}

void check(uint32_t word) {
    ++checked;
    const Choice c = choose(word);
    int farthest = 0;
    bool any_usable = false;
    for (int s = 0; s < 32; ++s) {
        farthest = std::max(farthest, distance(word, s));
        any_usable = any_usable || range_around(word, s) >= 8;
    }
    if (word == 0) {
        if (c.usable || c.room != 0) fail(word, "nothing worked");
        return;
    }
    if (c.step > 31 || !works(word, c.step)) fail(word, "step did not work");
    if (distance(word, c.step) != farthest) fail(word, "a safer step exists");
    if (c.room != range_around(word, c.step)) fail(word, "room is wrong");
    if (c.usable != (c.room >= 8)) fail(word, "usable does not fit room");
    if (c.usable != any_usable) fail(word, "a range that is long enough was missed");
}

uint32_t range(int first, int length) {
    return static_cast<uint32_t>(((uint64_t{1} << length) - 1) << first);
}

void expect(uint32_t word, bool usable, int room) {
    check(word);
    if (choose(word).usable != usable || choose(word).room != room) fail(word, "named case");
}

} // namespace

int main() {
    // Every word with one or two ranges.
    for (int a = 0; a < 32; ++a) {
        for (int la = 1; a + la <= 32; ++la) {
            check(range(a, la));
            for (int b = a + la + 1; b < 32; ++b) {
                for (int lb = 1; b + lb <= 32; ++lb)
                    check(range(a, la) | range(b, lb));
            }
        }
    }
    std::mt19937 random(6893);
    for (int i = 0; i < 1'000'000; ++i) {
        // OR of two words gives longer ranges, so that usable ones occur too.
        const uint32_t w = static_cast<uint32_t>(random());
        check(i % 2 ? w : w | static_cast<uint32_t>(random()) | static_cast<uint32_t>(random()));
    }

    expect(0, false, 0);
    for (int at : {0, 11, 25})
        expect(range(at, 7), false, 7);
    for (int at : {0, 11, 24})
        expect(range(at, 8), true, 8);
    expect(0x55555555u, false, 1);
    expect(0xAAAAAAAAu, false, 1);
    // 7 and 8 steps have equally distant middles; only the longer one is enough.
    expect(range(0, 7) | range(10, 8), true, 8);

    // Measured on the device. Pairs are two starts at the same clock.
    for (uint32_t w :
         {0xffffffffu, 0xfffc3fffu, 0xfffc007fu, 0xfffff0ffu, 0xfffff003u, 0xffffff0fu, 0xffffff00u}) {
        check(w);
        if (!choose(w).usable) fail(w, "measured word");
    }
    const uint32_t pairs[][2] = {{0xfffffc3fu, 0xfffffc7fu}, {0xfffffc00u, 0xfffffc01u}};
    for (const auto &p : pairs) {
        for (int i = 0; i < 2; ++i) {
            check(p[i]);
            if (!choose(p[i]).usable || !works(p[1 - i], choose(p[i]).step))
                fail(p[i], "bad in the other start");
        }
    }
    std::printf("sampling: %lu words, all good\n", checked);
}
