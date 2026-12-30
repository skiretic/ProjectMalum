// SPDX-License-Identifier: MIT
/* Host tests of the check for half-read method cache entries. Arguments: message-send pages of a shared cache. */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "mt6893_objc_cache.hpp"

using namespace malum::mt6893_objc_cache;

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x);                                              \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

using page = std::vector<uint32_t>;
constexpr uint32_t kLoad = 0xA8FF25B1, kBrab = 0xD71F0E2A, kAutib = 0xDAC11551, kPacibsp = 0xD503237F;

static uint32_t to(uint32_t base, uint32_t from, uint32_t target) {
    return base | ((target - from) & 0x7FFFF) << 5;
}

static void lookup(page &p, uint32_t at, uint32_t use, uint32_t miss) {
    const uint32_t code[] = {kLoad,      0xEB01013F, to(0x54000001, at + 2, at + 6), 0xCA01014A,
                             0xCA10014A, use,        to(0xB4000009, at + 6, miss)};
    for (uint32_t word : code)
        p[at++] = word;
}

static page library() {
    page p(kPageWords, 0xD503201F);
    p[0] = 0xFEEDFACF;
    p[1] = 0x0100000C;
    lookup(p, 0x20E, kBrab, 0x2D0);
    lookup(p, 0x246, kAutib, 0x2F8);
    lookup(p, 0x294, kBrab, 0x2D0);
    lookup(p, 0x2B4, kAutib, 0x2F8);
    p[0x2D0] = p[0x2F8] = kPacibsp;
    return p;
}

enum class end { calls, returns, misses };

/* From behind the load on, with what the load gave. */
static end run(const page &p, uint32_t pc, uint64_t function, uint64_t found, uint64_t wanted) {
    bool equal = false;
    for (int steps = 0; steps < 20; ++steps) {
        const uint32_t w = p[pc];
        if (w == 0xEB01013F) {
            equal = found == wanted;
        } else if ((w & 0xFF00001F) == 0x54000001) {
            if (!equal) {
                pc = branch_target(pc, w);
                continue;
            }
        } else if ((w & 0xFF00001F) == 0xB4000009 || (w & 0xFF00001F) == 0xB4000011) {
            if (((w & 31) == 9 ? found : function) == 0) {
                pc = branch_target(pc, w);
                continue;
            }
        } else if (w == kBrab) {
            return end::calls;
        } else if (w == kAutib) {
            return end::returns;
        } else if (w == kPacibsp) {
            return end::misses;
        } else {
            CHECK(w == 0xCA01014A || w == 0xCA10014A); /* only x10, which the slow path does not use */
        }
        ++pc;
    }
    CHECK(!"no end");
    return end::misses;
}

static const auto yes = [](const void *) { return true; };

static void corrected(const page &before) {
    page after = before;
    CHECK(correct(after.data(), yes) == result::changed);
    uint32_t sites = 0, changed = 0;
    for (uint32_t i = 0; i < kPageWords; ++i) {
        changed += before[i] != after[i];
        site s;
        if (!find_site(before.data(), i, s)) continue;
        ++sites;
        const end hit = before[i + 5] == kBrab ? end::calls : end::returns;
        for (const page *p : {&before, static_cast<const page *>(&after)}) {
            CHECK(run(*p, i + 1, 0x1000, 5, 5) == hit);
            CHECK(run(*p, i + 1, 0, 0, 5) == end::misses);
            CHECK(run(*p, i + 1, 0x1000, 0, 5) == end::misses);
        }
        CHECK(run(before, i + 1, 0, 5, 5) == hit); /* the crash */
        CHECK(run(after, i + 1, 0, 5, 5) == end::misses);
    }
    CHECK(sites == kSites && changed == kSites);
    const page once = after;
    CHECK(correct(after.data(), yes) == result::unknown && after == once);
}

static void left_alone(page p, result what, bool writable = true) {
    const page before = p;
    CHECK(correct(p.data(), [=](const void *) { return writable; }) == what && p == before);
}

int main(int argc, char **argv) {
    corrected(library());
    left_alone(library(), result::unknown, false);
    left_alone(page(kPageWords, 0), result::other);
    page p = library();
    p[0] = 0;
    left_alone(p, result::other);
    /* One changed instruction anywhere in a lookup, or a slow path that is not one: nothing is touched. */
    for (uint32_t i = 0x20F; i < 0x215; ++i) {
        p = library();
        p[i] ^= i == 0x210 ? 1 : 0x20; /* b.eq; the others: another register */
        left_alone(p, result::unknown);
    }
    p = library();
    p[0x2D0] = 0;
    left_alone(p, result::unknown);
    p = library();
    lookup(p, 0x400, kBrab, 0x2D0); /* a fifth */
    left_alone(p, result::unknown);
    p = library();
    p[0x210] = to(0x54000001, 0x210, 0x7FFFF); /* out of the page */
    left_alone(p, result::unknown);
    p = library();
    p[kPageWords - 1] = kLoad; /* the load alone at the end: nothing is read behind the page */
    corrected(p);

    CHECK(needed(0x100001, 0, 0));           /* Cortex-A55 and A78 */
    CHECK(!needed(0x100001, 0, 1ull << 32)); /* FEAT_LSE2 */
    for (uint64_t field : {0x10ull, 0x100ull, 0x1000000ull, 0x10000000ull})
        CHECK(!needed(field, 0, 0));
    CHECK(!needed(0, 0x1000, 0) && !needed(0, 0x100, 0));

    for (int i = 1; i < argc; ++i) {
        std::FILE *f = std::fopen(argv[i], "rb");
        CHECK(f && std::fread(p.data(), 4, kPageWords, f) == kPageWords);
        std::fclose(f);
        corrected(p);
    }
    if (argc > 1) std::printf("%d pages of a shared cache corrected\n", argc - 1);
    return 0;
}
