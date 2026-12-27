/* Retroid Pocket 4 Pro (MediaTek MT6893) kext entry point, called in place of bsd_init's _IOFindBSDRoot. */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi.hpp"

/* First 3 qwords of RW: the trap census words that malum-xlate/malum_el1_shim.c reads. Zero = off. */
extern "C" __attribute__((section(".data.malum_trap_abi"), aligned(8),
                          used)) uint64_t malum_trap_census_abi[3] = {0ULL, 0ULL, 0ULL};

/* The compiler calls these for structure copies and clears. */
extern "C" void *memcpy(void *dst, const void *src, size_t n) {
    auto *d = static_cast<volatile uint8_t *>(dst);
    const auto *s = static_cast<const volatile uint8_t *>(src);
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return dst;
}

extern "C" void *memset(void *dst, int c, size_t n) {
    auto *d = static_cast<volatile uint8_t *>(dst);
    for (size_t i = 0; i < n; ++i)
        d[i] = static_cast<uint8_t>(c);
    return dst;
}

/* Darwin passes variadic arguments on the stack: x0 = format, x1 = arguments, x2 = count. */
__asm__(".text\n"
        ".balign 4\n"
        ".global malum_darwin_iolog_tramp\n"
        "malum_darwin_iolog_tramp:\n"
        "  stp x29, x30, [sp, #-16]!\n"
        "  mov x29, sp\n"
        "  cbz x2, 2f\n"
        "  lsl x3, x2, #3\n"
        "  add x3, x3, #15\n"
        "  and x3, x3, #~15\n"
        "  sub sp, sp, x3\n"
        "  mov x4, #0\n"
        "1:\n"
        "  ldr x5, [x1, x4, lsl #3]\n"
        "  str x5, [sp, x4, lsl #3]\n"
        "  add x4, x4, #1\n"
        "  cmp x4, x2\n"
        "  b.lo 1b\n"
        "2:\n"
        "  bl kpi_IOLog\n"
        "  mov sp, x29\n"
        "  ldp x29, x30, [sp], #16\n"
        "  ret\n");

namespace malum::mt6893_msdc {
bool register_service() noexcept;
void root_device_resolved() noexcept;
} // namespace malum::mt6893_msdc

extern "C" int malum_mt6893_before_find_bsd_root(char *rootName, unsigned int rootNameSize, uint32_t *rootDev,
                                                 uint32_t *flags) {
    static bool s_started = false;
    if (!s_started) {
        s_started = true;
        malum::klog("[MT6893-KEXT] online\n");
        (void)malum::mt6893_msdc::register_service();
    }
    const int rc = kpi_IOFindBSDRoot(rootName, rootNameSize, rootDev, flags);
    malum::mt6893_msdc::root_device_resolved();
    return rc;
}
