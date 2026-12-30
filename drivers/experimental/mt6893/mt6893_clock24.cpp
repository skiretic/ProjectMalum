// SPDX-License-Identifier: MIT
/* Gives Apple's audio libraries and Swift's sleep the machine's own timer frequency (mt6893_clock24.hpp says why), and
 * objc_msgSend a check for half-read cache entries (mt6893_objc_cache.hpp).
 *
 * The kernel checks the hash of every page of a signed file once after reading it, before anybody can use it.
 * build_mt6893_kext.py leads the calls to that check through the hook below, which changes them right after
 * it, in memory only: the file on the disk and its signature stay as they are. A page that is thrown out and read again
 * comes through here again. */
#include <stddef.h>
#include <stdint.h>

#include "mt6893_clock24.hpp"
#include "mt6893_objc_cache.hpp"
#include "vma2_kpi.hpp"

using malum::klog;

/* XNU's check of one page (bsd/kern/ubc_subr.c, cs_validate_hash). `bytes` gets how much one hash covers. */
extern "C" int kpi_cs_validate_hash(void *blobs, void *pager, uint64_t offset, const void *data,
                                    size_t *bytes, uint32_t *tainted) noexcept;

namespace malum::mt6893_clock24 {
namespace {

uint32_t g_hz = 0u; /* 0: change nothing */
uint32_t g_changed = 0u, g_foreign = 0u;
uint32_t g_objc = 0u, g_objc_pages = 0u; /* g_objc 0: leave objc_msgSend alone */

bool writable(const void *va) noexcept {
    uint64_t daif = 0u, par = 1u;
    __asm__ volatile("mrs %0, daif\n"
                     "msr daifset, #3\n"
                     "at s1e1w, %2\n"
                     "isb\n"
                     "mrs %1, par_el1\n"
                     "msr daif, %0\n"
                     : "=&r"(daif), "=&r"(par)
                     : "r"(va)
                     : "memory");
    return (par & 1u) == 0u;
}

/* The kernel may make the page executable without another look at the caches: new code has to be in memory as far as the
 * instruction caches read it, and out of those. 64 bytes is the shortest line of both kinds of core. */
void sync_code(const void *page) noexcept {
    const auto at = reinterpret_cast<uintptr_t>(page);
    for (uintptr_t va = at; va < at + kPageBytes; va += 64u)
        __asm__ volatile("dc cvau, %0" ::"r"(va) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    for (uintptr_t va = at; va < at + kPageBytes; va += 64u)
        __asm__ volatile("ic ivau, %0" ::"r"(va) : "memory");
    __asm__ volatile("dsb ish\n"
                     "isb" ::
                         : "memory");
}

void start_objc() noexcept {
    uint32_t wanted = 1u;
    (void)kpi_PE_parse_boot_argn("malum_objc_tear", &wanted, sizeof(wanted));
    uint64_t isar1 = 0u, isar2 = 0u, mmfr2 = 0u;
    __asm__("mrs %0, id_aa64isar1_el1\n"
            "mrs %1, s3_0_c0_c6_2\n" /* id_aa64isar2_el1 */
            "mrs %2, s3_0_c0_c7_2\n" /* id_aa64mmfr2_el1 */
            : "=r"(isar1), "=r"(isar2), "=r"(mmfr2));
    const bool on = wanted != 0u && mt6893_objc_cache::needed(isar1, isar2, mmfr2);
    klog("[MT6893-OBJC] half-read cache entries: %s\n", on ? "caught in objc_msgSend" : "not looked for");
    __atomic_store_n(&g_objc, on ? 1u : 0u, __ATOMIC_RELEASE);
}

void correct_objc(void *page) noexcept {
    switch (mt6893_objc_cache::correct(static_cast<uint32_t *>(page), writable)) {
    case mt6893_objc_cache::result::other:
        break;
    case mt6893_objc_cache::result::unknown:
        klog("[MT6893-OBJC] BUG: a message-send page with other code, left alone\n");
        break;
    case mt6893_objc_cache::result::changed:
        sync_code(page);
        klog("[MT6893-OBJC] message-send page corrected, %u so far\n",
             __atomic_add_fetch(&g_objc_pages, 1u, __ATOMIC_RELAXED));
        break;
    }
}

} // namespace

void start() noexcept {
    start_objc();
    uint32_t wanted = 0u;
    if (!kpi_PE_parse_boot_argn("malum_clock24", &wanted, sizeof(wanted)) || wanted != 1u) return;
    /* The ratio that user space gets from mach_timebase_info(), not the timer's register. */
    uint64_t hz = 0u;
    kpi_nanoseconds_to_absolutetime(1000000000u, &hz);
    if (hz < 1000000u || hz > 1000000000u) {
        klog("[MT6893-CLOCK24] BUG: a timer of %llu Hz\n", hz);
        return;
    }
    klog("[MT6893-CLOCK24] the audio libraries and Swift get a timer of %llu Hz\n", hz);
    if (hz != kAppleHz) __atomic_store_n(&g_hz, static_cast<uint32_t>(hz), __ATOMIC_RELEASE);
}

} // namespace malum::mt6893_clock24

extern "C" __attribute__((used)) int malum_mt6893_cs_validate_hook(void *blobs, void *pager, uint64_t offset,
                                                                   const void *data, size_t *bytes,
                                                                   uint32_t *tainted) noexcept {
    using namespace malum::mt6893_clock24;
    const int valid = kpi_cs_validate_hash(blobs, pager, offset, data, bytes, tainted);
    if (!valid || *tainted != 0u || *bytes != kPageBytes) return valid;
    /* The page is not in anybody's address space yet, and `data` is its place in the kernel's map of all memory. */
    if (__atomic_load_n(&g_objc, __ATOMIC_ACQUIRE) != 0u) correct_objc(const_cast<void *>(data));
    const uint32_t hz = __atomic_load_n(&g_hz, __ATOMIC_ACQUIRE);
    if (hz == 0u) return valid;
    auto *words = static_cast<uint64_t *>(const_cast<void *>(data));
    switch (correct(words, offset, hz, writable)) {
    case result::other:
        break;
    case result::foreign:
        (void)__atomic_add_fetch(&g_foreign, 1u, __ATOMIC_RELAXED);
        break;
    case result::changed_code:
        sync_code(data);
        [[fallthrough]];
    case result::changed:
        klog("[MT6893-CLOCK24] page %#llx corrected, %u so far, %u pages at such places left alone\n", offset,
             __atomic_add_fetch(&g_changed, 1u, __ATOMIC_RELAXED),
             __atomic_load_n(&g_foreign, __ATOMIC_RELAXED));
        break;
    }
    return valid;
}
