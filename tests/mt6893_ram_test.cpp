// SPDX-License-Identifier: MIT
// boards/experimental/retroid-pocket-4-pro/boot/ram.c against a model of the kernel around it, and the arithmetic of mt6893_ram.hpp.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <vector>

#include "../drivers/experimental/mt6893/mt6893_ram.hpp"
#include "ram.h"

#define CHECK(x) \
    do { \
        if (!(x)) { \
            std::printf("line %d: %s\n", __LINE__, #x); \
            std::exit(1); \
        } \
    } while (0)

struct Panicked {};
struct Call {
    uint64_t pa, size;
};
static std::vector<Call> mapped;
static std::set<uint64_t> freed;
static uint64_t offset_now;

#define X(from, to) {from, to},
extern "C" {
uint64_t gVirtBase = 0xFFFFFE0006F04000ull, gPhysBase, vm_pages = 0xFFFFFE0010000000ull;
uint32_t vm_pages_first_pnum;
uint64_t vm_first_phys;
uint16_t *pp_attr_table;
extern const uint64_t ram_holes[][2];
extern const char ram_steal_panic[];
const uint64_t ram_holes[][2] = {RAM_HOLES(X){0, 0}};
const char ram_steal_panic[] = "steal";
void ram_map(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
void ram_release(const uint64_t *, uint64_t);
void arm_vm_page_granular_prot(uint64_t start, uint64_t size, uint64_t pa_offset, uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                               uint64_t e) {
    CHECK(pa_offset == offset_now && a == 1 && b == 2 && c == 3 && d == 4 && e == 5 && size != 0);
    mapped.push_back({start - gVirtBase + gPhysBase - pa_offset, size});
}
void vm_page_release_startup(const uint64_t *list, uint64_t options) {
    CHECK(options == 4);
    freed.insert((list[0] - vm_pages) / 48u + vm_pages_first_pnum);
}
void panic(const char *text) {
    CHECK(text == ram_steal_panic);
    throw Panicked{};
}
}

static bool in_hole(uint64_t pa) {
    for (auto *h = ram_holes; (*h)[1] != 0; ++h)
        if (pa >= (*h)[0] && pa < (*h)[1]) return true;
    return false;
}

static void run(uint64_t base, uint64_t from, uint64_t end) {
    constexpr uint64_t kPage = 16384u;
    gPhysBase = base;
    mapped.clear();
    offset_now = 0x48D140000ull;
    ram_map(from - base + gVirtBase + offset_now, end - from, offset_now, 1, 2, 3, 4, 5);
    uint64_t at = from;
    for (const Call &c : mapped) { // in order, nothing twice, and what is left out is a hole
        CHECK(c.pa >= at && c.pa % kPage == 0 && c.size % kPage == 0);
        for (; at < c.pa; at += kPage)
            CHECK(in_hole(at));
        for (; at < c.pa + c.size; at += kPage)
            CHECK(!in_hole(at));
    }
    for (; at < end; at += kPage)
        CHECK(in_hole(at));

    freed.clear();
    std::vector<uint16_t> attributes((end - base) / kPage);
    pp_attr_table = attributes.data();
    vm_first_phys = base;
    vm_pages_first_pnum = static_cast<uint32_t>(from / kPage);
    for (uint64_t pa = from; pa < end; pa += kPage) {
        const uint64_t page = vm_pages + (pa - from) / kPage * 48u;
        const uint64_t list[2] = {page, page};
        ram_release(list, 4);
    }
    for (uint64_t pa = from; pa < end; pa += kPage)
        CHECK(freed.count(pa / kPage) == (in_hole(pa) ? 0u : 1u) && attributes[(pa - base) / kPage] == (in_hole(pa) ? 7u : 0u));
}

int main() {
    run(RAM_BASE, RAM_BASE + 0x6000000u, RAM_END - 0x100000u);
    run(0x140F04000ull, 0x147000000ull, 0x1F8E04000ull); // --ram small: one piece
    CHECK(mapped.size() == 1);
    // The first free page behind a hole: something has been put into it already.
    gPhysBase = RAM_BASE;
    vm_pages_first_pnum = 0x60000000u >> 14;
    const uint64_t list[2] = {vm_pages, vm_pages};
    bool stopped = false;
    try {
        ram_release(list, 4);
    } catch (const Panicked &) {
        stopped = true;
    }
    CHECK(stopped);

    using namespace malum::mt6893_ram;
    constexpr Piece pieces[] = {{0x4000, 0x4000}, {0x10000, 0x8000}};
    static_assert(piece_of(pieces, 2, 0x3FFF) == 2 && piece_of(pieces, 2, 0x4000) == 0 && piece_of(pieces, 2, 0x8000) == 2 &&
                  piece_of(pieces, 2, 0x17FFF) == 1 && piece_of(pieces, 2, 0x18000) == 2);
    static_assert(expected(0x1000, 0) == ~expected(0x1000, ~0ull) && expected(0x1000, 0) != expected(0x100001000, 0));
    std::puts("mt6893_ram_test: ok");
}
