// SPDX-License-Identifier: MIT
/* The build that may write on the device: only to userdata, with the numbers written down here once more. The window from the
 * unit's table and the fixed limits before the doorbell are tested each with the other one out of the way. */
#define MALUM_UFS_USERDATA
#include <cstdio>
#include <functional>

#include "ufs_gpt.hpp"
#include "ufs_window.hpp"

using namespace malum::ufs;
static int g_failures = 0;
#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

constexpr uint64_t kUnit = 31240192, kSuperLast = 1927167, kFirst = 1927168, kWriteLast = 31230975,
                   kUserdataLast = 31231991, kMrdump = 31231992;

/* What refuse() says to a WRITE(10) or READ(10) that is right in every other way. */
static const char *ask(const Policy &p, uint8_t lun, uint64_t lba, uint32_t count, bool write = true) {
    const Upiu u = read_write_upiu(3u, lun, write, false, static_cast<uint32_t>(lba), count);
    const TransferEntry e =
        transfer_entry(0x1C0001000ULL, write ? Direction::ToDevice : Direction::ToHost, 1u);
    return refuse(e, u, 3u, 0x1C0001000ULL, 1u, count * kBlockBytes, p);
}

static void edges(const Policy &p) {
    for (uint32_t n : {1u, 2u, 255u, 256u}) {
        CHECK(!ask(p, 2, kFirst, n) && !ask(p, 2, kWriteLast + 1 - n, n) && !ask(p, 2, 15000000, n));
        CHECK(ask(p, 2, kFirst - n, n) && ask(p, 2, kWriteLast + 1, n) && ask(p, 2, kMrdump, n) &&
              ask(p, 2, 0, n) && ask(p, 2, kUnit - n, n));
        if (n > 1u) CHECK(ask(p, 2, kFirst - 1, n) && ask(p, 2, kWriteLast + 2 - n, n));
    }
    for (uint64_t lba : {uint64_t{0}, uint64_t{1}, uint64_t{8}, kSuperLast, kWriteLast + 1, kUserdataLast,
                         kMrdump, kUnit - 1, kUnit, uint64_t{0xFFFFFFFF}})
        CHECK(ask(p, 2, lba, 1));
    CHECK(!ask(p, 2, kSuperLast, 2, false) && !ask(p, 2, kMrdump, 1, false)); /* reads go everywhere */
}

static const char *find(testgpt::Unit &u, WriteWindow &w, const std::string &id = testgpt::kMacId) {
    Guid g{};
    CHECK(malum::mt6893_msdc::parse_guid(id.c_str(), static_cast<uint32_t>(id.size()), g));
    return find_window(u.primary.data(), u.backup.data(), u.blocks, g, w);
}
static void refused(const char *what, const std::function<void(std::vector<testgpt::Part> &)> &change,
                    uint64_t blocks = kUnit) {
    auto parts = testgpt::device_parts();
    change(parts);
    auto u = testgpt::make_unit(blocks, parts);
    WriteWindow w;
    const char *why = find(u, w);
    if (!why) std::fprintf(stderr, "accepted: %s\n", what);
    CHECK(why && !w.open && !w.allows(kFirst, 1));
}

int main() {
    Policy p;
    p.unit = 2;
    p.blocks = kUnit;
    p.unit_writable = true;
    { /* the right window, from a table like the device's */
        auto u = testgpt::make_unit(kUnit, testgpt::device_parts());
        CHECK(!find(u, p.window) && p.window.open && p.window.first == kFirst &&
              p.window.last == kWriteLast && p.window.partition == 58 &&
              std::string(p.window.name) == "userdata");
        edges(p);
        WriteWindow w;
        for (uint32_t i : {0u, 56u, 58u, 59u})
            CHECK(find(u, w, testgpt::device_parts()[i].id) && !w.open);
        CHECK(!p.may_write(kSuperLast, 1) && !p.may_write(kWriteLast + 1, 1)); /* the window by itself */
    }
    { /* a window that is wrong in every way: the fixed limits hold by themselves */
        Policy all = p;
        all.window.first = 0;
        all.window.last = ~0ULL >> 1;
        CHECK(all.may_write(kSuperLast, 1) && all.may_write(kMrdump, 1));
        edges(all);
        for (uint8_t lun : {uint8_t{0}, uint8_t{1}, uint8_t{3}, uint8_t{7}}) {
            Policy other = all;
            CHECK(ask(other, lun, kFirst, 1)); /* not the unit in use */
            other.unit = lun;
            CHECK(ask(other, lun, kFirst, 1)); /* a wrong unit in use */
        }
        for (uint64_t blocks : {kUnit - 1, kUnit + 1, kUnit * 2}) {
            Policy other = all;
            other.blocks = blocks;
            CHECK(ask(other, 2, kFirst, 1));
        }
        all.window.open = false;
        CHECK(ask(all, 2, kFirst, 1));
        all.window.open = true;
        all.unit_writable = false;
        CHECK(ask(all, 2, kFirst, 1));
    }
    using Parts = std::vector<testgpt::Part>;
    refused("starts one block later", [](Parts &v) { v[57].first += 1; });
    refused("starts 4 MiB later", [](Parts &v) { v[57].first += 1024; });
    refused("starts 4 MiB earlier", [](Parts &v) { v[57].first -= 1024, v[56].last -= 1024; });
    refused("ends one block earlier", [](Parts &v) { v[57].last -= 1; });
    refused("ends one block later", [](Parts &v) { v[57].last += 1, v[58].first += 1; });
    refused("another name", [](Parts &v) { v[57].name = "userdat"; });
    refused("a longer name", [](Parts &v) { v[57].name = "userdata2"; });
    refused("another number", [](Parts &v) { std::swap(v[57], v[56]); });
    refused("59 partitions", [](Parts &v) { v.pop_back(); });
    refused("61 partitions", [](Parts &v) {
        v[59].last -= 1;
        v.push_back(
            {testgpt::kBasic, "22222222-2222-3333-4444-555555555561", v[59].last + 1, v[59].last + 1, "x"});
    });
    refused("a larger unit", [](Parts &) {}, kUnit + 1024);
    if (!g_failures) std::puts("ufs_userdata_test: ok");
    return g_failures != 0;
}
