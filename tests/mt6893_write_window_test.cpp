// SPDX-License-Identifier: MIT
/* Host unit test of the write protection: the boot-arg, the search for the partition, and the last check on a command. */
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <random>

#include "mt6893_gpt.hpp"
#include "mt6893_write_window.hpp"

using namespace malum::mt6893_msdc;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static constexpr uint64_t kBlocks = 131072u;

static int test_argument() {
    Guid g{};
    uint8_t want[16];
    testgpt::put_guid(want, testgpt::kMacId);
    const std::string id = testgpt::kMacId, write = "malum_sd_write=" + id, read = "malum_sd_read=" + id;
    for (const std::string &yes :
         {write, "-v " + write + " rd=md0", "\t" + write + " ", "malum_sd_write_test=1 " + write,
          std::string("malum_sd_write=0a1b2c3d-4e5f-6071-8293-a4b5c6d7e8f9")})
        CHECK(disk_argument(yes.c_str(), g) == DiskArg::Write && std::memcmp(g.bytes, want, 16u) == 0);
    g = {};
    CHECK(disk_argument(("-v " + read).c_str(), g) == DiskArg::Read && std::memcmp(g.bytes, want, 16u) == 0);
    for (const char *none : {"", " ", "malum_sd_write_test=1", "xmalum_sd_write=1", "malum_sd_writ=1",
                             "-malum_sd_write=1", "malum_sd=1 malum_sd_reader=1"})
        CHECK(disk_argument(none, g) == DiskArg::None);
    CHECK(disk_argument(nullptr, g) == DiskArg::None);
    for (const std::string &bad :
         {std::string("malum_sd_write"), std::string("malum_sd_write="), std::string("malum_sd_write=1"),
          std::string("malum_sd_read=1"), std::string("malum_sd_write=0"), std::string("malum_sd_write=yes"),
          write + "0", write.substr(0, write.size() - 1u), write + " " + write, write + " malum_sd_write",
          "malum_sd_write=1 " + write, write + " malum_sd_write=0", write + " " + read, read + " " + write,
          std::string("malum_sd_write=00000000-0000-0000-0000-000000000000"),
          std::string("malum_sd_write=0A1B2C3D-4E5F-6071-8293-A4B5C6D7E8G9"),
          std::string("malum_sd_write=0A1B2C3D04E5F-6071-8293-A4B5C6D7E8F9"),
          std::string("malum_sd_write={A1B2C3D-4E5F-6071-8293-A4B5C6D7E8F}")})
        CHECK(disk_argument(bad.c_str(), g) == DiskArg::Invalid);
    return 0;
}

static const char *find(testgpt::Card &c, WriteWindow &w, const std::string &id = testgpt::kMacId) {
    Guid g{};
    testgpt::put_guid(g.bytes, id);
    return find_write_window(c.primary.data(), c.backup.data(), c.blocks, g, w);
}

static int test_find() {
    WriteWindow w;
    auto good = testgpt::make(kBlocks, testgpt::shared());
    CHECK(!find(good, w) && w.open && w.first == 24576u && w.last == 98303u && w.partition == 3u);
    CHECK(std::string(w.name) == "macOS" && !is_scratch(w));
    auto scratch = testgpt::make(kBlocks, testgpt::shared("MALUM-SCRATCH"));
    CHECK(!find(scratch, w) && is_scratch(w));
    auto longer = testgpt::make(kBlocks, testgpt::shared("MALUM-SCRATCH2"));
    CHECK(!find(longer, w) && !is_scratch(w));

    const auto refused = [&](const char *why, const std::function<void(testgpt::Card &)> &change,
                             bool seal = true, const std::string &id = testgpt::kMacId) {
        auto c = testgpt::make(kBlocks, testgpt::shared());
        change(c);
        if (seal) c.seal();
        const char *got = find(c, w, id);
        if (got && std::strstr(got, why) && !w.open && !w.allows(24576u, 1u)) return true;
        std::fprintf(stderr, "wanted '%s', got '%s'\n", why, got ? got : "a window");
        return false;
    };
    using C = testgpt::Card;
    const auto both = [](uint32_t entry, uint32_t at, uint64_t v) {
        return [=](C &c) {
            for (bool s : {false, true})
                testgpt::put<uint64_t>(c.entry(s, entry) + at, v);
        };
    };
    const auto nothing = [](C &) {};
    /* Debian's and the boot partition cannot be chosen, even by name. */
    CHECK(refused("not of our own type", nothing, true, testgpt::kDebianId));
    CHECK(refused("not of our own type", nothing, true, testgpt::kBootId));
    CHECK(refused("not of our own type", [](C &c) { /* nor an APFS partition that somebody else made */
                                                    for (bool x : {false, true})
                                                        testgpt::put_guid(c.entry(x, 2u), testgpt::kApfs);
    }));
    CHECK(refused("no partition has this GUID", nothing, true, "0A1B2C3D-4E5F-6071-8293-A4B5C6D7E8F8"));
    CHECK(refused("protective MBR", [](C &c) { c.primary[510] = 0u; }));
    CHECK(refused("protective MBR", [](C &c) { c.primary[446 + 4] = 0x83u; }));
    CHECK(refused("protective MBR", [](C &c) { c.primary[446 + 16 + 4] = 0x0Cu; })); /* hybrid */
    for (bool second : {false, true}) {
        const char *which = second ? "backup GPT header" : "primary GPT header";
        CHECK(refused(which, [=](C &c) { c.header(second)[0] = 'X'; }));
        CHECK(refused(which, [=](C &c) { c.header(second)[60] ^= 1u; }, false)); /* CRC */
        CHECK(refused(which, [=](C &c) { testgpt::put<uint64_t>(c.header(second) + 24, 7u); }));
        CHECK(refused(which, [=](C &c) { testgpt::put<uint64_t>(c.header(second) + 32, 7u); }));
        CHECK(refused(which, [=](C &c) { testgpt::put<uint64_t>(c.header(second) + 40, 33u); }));
        CHECK(refused(which, [=](C &c) { testgpt::put<uint64_t>(c.header(second) + 48, kBlocks - 33u); }));
        CHECK(refused(which, [=](C &c) { testgpt::put<uint64_t>(c.header(second) + 72, 3u); }));
        CHECK(refused(which, [=](C &c) { testgpt::put<uint32_t>(c.header(second) + 80, 256u); }));
        CHECK(refused(which, [=](C &c) { testgpt::put<uint32_t>(c.header(second) + 84, 256u); }));
        CHECK(refused(which, [=](C &c) { testgpt::put<uint32_t>(c.header(second) + 12, 91u); }));
        CHECK(refused(which, [=](C &c) { testgpt::put<uint32_t>(c.header(second) + 12, 513u); }));
        CHECK(refused("wrong CRC", [=](C &c) { c.entry(second, 1u)[33] ^= 1u; }, false));
        CHECK(refused("differ", [=](C &c) { c.entry(second, 0u)[56] ^= 1u; }));
        CHECK(refused("differ", [=](C &c) { c.header(second)[56] ^= 1u; }));
    }
    CHECK(refused("same GUID", [](C &c) {
        for (bool s : {false, true})
            testgpt::put_guid(c.entry(s, 1u) + 16, testgpt::kMacId);
    }));
    CHECK(refused("no GUID", [](C &c) {
        for (bool s : {false, true})
            std::memset(c.entry(s, 0u) + 16, 0, 16u);
    }));
    CHECK(refused("not empty", [](C &c) {
        for (bool s : {false, true})
            testgpt::put_guid(c.entry(s, 9u) + 16, testgpt::kMacId);
    }));
    CHECK(refused("overlap", both(2u, 32u, 24575u - 7u)));        /* starts in Debian's last blocks */
    CHECK(refused("overlap", both(1u, 40u, 24576u)));             /* Debian's end inside macOS's */
    CHECK(refused("overlap", both(2u, 32u, 8192u)));              /* around all others */
    CHECK(refused("out of range", both(2u, 40u, kBlocks - 33u))); /* into the backup table */
    CHECK(refused("out of range", both(0u, 32u, 33u)));
    CHECK(refused("out of range", both(2u, 40u, 24575u))); /* ends before it starts */
    CHECK(refused("out of range", both(2u, 40u, ~0ULL)));
    CHECK(refused("4 MiB", both(2u, 32u, 24576u + 8u)));
    CHECK(refused("4 KiB", both(2u, 40u, 98302u)));
    auto small = testgpt::make(kBlocks, testgpt::shared());
    small.blocks = kBlocks + 1u; /* the table is for a smaller card, as after a copy to a larger one */
    CHECK(find(small, w) && !w.open);
    small.blocks = 100u;
    CHECK(find(small, w) && !w.open);
    return 0;
}

static int test_nested() {
    WriteWindow w;
    w.first = 24576u;
    w.last = 98303u; /* room for 9216 blocks */
    Disk d;
    for (const uint64_t blocks : {64u, 8192u, 9215u, 9216u}) {
        auto n = testgpt::nested(blocks);
        CHECK(!find_nested_disk(n.data(), w, d));
        CHECK(d.offset == 24576u && d.blocks == blocks && d.block_bytes() == 4096u);
        n[4096u + 50u] ^= 1u;
        CHECK(find_nested_disk(n.data(), w, d) && d.blocks == 0u);
    }
    for (const uint64_t blocks : {uint64_t{0u}, uint64_t{1u}, uint64_t{63u}, uint64_t{9217u},
                                  uint64_t{12582912u}, 1ULL << 61, (1ULL << 61) + 8192u, ~0ULL}) {
        auto n = testgpt::nested(blocks);
        CHECK(find_nested_disk(n.data(), w, d) && d.blocks == 0u);
    }
    const std::vector<uint8_t> empty(16u * 512u);
    CHECK(std::strstr(find_nested_disk(empty.data(), w, d), "no nested disk"));
    const auto small = testgpt::make(65536u, {}); /* an image with 512-byte blocks */
    CHECK(std::strstr(find_nested_disk(small.primary.data(), w, d), "512-byte blocks"));
    w.last = w.first + 9216u * 8u - 2u; /* one sector too short for the last block */
    auto n = testgpt::nested(9216u);
    CHECK(std::strstr(find_nested_disk(n.data(), w, d), "larger than its partition"));
    return 0;
}

/* The conversion against the same sum in 128 bits, with requests on and over every edge. */
static int test_conversion() {
    std::mt19937_64 rng(3u);
    uint32_t accepted = 0u;
    for (int n = 0; n < 400000; ++n) {
        Disk d;
        d.block_sectors = (rng() & 3u) ? 8u : 1u;
        d.offset = d.block_sectors == 1u ? 0u : 8192u * (1u + rng() % 9000u);
        d.blocks = 64u + rng() % ((rng() & 1u) ? 1000u : 12582912u);
        uint64_t block = 0u, count = 1u + rng() % 200u;
        switch (rng() % 5u) {
        case 0u:
            block = rng() % d.blocks;
            break;
        case 1u:
            block = d.blocks - 1u - rng() % 64u;
            break; /* the last blocks, and past them */
        case 2u:
            block = d.blocks - count + rng() % 3u;
            break;
        case 3u:
            block = (1ULL << 61) * (1u + rng() % 7u) + rng() % d.blocks;
            break; /* x 8 wraps to a small number */
        default:
            block = rng();
            break;
        }
        if (rng() % 16u == 0u) count = (rng() & 1u) ? 0u : (1ULL << (52u + rng() % 12u)) + rng() % 4u;
        const uint64_t bytes_per_block = d.block_sectors * 512u;
        uint64_t bytes = count * bytes_per_block; /* may wrap, as a hostile length would */
        const uint32_t odd = static_cast<uint32_t>(rng() % 8u);
        if (odd == 1u) bytes += 512u;
        if (odd == 2u) bytes -= 1u + rng() % 4095u;
        const bool whole = static_cast<unsigned __int128>(count) * bytes_per_block == bytes;
        const bool inside = count != 0u && static_cast<unsigned __int128>(block) + count <= d.blocks;
        uint64_t sector = ~0ULL, sectors = ~0ULL;
        const bool ok = d.to_card(block, count, bytes, sector, sectors);
        CHECK(ok == (inside && whole));
        if (!ok) {
            CHECK(sector == ~0ULL && sectors == ~0ULL);
            continue;
        }
        ++accepted;
        CHECK(sector == static_cast<unsigned __int128>(block) * d.block_sectors + d.offset);
        CHECK(sectors == count * d.block_sectors);
        CHECK(static_cast<unsigned __int128>(sector) + sectors <=
              static_cast<unsigned __int128>(d.offset) +
                  static_cast<unsigned __int128>(d.blocks) * d.block_sectors);
    }
    CHECK(accepted > 50000u && accepted < 350000u);
    return 0;
}

/* Any single wrong bit means no window, or the same one if nothing depends on that bit. */
static int test_flipped_bits() {
    std::mt19937 rng(1u);
    uint32_t same = 0u;
    for (int n = 0; n < 6000; ++n) {
        auto c = testgpt::make(kBlocks, testgpt::shared());
        auto &half = (rng() & 1u) ? c.primary : c.backup;
        const size_t near = (&half == &c.primary) ? 446u + rng() % 1000u : 32u * 512u + rng() % 512u;
        half[(rng() & 3u) ? near : rng() % half.size()] ^= static_cast<uint8_t>(1u << (rng() % 8u));
        WriteWindow w;
        if (find(c, w)) {
            CHECK(!w.open);
        } else {
            CHECK(w.first == 24576u && w.last == 98303u);
            ++same;
        }
    }
    CHECK(same > 0u && same < 4000u);
    return 0;
}

static uint32_t command_word(uint32_t blocks) {
    return encode_data_cmd(blocks > 1u ? 25u : 24u, true, 512u, blocks);
}

static int test_edges() {
    WriteWindow w;
    CHECK(!w.allows(0u, 1u) && !w.allows(0u, 0u));
    w.first = 1000u;
    w.last = 1999u;
    CHECK(!w.allows(1000u, 1u)); /* still closed */
    w.open = true;
    CHECK(w.allows(1000u, 1u) && w.allows(1999u, 1u) && w.allows(1000u, 1000u) && w.allows(1872u, 128u));
    CHECK(!w.allows(999u, 1u) && !w.allows(999u, 2u) && !w.allows(2000u, 1u) && !w.allows(1999u, 2u));
    CHECK(!w.allows(1000u, 1001u) && !w.allows(1000u, 0u) && !w.allows(1500u, ~0ULL) && !w.allows(~0ULL, 2u));
    CHECK(!w.allows(1500u, ~0ULL - 1000u) && !w.allows(0u, ~0ULL) && !w.allows((1ULL << 32) + 1000u, 1u));

    CHECK(command_allowed(command_word(1u), 1000u, 1u, false, true, w));
    CHECK(command_allowed(command_word(128u), 1872u, 128u, false, true, w));
    CHECK(!command_allowed(command_word(128u), 1873u, 128u, false, true, w));
    CHECK(!command_allowed(command_word(1u), 999u, 1u, false, true, w));
    CHECK(!command_allowed(command_word(1u), 1000u, 2u, false, true, w)); /* a single write of 2 blocks */
    CHECK(!command_allowed(command_word(2u), 1000u, 1u, false, true, w)); /* and the reverse */
    CHECK(!command_allowed(command_word(2u), 1000u, 1025u, false, true, w));
    CHECK(!command_allowed(command_word(1u), 1000u, 1u, true, true, w));   /* after CMD55: secure write */
    CHECK(!command_allowed(command_word(1u), 1000u, 1u, false, false, w)); /* a card that counts in bytes */
    return 0;
}

/* Exactly these command words, written out by hand, and no other bit in any of them. */
static int test_command_words() {
    WriteWindow w;
    w.first = 1000u;
    w.last = 1999u;
    w.open = true;
    struct Good {
        uint32_t raw, arg, blocks;
        bool app;
    };
    const Good good[] = {
        {0x000u, 0u, 7u, false},          {0x102u, 0u, 7u, false},      {0x083u, 0u, 7u, false},
        {0x387u, 0xAAAA0000u, 7u, false}, {0x088u, 0x1AAu, 7u, false},  {0x109u, 0xAAAA0000u, 7u, false},
        {0x408Cu, 0u, 7u, false},         {0x438Cu, 0u, 7u, false},     {0x08Du, 0xAAAA0000u, 7u, false},
        {0x090u, 512u, 7u, false},        {0x097u, 8u, 7u, false},      {0x0B7u, 0xAAAA0000u, 7u, false},
        {0x086u, 2u, 7u, true},           {0x086u, 0u, 7u, true},       {0x4000008Bu, 0u, 7u, false},
        {0x1A9u, 0x40FF8000u, 7u, true},  {0x000808B3u, 0u, 1u, true},  {0x00400886u, 0x80FFFFF1u, 1u, false},
        {0x02000891u, 5u, 1u, false},     {0x02001092u, 5u, 8u, false}, {0x02002898u, 1000u, 1u, false},
        {0x02003099u, 1000u, 8u, false}};
    for (const Good &g : good) {
        CHECK(command_allowed(g.raw, g.arg, g.blocks, g.app, true, w));
        CHECK(!command_allowed(g.raw, g.arg, g.blocks, !g.app, true, w));
        for (uint32_t bit = 0u; bit < 32u; ++bit) {
            const uint32_t raw = g.raw ^ (1u << bit);
            bool other = false; /* one flipped bit away from another good one */
            for (const Good &o : good)
                other = other || (o.raw == raw && o.app == g.app);
            CHECK(other || !command_allowed(raw, g.arg, g.blocks, g.app, true, w));
        }
    }
    /* SDR104 has a check of its own, for its two CMD6 and nothing else. */
    CHECK(chooses_sdr104(0x00400886u, 0x80FFFFF3u, 1u, false) &&
          chooses_sdr104(0x00400886u, 0x00FFFFF3u, 1u, false));
    CHECK(!chooses_sdr104(0x00400886u, 0x80FFFFF3u, 2u, false) &&
          !chooses_sdr104(0x00400886u, 0x80FFFFF3u, 1u, true) &&
          !chooses_sdr104(0x00400886u, 0x80FFFFF2u, 1u, false) &&
          !chooses_sdr104(0x00400886u, 0x80FFFF33u, 1u, false) &&
          !chooses_sdr104(encode_data_cmd(24u, true, 512u, 1u), 0x80FFFFF3u, 1u, false));
    for (const uint32_t arg : {0x80FFFFF2u, 0x80FFFFF3u, 0x80FFFFF5u, 0x80FFFFEFu, 0x80FFFF1Fu, 0x80FFF1FFu,
                               0x80FFFFF0u, 0x00FFFFF1u, 0u})
        CHECK(!command_allowed(0x00400886u, arg, 1u, false, true, w));
    CHECK(!command_allowed(0x4000008Bu, 1u, 1u, false, true, w) &&
          !command_allowed(0x8Bu, 0u, 1u, false, true, w));
    CHECK(!command_allowed(0x086u, 1u, 1u, true, true, w) &&
          !command_allowed(0x090u, 1024u, 1u, false, true, w));
    for (const uint32_t arg :
         {0u, 1u, 1025u, 0x80000008u}) /* a count that no write of ours has, reliable write */
        CHECK(!command_allowed(0x097u, arg, 1u, false, true, w));
    CHECK(!command_allowed(0x097u, 8u, 1u, true, true, w)); /* ACMD23, erase in advance */
    for (uint32_t index = 0u; index < 64u;
         ++index) { /* no erase, lock, password or CSD commands in any shape */
        bool used = false;
        for (uint32_t ok :
             {0u, 2u, 3u, 6u, 7u, 8u, 9u, 11u, 12u, 13u, 16u, 17u, 18u, 23u, 24u, 25u, 41u, 51u, 55u})
            used = used || ok == index;
        for (uint32_t high = 0u; !used && high < 1024u; ++high)
            for (const bool app : {false, true})
                CHECK(!command_allowed(index | (high << 6), 1000u, 1u, app, true, w) &&
                      !command_allowed(index | (high << 6) | (512u << 16), 1000u, 8u, app, true, w));
    }
    return 0;
}

static int test_run_numbers() {
    CHECK(test_run_argument("rd=md0 malum_sd_write_test=1") == 1u);
    CHECK(test_run_argument("malum_sd_write_test=999999999 -v malum_sd_write=1") == 999999999u);
    for (const char *none :
         {"", "malum_sd_write_test", "malum_sd_write_test=", "malum_sd_write_test=0",
          "malum_sd_write_test=no", "malum_sd_write_test=1000000000", "malum_sd_write_test=0x1",
          "malum_sd_write_test=1k", "malum_sd_write_test=-1", "malum_sd_write_test=1 malum_sd_write_test=1",
          "malum_sd_write_test=1 malum_sd_write_test", "xmalum_sd_write_test=1", "malum_sd_write_tests=1"})
        CHECK(test_run_argument(none) == 0u);
    CHECK(test_run_argument(nullptr) == 0u);
    for (uint32_t i = 0u; i < 64u; ++i) {
        const bool fixed = i % 8u < 3u;
        CHECK(fixed ||
              (test_word(5u, 1u, i) != test_word(5u, 2u, i) && test_word(5u, 1u, i) != test_word(6u, 1u, i)));
    }
    CHECK(test_word(5u, 9u, 8u) == kTestMark && test_word(5u, 9u, 9u) == 5u && test_word(5u, 9u, 10u) == 9u);
    return 0;
}

/* Against a slow but obvious answer. */
static int test_random_ranges() {
    std::mt19937_64 rng(2u);
    for (int n = 0; n < 300000; ++n) {
        WriteWindow w;
        w.open = true;
        w.first = rng() % 300u;
        w.last = w.first + rng() % 300u;
        const uint32_t blocks = static_cast<uint32_t>(rng() % 131u);
        const uint32_t lba =
            (rng() & 7u) ? static_cast<uint32_t>(rng() % 700u) : static_cast<uint32_t>(rng());
        bool inside = blocks >= 1u; /* and far below the largest command */
        for (uint64_t b = lba; b < static_cast<uint64_t>(lba) + blocks; ++b)
            inside = inside && b >= w.first && b <= w.last;
        CHECK(command_allowed(command_word(blocks ? blocks : 1u), lba, blocks, false, true, w) == inside);
        CHECK(!w.allows(rng() | (1ULL << 40), rng()));
        CHECK(!w.allows(lba, rng() | (1ULL << 40)));
    }
    return 0;
}

int main() {
    if (test_argument() || test_find() || test_nested() || test_conversion() || test_flipped_bits() ||
        test_edges() || test_command_words() || test_run_numbers() || test_random_ranges())
        return 1;
    std::puts("mt6893 write window: ok");
    return 0;
}
