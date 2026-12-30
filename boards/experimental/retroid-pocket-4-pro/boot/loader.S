/* SPDX-License-Identifier: MIT
 *
 * Linux Image header and entry of the MT6893 loader. kexec starts it at EL1 with the MMU off. */
    .section .text.head, "ax"
    .global _start, dcache_line, enter_kernel
_start:
    b       1f
    .long   0
    .quad   0
    .quad   IMAGE_SIZE
    .quad   0xa
    .quad   0, 0, 0
    .ascii  "ARM\x64"
    .long   0
1:  msr     daifset, #0xf
    mov     x1, x0
    adr     x0, _start
    adr     x2, stack_top
    mov     sp, x2
    b       loader_main

enter_kernel:                           /* x0 = kernel entry, x1 = boot_args */
    mov     x9, x0
    mov     x0, x1
    ldr     x10, =0x30d00800            /* as malum_el2.c: MMU and caches off, RES1 bits */
    msr     sctlr_el1, x10
    mov     x10, #(3 << 20)
    msr     cpacr_el1, x10
    mov     x10, #0xf0
    msr     S3_0_C4_C6_0, x10           /* ICC_PMR_EL1 */
    dsb     sy
    ic      iallu
    dsb     sy
    isb
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    br      x9
#ifdef TRACE_PA
    .global monitor_entry
monitor_entry:                          /* second core, from PSCI CPU_ON, MMU off */
    msr     daifset, #0xf
    adr     x2, monitor_top
    mov     sp, x2
    b       monitor_main
#endif
    .ltorg
    .balign 16
#ifdef TRACE_PA
    .skip   0x400
monitor_top:
#endif
    .skip   0x2000
stack_top:
