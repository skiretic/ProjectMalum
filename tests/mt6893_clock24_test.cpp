// SPDX-License-Identifier: MIT
/* Host tests of the constants that replace 24 MHz in Apple's audio libraries. */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "mt6893_clock24.hpp"

using namespace malum::mt6893_clock24;

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x);                                              \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

static uint64_t bits(double d) {
    uint64_t u;
    std::memcpy(&u, &d, 8);
    return u;
}

static void numbers() {
    CHECK(frequency_bits(kAppleHz) == bits(24e6) && reciprocal_bits(kAppleHz) == bits(1 / 24e6));
    CHECK(frequency_bits(13000000) == bits(13e6) && reciprocal_bits(13000000) == bits(1 / 13e6));
    uint32_t hz = 2;
    for (int i = 0; i < 2000000; ++i) {
        CHECK(frequency_bits(hz) == bits(hz) && reciprocal_bits(hz) == bits(1.0 / hz));
        hz = i < 100000 ? hz + 1 : hz * 1664525u + 1013904223u;
        if (hz < 2) hz = 2;
    }
    for (uint32_t edge : {0x7FFFFFFFu, 0x80000000u, 0x80000001u, 0xFFFFFFFFu})
        CHECK(frequency_bits(edge) == bits(edge) && reciprocal_bits(edge) == bits(1.0 / edge));
}

static void table() {
    for (const page &p : kPages) {
        CHECK(p.file_offset % kPageBytes == 0 && find(p.file_offset) == &p);
        CHECK(p.frequency != kNone || p.reciprocal != kNone);
        for (uint16_t at : {p.frequency, p.reciprocal})
            CHECK(at == kNone || (at % 8 == 0 && at < kPageBytes));
    }
    CHECK(!find(0x4000) && !find(kPages[0].file_offset + 0x4000u) &&
          !find(kPages[0].file_offset + (1ull << 32)));
}

/* What the instructions of sleep_sum() compute, read from their encoding. */
static uint64_t ticks(const uint32_t (&sum)[kSumWords], uint64_t ns) {
    uint64_t x9 = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK((sum[i] & 0xFFE0001F) == ((i ? 0xF2800009 : 0xD2800009) | i << 21));
        x9 |= uint64_t{sum[i] >> 5 & 0xFFFF} << 16 * i;
    }
    CHECK(sum[4] == 0x9BC97D15);
    return static_cast<uint64_t>(static_cast<unsigned __int128>(ns) * x9 >> 64);
}

static void sleeps() {
    for (uint32_t hz : {2u, 13000000u, 24000000u, 26000000u, 54000000u, 62500000u, 999999999u}) {
        uint32_t sum[kSumWords];
        sleep_sum(sum, hz);
        uint64_t ns = 1;
        for (int i = 0; i < 1000000; ++i) {
            const auto exact = static_cast<uint64_t>(static_cast<unsigned __int128>(ns) * hz / 1000000000u);
            const uint64_t got = ticks(sum, ns);
            CHECK(got == exact || got == exact + 1);
            ns = i < 1000 ? ns + 1 : (ns * 6364136223846793005ull + 1442695040888963407ull) >> (1 + i % 40);
        }
        CHECK(ticks(sum, 0) == 0 && ticks(sum, 0x7FFFFFFFFFFFFFFEull) <= 0x7FFFFFFFFFFFFFFEull);
    }
    CHECK(kSwiftSleep.file_offset % kPageBytes == 0 && !find(kSwiftSleep.file_offset));
    CHECK(kSwiftSleep.branch < kSwiftSleep.sum && kSwiftSleep.sum + 4 * kSumWords < kPageBytes);
    std::vector<uint64_t> words(kPageBytes / 8, 7);
    CHECK(correct(words.data(), kSwiftSleep.file_offset, 13000000, [](const void *) { return true; }) ==
          result::foreign);
    CHECK(words == std::vector<uint64_t>(kPageBytes / 8, 7));
}

/* The few instructions of the table, run on numbers. x8 or x9 holds the denominator where a triple uses it. */
static uint32_t movz_number(uint32_t word) {
    CHECK((word & 0xFFE00000) == 0x52800000);
    return word >> 5 & 0xFFFF;
}

static void codes() {
    CHECK(ratio_of(13000000).numerator == 1000 && ratio_of(13000000).denominator == 13);
    CHECK(ratio_of(62500000).numerator == 16 && ratio_of(62500000).denominator == 1);
    for (uint32_t hz : {13000000u, 24000000u, 26000000u, 54000000u, 62500000u}) {
        const ratio r = ratio_of(hz);
        for (uint32_t reg : {2u, 8u, 9u, 23u}) {
            CHECK(movz_number(new_code(0x52800000 | 125 << 5 | reg, code_change::numerator, r)) ==
                  r.numerator);
            CHECK(movz_number(new_code(0x52800000 | 3 << 5 | reg, code_change::denominator, r)) ==
                  r.denominator);
            const uint32_t low = new_code(0x52800000 | 0x3600 << 5 | reg, code_change::hz_low, r);
            const uint32_t high = new_code(0x72A00000 | 0x16E << 5 | reg, code_change::hz_high, r);
            CHECK((low & 31) == reg && (high & 0xFFE0001F) == (0x72A00000 | reg));
            CHECK((movz_number(low) | (high >> 5 & 0xFFFF) << 16) == hz);
        }
        const uint32_t cmp = new_code(0x7112C11F, code_change::least_cmp, r); /* cmp w8, #1200 */
        CHECK((cmp & 0xFFC003FF) == 0x7100011F && (cmp >> 10 & 0xFFF) == hz / 20000);
        CHECK(movz_number(new_code(0x52809609, code_change::least_mov, r)) == hz / 20000);
        CHECK(movz_number(new_code(0x5289F009, code_change::most_low, r)) +
                  ((new_code(0x72A00249, code_change::most_high, r) >> 5 & 0xFFFF) << 16) ==
              hz / 20);
        CHECK(movz_number(new_code(0x5293E018, code_change::tenth_low, r)) +
                  ((new_code(0x72A00498, code_change::tenth_high, r) >> 5 & 0xFFFF) << 16) ==
              hz / 10);
        CHECK(uint64_t{1000000000} * r.denominator == uint64_t{hz} * r.numerator);
    }
    const ratio r = ratio_of(13000000);
    CHECK(new_code(0x8B000400, code_change::triple_x8, r) ==
          0x9B087C00); /* add x0, x0, x0, lsl #1; mul x0, x0, x8 */
    CHECK(new_code(0x8B080500, code_change::triple_x9, r) ==
          0x9B097D00); /* add x0, x8, x8, lsl #1; mul x0, x8, x9 */
    CHECK(!new_code(0x8B090500, code_change::triple_x9, r) &&
          !new_code(0x8B080501, code_change::triple_x9, r));
    CHECK(!new_code(0x7112C51F, code_change::least_cmp, r) &&
          !new_code(0x7112C11F, code_change::least_mov, r));
    CHECK(!new_code(0x7112C11F, code_change::least_cmp, ratio_of(100000000))); /* 5000 does not fit */
    CHECK(!new_code(0x52800000 | 124 << 5, code_change::numerator, r));
    CHECK(!new_code(0xD2800000 | 3 << 5, code_change::denominator, r));

    uint32_t first = 0;
    for (const code_page &p : kCodePages) {
        CHECK(p.file_offset % kPageBytes == 0 && !find(p.file_offset) &&
              p.file_offset != kSwiftSleep.file_offset);
        CHECK(p.first == first && p.count != 0);
        for (uint32_t i = 1; i < p.count; ++i)
            CHECK((kCodeWords[p.first + i] & 0xFFF) > (kCodeWords[p.first + i - 1] & 0xFFF));
        first += p.count;
    }
    CHECK(first == sizeof(kCodeWords) / sizeof(kCodeWords[0]));
    for (uint16_t entry : kCodeWords)
        CHECK(entry >> 12 <= static_cast<int>(code_change::tenth_high));

    /* the right instructions, but not Apple's page */
    const code_page &p = kCodePages[0];
    std::vector<uint64_t> words(kPageBytes / 8, 7);
    const uint32_t apples[] = {0x52800008 | 125 << 5,
                               0x52800002 | 3 << 5,
                               0x52800008 | 0x3600 << 5,
                               0x72A00008 | 0x16E << 5,
                               0x8B000400,
                               0x8B080500,
                               0x52809609,
                               0x7112C11F,
                               0x5289F009,
                               0x72A00249,
                               0x5293E018,
                               0x72A00498};
    for (uint32_t i = 0; i < p.count; ++i)
        reinterpret_cast<uint32_t *>(words.data())[kCodeWords[p.first + i] & 0xFFF] =
            apples[kCodeWords[p.first + i] >> 12];
    const std::vector<uint64_t> before = words;
    CHECK(correct(words.data(), p.file_offset, 13000000, [](const void *) { return true; }) ==
          result::foreign);
    CHECK(correct(words.data(), p.file_offset, 1000003, [](const void *) { return true; }) == result::other);
    CHECK(words == before);
}

/* No page of Apple's is here, so none of these has the right hash. */
static void other_pages() {
    const page &p = kPages[4];
    std::vector<uint64_t> words(kPageBytes / 8, 7);
    const auto yes = [](const void *) { return true; };
    const auto unchanged = [&](uint64_t offset, uint32_t hz, result expected) {
        const std::vector<uint64_t> before = words;
        CHECK(correct(words.data(), offset, hz, yes) == expected && words == before);
    };
    unchanged(p.file_offset, 13000000, result::foreign); /* no constants */
    words[p.frequency / 8] = bits(24e6);
    words[p.reciprocal / 8] = bits(1 / 24e6);
    unchanged(p.file_offset, 13000000, result::foreign); /* wrong hash */
    unchanged(p.file_offset, kAppleHz, result::other);
    unchanged(p.file_offset, 0, result::other);
    unchanged(p.file_offset + kPageBytes, 13000000, result::other);
}

/* argv: file offset, a file with that page as Apple ships it. Only where a shared cache is at hand. */
static void apples_page(const char *offset, const char *path) {
    std::vector<uint64_t> words(kPageBytes / 8);
    std::FILE *f = std::fopen(path, "rb");
    CHECK(f && std::fread(words.data(), 1, kPageBytes, f) == kPageBytes);
    std::fclose(f);
    const uint64_t at = std::strtoull(offset, nullptr, 0);
    const page *p = find(at);
    const std::vector<uint64_t> before = words;
    if (at == kSwiftSleep.file_offset) {
        const auto *old = reinterpret_cast<const uint32_t *>(before.data());
        const auto *now = reinterpret_cast<const uint32_t *>(words.data());
        const uint32_t branch = kSwiftSleep.branch / 4, sum = kSwiftSleep.sum / 4;
        CHECK(old[branch] == (0x54000003 | (sum - branch) << 5));    /* b.cc to the sum */
        CHECK(old[sum] == 0x8B080508 && old[sum + 8] == 0xD346FD15); /* x8 *= 3 ... x21 = the ticks */
        CHECK(correct(words.data(), at, 13000000, [](const void *) { return false; }) == result::foreign &&
              words == before);
        CHECK(correct(words.data(), at, 13000000, [](const void *) { return true; }) == result::changed_code);
        for (uint32_t i = 0; i < kPageBytes / 4; ++i)
            CHECK(now[i] == old[i] || i == branch || (i >= sum && i < sum + kSumWords));
        CHECK(now[branch] == (0x14000000 | (sum - branch)));
        CHECK(correct(words.data(), at, 13000000, [](const void *) { return true; }) == result::foreign);
        return;
    }
    if (!p) {
        CHECK(correct(words.data(), at, 13000000, [](const void *) { return false; }) == result::foreign &&
              words == before);
        CHECK(correct(words.data(), at, kAppleHz, [](const void *) { return true; }) == result::other &&
              words == before);
        CHECK(correct(words.data(), at, 13000000, [](const void *) { return true; }) == result::changed_code);
        const code_page *mine = nullptr;
        for (const code_page &c : kCodePages)
            if (c.file_offset == at && c.hash == page_hash(before.data())) mine = &c;
        CHECK(mine);
        const auto *old = reinterpret_cast<const uint32_t *>(before.data());
        const auto *now = reinterpret_cast<const uint32_t *>(words.data());
        uint32_t changed = 0;
        for (uint32_t i = 0; i < kPageBytes / 4; ++i)
            changed += now[i] != old[i];
        CHECK(changed == mine->count);
        for (uint32_t i = 0; i < mine->count; ++i) {
            const uint16_t entry = kCodeWords[mine->first + i];
            CHECK(now[entry & 0xFFF] ==
                  new_code(old[entry & 0xFFF], static_cast<code_change>(entry >> 12), ratio_of(13000000)));
        }
        CHECK(correct(words.data(), at, 13000000, [](const void *) { return true; }) == result::foreign);
        return;
    }
    CHECK(correct(words.data(), at, 13000000, [](const void *) { return false; }) == result::foreign &&
          words == before);
    CHECK(correct(words.data(), at, 13000000, [](const void *) { return true; }) == result::changed);
    for (size_t i = 0; i < words.size(); ++i) {
        if (i * 8 == p->frequency)
            CHECK(words[i] == bits(13e6));
        else if (i * 8 == p->reciprocal)
            CHECK(words[i] == bits(1 / 13e6));
        else
            CHECK(words[i] == before[i]);
    }
    const std::vector<uint64_t> after = words; /* checked again without being read again */
    CHECK(correct(words.data(), at, 13000000, [](const void *) { return true; }) == result::foreign &&
          words == after);
}

int main(int argc, char **argv) {
    numbers();
    table();
    other_pages();
    codes();
    sleeps();
    for (int i = 1; i + 1 < argc; i += 2)
        apples_page(argv[i], argv[i + 1]);
    std::puts("ok");
}
