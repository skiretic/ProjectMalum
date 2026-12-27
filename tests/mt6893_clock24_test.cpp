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
    CHECK(p);
    const std::vector<uint64_t> before = words;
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
    for (int i = 1; i + 1 < argc; i += 2)
        apples_page(argv[i], argv[i + 1]);
    std::puts("ok");
}
