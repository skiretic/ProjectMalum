// SPDX-License-Identifier: MIT
/* Says which memory macOS has, and tests it: malum_ram_test=1 all that it can get, a larger number that many MiB.
 *
 * The memory has holes (boards/experimental/retroid-pocket-4-pro/boot/ram.h). pack.py writes the pieces between them into /chosen, malum-ram: address
 * and size, 64 bits each. The test runs before the root disk is looked for, when nearly everything is still free. It takes what
 * it can get in blocks, writes to each word its own physical address, changed by a pattern, sends that out of the caches, waits,
 * and reads it back from the DRAM. Then the same with all bits turned. Two addresses that reach the same cell, a firmware that
 * writes into our memory and a page from outside the pieces all show up. */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_ram.hpp"
#include "vma2_kpi.hpp"

extern "C" void kpi_halt_all_cpus(int reboot);

namespace malum::mt6893_ram {
namespace {

constexpr uint32_t kBlock = 4u << 20, kBlocksMax = 2048u, kPage = 16384u, kWords = kPage / 8u;
constexpr uint32_t kKeepFree = (384u << 20) / kPage; /* pages: what the kernel goes on with meanwhile */
constexpr uint32_t kKeepFreeAlone = (96u << 20) / kPage;
constexpr uint32_t kPauseMs = 5000u, kPauseAloneMs = 30000u, kShowMs = 30000u, kBadShown = 8u;

struct Test {
    uint8_t *block[kBlocksMax];
    uint64_t pages[kPiecesMax];
    uint32_t blocks, bad, outside;
    uint32_t step; /* every how manieth page is written: QEMU on a small machine has no room for all */
};

uint32_t read_pieces(Piece *pieces) noexcept {
    const IORegistryPlane *plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    IORegistryEntry *node =
        plane ? kpi_IORegistryEntry_fromPath("/chosen", plane, nullptr, nullptr, nullptr) : nullptr;
    OSObject *prop = node ? kpi_IORegistryEntry_copyProperty(node, "malum-ram") : nullptr;
    uint32_t count = 0u;
    if (prop && kpi_OSMetaClassBase_metaCast(prop, "OSData")) {
        const uint32_t bytes = kpi_OSData_getLength(prop);
        if (bytes % sizeof(Piece) == 0u && bytes <= kPiecesMax * sizeof(Piece)) {
            mem_copy(pieces, kpi_OSData_getBytesNoCopy(prop), bytes);
            count = bytes / sizeof(Piece);
        }
    }
    if (prop) kpi_OSObject_release(prop);
    if (node) kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
    return count;
}

uint32_t free_pages() noexcept {
    int words[104] = {}; /* vm_statistics64: the free pages are the first word */
    uint32_t count = 40u;
    return kpi_vm_stats(words, &count) == 0 ? static_cast<uint32_t>(words[0]) : 0u;
}

uint64_t physical(const void *at) noexcept {
    uint64_t par;
    __asm__ volatile("mrs x9, daif\n msr daifset, #0xf\n at s1e1r, %1\n isb\n mrs %0, par_el1\n msr daif, x9"
                     : "=r"(par)
                     : "r"(at)
                     : "x9");
    return par & 1u ? 0u : par & 0x0000FFFFFFFFC000ull;
}

void send_out(const uint8_t *page) noexcept {
    for (uint32_t i = 0u; i < kPage; i += 64u)
        __asm__ volatile("dc civac, %0" ::"r"(page + i) : "memory");
}

void fill(const Test &t, uint64_t flip) noexcept {
    for (uint32_t b = 0u; b < t.blocks; ++b) {
        for (uint32_t p = 0u; p < kBlock; p += kPage * t.step) {
            auto *const words = reinterpret_cast<uint64_t *>(t.block[b] + p);
            const uint64_t pa = physical(words);
            for (uint32_t i = 0u; i < kWords; ++i)
                words[i] = expected(pa + i * 8u, flip);
            send_out(t.block[b] + p);
        }
        if (b % 16u == 15u) kpi_IOSleep(1u); /* the watchdog lives from thread switches */
    }
    platform::dsb_sy();
}

void check(Test &t, uint64_t flip, const Piece *pieces, uint32_t count, bool first) noexcept {
    for (uint32_t b = 0u; b < t.blocks; ++b) {
        for (uint32_t p = 0u; p < kBlock; p += kPage) {
            const auto *const words = reinterpret_cast<const volatile uint64_t *>(t.block[b] + p);
            const uint64_t pa = physical(t.block[b] + p);
            const uint32_t piece = piece_of(pieces, count, pa);
            if (piece == count) {
                if (t.outside++ == 0u) klog("[MT6893-RAM] page 0x%llx IS NOT OURS\n", pa);
            } else if (first) {
                ++t.pages[piece];
            }
            if (p / kPage % t.step != 0u) continue;
            for (uint32_t i = 0u; i < kWords; ++i) {
                const uint64_t got = words[i], want = expected(pa + i * 8u, flip);
                if (got == want) continue;
                if (t.bad++ < kBadShown)
                    klog("[MT6893-RAM] WRONG at 0x%llx: 0x%llx, not 0x%llx\n", pa + i * 8u, got, want);
            }
            send_out(t.block[b] + p); /* the next reading must not come from the caches either */
        }
        if (b % 16u == 15u) kpi_IOSleep(1u);
    }
}

bool test(const Piece *pieces, uint32_t count, uint32_t blocks, bool alone) noexcept {
    auto *const t = static_cast<Test *>(kpi_IOMallocData(sizeof(Test)));
    if (!t) return false;
    mem_zero(t, sizeof(*t));
    if (!kpi_PE_parse_boot_argn("malum_ram_step", &t->step, sizeof(t->step)) || t->step == 0u ||
        t->step > kBlock / kPage)
        t->step = 1u;
    const uint32_t keep = alone ? kKeepFreeAlone : kKeepFree;
    const uint64_t from = now_usec();
    while (t->blocks < blocks && free_pages() > keep + kBlock / kPage) {
        auto *const block = static_cast<uint8_t *>(kpi_IOMallocData(kBlock));
        if (!block) break;
        t->block[t->blocks++] = block;
    }
    klog("[MT6893-RAM] test: %u MiB, one page of %u, twice\n", t->blocks * (kBlock >> 20), t->step);
    for (uint32_t round = 0u; round < 2u; ++round) {
        const uint64_t flip = round ? ~0ull : 0ull;
        fill(*t, flip);
        kpi_IOSleep(alone ? kPauseAloneMs : kPauseMs);
        check(*t, flip, pieces, count, round == 0u);
    }
    for (uint32_t i = 0u; i < count; ++i)
        klog("[MT6893-RAM] tested in 0x%llx: %llu of %llu MiB\n", pieces[i].at, t->pages[i] / 64u,
             pieces[i].size >> 20);
    const bool good = t->blocks != 0u && t->bad == 0u && t->outside == 0u;
    klog("[MT6893-RAM] test %s: %u words wrong, %u pages not ours, %llu s\n", good ? "passed" : "FAILED",
         t->bad, t->outside, (now_usec() - from) / 1000000u);
    if (t->step != 1u && !alone)
        return good; /* QEMU: nobody touches the other pages, and macOS lives in what is left */
    for (uint32_t b = 0u; b < t->blocks; ++b)
        kpi_IOFreeData(t->block[b], kBlock);
    kpi_IOFreeData(t, sizeof(Test));
    return good;
}

} // namespace

void start() noexcept {
    Piece pieces[kPiecesMax] = {};
    const uint32_t count = read_pieces(pieces);
    if (count == 0u) return;
    uint64_t total = 0u;
    for (uint32_t i = 0u; i < count; ++i)
        total += pieces[i].size;
    klog("[MT6893-RAM] %llu MiB in %u pieces, %u MiB free\n", total >> 20, count, free_pages() / 64u);
    for (uint32_t i = 0u; i < count; ++i)
        klog("[MT6893-RAM] 0x%llx to 0x%llx, %llu KiB\n", pieces[i].at, pieces[i].at + pieces[i].size,
             pieces[i].size >> 10);
    uint32_t wanted = 0u, alone = 0u;
    if (!kpi_PE_parse_boot_argn("malum_ram_test", &wanted, sizeof(wanted)) || wanted == 0u) return;
    (void)kpi_PE_parse_boot_argn("malum_ram_only", &alone, sizeof(alone));
    const uint32_t blocks = wanted / (kBlock >> 20);
    const bool good =
        test(pieces, count, wanted == 1u || blocks > kBlocksMax ? kBlocksMax : blocks, alone == 1u);
    if (alone != 1u) return;
    /* No driver for a disk has been started yet, and none will be. */
    klog("\n\n    MEMORY TEST %s\n\n    Restart in %u s.\n", good ? "PASSED" : "FAILED", kShowMs / 1000u);
    kpi_IOSleep(kShowMs);
    kpi_halt_all_cpus(1);
    for (;;)
        kpi_IOSleep(1000u); /* never on to the disks */
}

} // namespace malum::mt6893_ram
