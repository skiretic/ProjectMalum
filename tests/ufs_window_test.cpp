// SPDX-License-Identifier: MIT
/* Which partition of a UFS unit may be written: only the named one, and none if anything about the tables is odd. */
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>

#include "ufs_gpt.hpp"
#include "ufs_window.hpp"

using namespace malum::ufs;
using malum::mt6893_msdc::DiskArg;
static int g_failures = 0;
#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

constexpr uint64_t kBlocks = 65536;

static Guid guid(const std::string &s) {
    Guid g{};
    CHECK(malum::mt6893_msdc::parse_guid(s.c_str(), static_cast<uint32_t>(s.size()), g));
    return g;
}
static const char *find(testgpt::Unit &u, WriteWindow &w, const std::string &id = testgpt::kMacId) {
    return find_window(u.primary.data(), u.backup.data(), u.blocks, guid(id), w);
}

static void refused(const char *what, const std::function<void(testgpt::Unit &)> &change, bool seal = true) {
    auto u = testgpt::make_unit(kBlocks, testgpt::ufs_parts());
    change(u);
    if (seal) u.seal();
    WriteWindow w;
    const char *why = find(u, w);
    if (!why || w.open) std::fprintf(stderr, "accepted: %s\n", what);
    CHECK(why && !w.open && !w.allows(4096, 1));
}
template <class T> static std::function<void(testgpt::Unit &)> entry(uint32_t i, uint32_t off, T v) {
    return [=](testgpt::Unit &u) {
        for (bool b : {false, true})
            testgpt::put<T>(u.entry(b, i) + off, v);
    };
}
template <class T> static std::function<void(testgpt::Unit &)> header(uint32_t off, T v) {
    return [=](testgpt::Unit &u) {
        for (bool b : {false, true})
            testgpt::put<T>(u.header(b) + off, v);
    };
}

int main(int argc, char **argv) {
    {
        auto u = testgpt::make_unit(kBlocks, testgpt::ufs_parts());
        WriteWindow w;
        CHECK(!find(u, w) && w.open && w.first == 4096 && w.last == 36863 && w.partition == 3 &&
              std::string(w.name) == "macOS");
        CHECK(w.allows(4096, 1) && w.allows(36863, 1) && !w.allows(4095, 1) && !w.allows(36863, 2));
        for (const auto &id :
             {testgpt::kBootId, testgpt::kDebianId, std::string("11111111-2222-3333-4444-555555555503")})
            CHECK(find(u, w, id) && !w.open); /* not of our type */
        CHECK(find(u, w, "0A1B2C3D-4E5F-6071-8293-A4B5C6D7E8FA") && !w.open);
        /* One changed bit anywhere in the tables: the same window, or none. */
        uint32_t same = 0;
        for (auto *part : {&u.primary, &u.backup})
            for (size_t at = 0; at < part->size(); ++at) {
                if ((*part)[at] == 0 && at % 61) continue; /* the empty rest: samples */
                (*part)[at] ^= static_cast<uint8_t>(1u << (at % 8));
                WriteWindow x;
                if (!find(u, x)) {
                    ++same;
                    CHECK(x.first == 4096 && x.last == 36863);
                } else {
                    CHECK(!x.open);
                }
                (*part)[at] ^= static_cast<uint8_t>(1u << (at % 8));
            }
        CHECK(same > 0);
    }
    refused("not aligned", entry<uint64_t>(2, 32, 4097));
    refused("ends behind the usable blocks", entry<uint64_t>(3, 40, kBlocks - 8));
    refused("reaches into the primary table", entry<uint64_t>(0, 32, 5));
    refused("overlap", entry<uint64_t>(2, 40, 36864));
    refused("upside down", entry<uint64_t>(2, 40, 4095));
    refused("window below the usable blocks", header<uint64_t>(40, 8192));
    refused("usable blocks over the backup table", header<uint64_t>(48, kBlocks - 8));
    refused("256 entries", header<uint32_t>(80, 256));
    refused("entries of 256 bytes", header<uint32_t>(84, 256));
    refused("two of the same GUID", [](testgpt::Unit &u) {
        for (bool b : {false, true})
            std::memcpy(u.entry(b, 1) + 16, u.entry(b, 2) + 16, 16);
    });
    refused("no GUID", [](testgpt::Unit &u) {
        for (bool b : {false, true})
            std::memset(u.entry(b, 1) + 16, 0, 16);
    });
    refused("the tables differ", [](testgpt::Unit &u) { u.entry(true, 1)[60] ^= 1; });
    refused("wrong CRC", [](testgpt::Unit &u) { u.entry(false, 9)[60] ^= 1; }, false);
    refused("no backup", [](testgpt::Unit &u) { std::memset(u.header(true), 0, 512); }, false);
    refused("backup table elsewhere",
            [](testgpt::Unit &u) { testgpt::put<uint64_t>(u.header(true) + 72, 2); });
    refused("backup table over its header",
            [](testgpt::Unit &u) { testgpt::put<uint64_t>(u.header(true) + 72, kBlocks - 4); });
    refused("a second MBR partition", [](testgpt::Unit &u) { u.primary[446 + 16 + 4] = 0x0C; });
    {
        auto u = testgpt::make_unit(kBlocks, testgpt::ufs_parts());
        WriteWindow w;
        CHECK(find_window(u.primary.data(), u.backup.data(), kBlocks + 1, guid(testgpt::kMacId),
                          w)); /* another size */
    }

    WriteWindow w;
    w.first = 4096;
    w.last = 36863;
    Disk d;
    auto n = testgpt::nested(32768);
    CHECK(!find_nested_disk(n.data(), w, d) && d.offset == 4096 && d.blocks == 32768 && d.nested);
    uint64_t lba = 0;
    CHECK(d.to_unit(32767, 1, 4096, lba) && lba == 36863);
    CHECK(!d.to_unit(32768, 1, 4096, lba) && !d.to_unit(32767, 2, 8192, lba) && !d.to_unit(0, 1, 512, lba) &&
          !d.to_unit(0, 0, 0, lba) && !d.to_unit(~0ULL, 2, 8192, lba) && !d.to_unit(1, ~0ULL, 4096, lba));
    n = testgpt::nested(32769);
    CHECK(find_nested_disk(n.data(), w, d) && d.blocks == 0);
    n = testgpt::nested(63);
    CHECK(find_nested_disk(n.data(), w, d));
    n = testgpt::nested(100);
    n[4096 + 50] ^= 1;
    CHECK(find_nested_disk(n.data(), w, d));
    n.assign(8192, 0);
    CHECK(find_nested_disk(n.data(), w, d));

    Guid g{};
    const auto arg = [&](const std::string &s) {
        return malum::mt6893_msdc::disk_argument(s.c_str(), g, "malum_ufs_write", "malum_ufs_read");
    };
    const std::string id = testgpt::kMacId;
    CHECK(arg("rd=md0 malum_sd_write=" + id) == DiskArg::None);
    CHECK(arg("malum_ufs_write_test=3") == DiskArg::None);
    CHECK(arg("-v malum_ufs_read=" + id) == DiskArg::Read &&
          arg("malum_ufs_write=" + id + " -v") == DiskArg::Write);
    for (const std::string &s :
         {std::string("malum_ufs_write"), std::string("malum_ufs_write="), "malum_ufs_write=" + id + "0",
          "malum_ufs_read=" + id + " malum_ufs_write=" + id, std::string("malum_ufs_read=1")})
        CHECK(arg(s) == DiskArg::Invalid);

    /* ufs_window_test PRIMARY BACKUP BLOCKS GUID [retype]: a dump of a real unit, its first 6 or more and last 64 or fewer
     * blocks. "retype" gives the partition our own type first, in memory only. */
    if (argc >= 5) {
        const auto load = [](const char *p) {
            std::ifstream f(p, std::ios::binary);
            return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
        };
        testgpt::Unit u{std::strtoull(argv[3], nullptr, 0)};
        const auto a = load(argv[1]), b = load(argv[2]);
        std::memcpy(u.primary.data(), a.data(), u.primary.size());
        std::memcpy(&u.backup[u.backup.size() - b.size()], b.data(), b.size());
        if (argc >= 6) {
            for (bool second : {false, true})
                for (uint32_t i = 0; i < 128; ++i)
                    if (!std::memcmp(u.entry(second, i) + 16, guid(argv[4]).bytes, 16))
                        testgpt::put_guid(u.entry(second, i), testgpt::kOuter);
            u.seal();
        }
        WriteWindow x;
        const char *why = find(u, x, argv[4]);
        std::printf("%s: %llu to %llu '%s'\n", why ? why : "window", static_cast<unsigned long long>(x.first),
                    static_cast<unsigned long long>(x.last), x.name);
    }
    if (!g_failures) std::puts("ufs_window_test: ok");
    return g_failures != 0;
}
