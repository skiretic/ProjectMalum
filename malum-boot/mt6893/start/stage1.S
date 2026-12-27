/* The first stage's entry. The bootloader starts the Linux image in front of it, whose first instruction leads here:
 * EL1, MMU and data cache off, x0 = device tree. Runs at any address that is a multiple of 4 KiB. */
    .section .text.head, "ax"
    .global _start, leave
_start:
    msr     daifset, #0xf
    mov     x19, x0
    adrp    x1, stack_top
    add     x1, x1, :lo12:stack_top
    mov     sp, x1
    mrs     x2, cpacr_el1                   /* the SHA instructions use the vector registers */
    orr     x2, x2, #(3 << 20)
    msr     cpacr_el1, x2
    mrs     x2, sctlr_el1                   /* instruction cache on */
    orr     x2, x2, #(1 << 12)
    ic      iallu
    dsb     sy
    msr     sctlr_el1, x2
    isb
    adr     x0, _start                      /* what depends on the address where this runs */
    adrp    x1, __rela_start
    add     x1, x1, :lo12:__rela_start
    adrp    x2, __rela_end
    add     x2, x2, :lo12:__rela_end
1:  cmp     x1, x2
    b.hs    2f
    ldp     x3, x4, [x1], #16               /* offset, type (1027: relative) */
    ldr     x5, [x1], #8
    cmp     x4, #1027
    b.ne    1b
    add     x5, x5, x0
    str     x5, [x0, x3]
    b       1b
2:  dsb     sy
    adr     x3, vectors
    msr     vbar_el1, x3
    isb
    mov     x1, x19
    bl      stage1_main
    b       .

leave:                                      /* x0 = entry, x1 = device tree */
    mov     x9, x0
    mov     x0, x1
    mrs     x2, sctlr_el1
    bic     x2, x2, #(1 << 12)
    dsb     sy
    msr     sctlr_el1, x2
    ic      iallu
    dsb     sy
    isb
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    br      x9
    .balign 2048
vectors:
    .rept   16
    .balign 128
    mrs     x0, esr_el1
    mrs     x1, elr_el1
    mrs     x2, far_el1
    adrp    x3, stack_top
    add     x3, x3, :lo12:stack_top
    mov     sp, x3
    b       stage1_fault
    .endr
    .bss
    .balign 16
    .skip   0x8000
stack_top:
