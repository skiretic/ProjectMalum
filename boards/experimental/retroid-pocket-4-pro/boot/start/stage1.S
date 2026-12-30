/* SPDX-License-Identifier: MIT
 *
 * The first stage's entry. The bootloader starts the Linux image in front of it, whose first instruction leads here:
 * EL1, MMU and data cache off, x0 = device tree. Runs at any address that is a multiple of 4 KiB.
 * With the MMU off all memory is of the Device type: pack_stage1.py refuses the instructions that abort there. */
    .section .text.head, "ax"
    .global _start, leave, attempt, give_up, attempt_sp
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

/* int attempt(void (*run)(void *), void *context): 0, or 1 if a data abort ended it. May be nested. */
attempt:
    stp     x29, x30, [sp, #-176]!
    stp     x19, x20, [sp, #16]
    stp     x21, x22, [sp, #32]
    stp     x23, x24, [sp, #48]
    stp     x25, x26, [sp, #64]
    stp     x27, x28, [sp, #80]
    stp     d8, d9, [sp, #96]
    stp     d10, d11, [sp, #112]
    stp     d12, d13, [sp, #128]
    stp     d14, d15, [sp, #144]
    adrp    x9, attempt_sp
    ldr     x10, [x9, :lo12:attempt_sp]
    str     x10, [sp, #160]                 /* the one around it */
    mov     x10, sp
    str     x10, [x9, :lo12:attempt_sp]
    mov     x8, x0
    mov     x0, x1
    blr     x8
    mov     x0, #0
1:  ldr     x10, [sp, #160]
    adrp    x9, attempt_sp
    str     x10, [x9, :lo12:attempt_sp]
    ldp     x19, x20, [sp, #16]
    ldp     x21, x22, [sp, #32]
    ldp     x23, x24, [sp, #48]
    ldp     x25, x26, [sp, #64]
    ldp     x27, x28, [sp, #80]
    ldp     d8, d9, [sp, #96]
    ldp     d10, d11, [sp, #112]
    ldp     d12, d13, [sp, #128]
    ldp     d14, d15, [sp, #144]
    ldp     x29, x30, [sp], #176
    ret
give_up:                                    /* x0 = what attempt_sp was when the exception came */
    mov     sp, x0
    mov     x0, #1
    b       1b
    .balign 2048
vectors:
    .rept   16
    .balign 128
    mrs     x0, esr_el1
    mrs     x1, elr_el1
    mrs     x2, far_el1
    adrp    x3, attempt_sp                  /* keep the stack of what goes on after an attempt */
    ldr     x3, [x3, :lo12:attempt_sp]
    cbnz    x3, 1f
    adrp    x3, stack_top
    add     x3, x3, :lo12:stack_top
1:  mov     sp, x3
    b       stage1_fault
    .endr
    .bss
    .balign 16
    .skip   0x8000
stack_top:
attempt_sp:
    .skip   8
