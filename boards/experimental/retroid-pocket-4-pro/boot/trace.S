/* SPDX-License-Identifier: MIT
 *
 * Diagnostic build only (el1_only.py --trace): records of the first kernel exceptions, panics and a few marks, for
 * the time before the console works. 64 bytes each in the unused driver data region, cleaned to memory at once so
 * that the loader's second core can copy them out. The first 128 are kept; with --trace-calls or --trace-last the last 128. Uses TPIDR_EL0 and TPIDRRO_EL0 as scratch: user space breaks. */
#define TRACE_AT 56                     /* where the next record goes, less 64. malum_el1_shim.c reads the words before it */
    .text
    .macro  record id, vector=0, irq=0
    msr     tpidr_el0, x0
    msr     tpidrro_el0, x1
    adrp    x0, trace_ring
    ldr     x1, [x0, #TRACE_AT]
    tbnz    x1, #13, 9f                 /* full */
    add     x0, x0, x1
    mov     x1, #\id
    str     x1, [x0, #64]
    .if \irq
    mov     x1, #0
    tbz     x29, #63, 8f
    ldr     x1, [x29, #8]               /* return address of the interrupted function, instead of ESR */
8:
    .else
    mrs     x1, esr_el1
    .endif
    str     x1, [x0, #72]
    mrs     x1, elr_el1
    str     x1, [x0, #80]
    .if \irq
    mrs     x1, S3_0_C12_C12_2          /* ICC_HPPIR1_EL1: the interrupt, instead of FAR */
    .else
    mrs     x1, far_el1
    .endif
    str     x1, [x0, #88]
    .if \vector
    mrs     x1, sp_el0
    .else                               /* the kernel runs on SP_EL0, where reading it by name is undefined */
    mov     x1, sp
    .endif
    str     x1, [x0, #96]
    .if \irq
    mov     x1, #0
    tbz     x29, #63, 8f
    ldr     x1, [x29]
    tbz     x1, #63, 8f
    ldr     x1, [x1, #8]                /* and of its caller, instead of LR */
8:  str     x1, [x0, #104]
    .else
    str     x30, [x0, #104]
    .endif
    mrs     x1, spsr_el1
    str     x1, [x0, #112]
    mrs     x1, cntvct_el0
    str     x1, [x0, #120]
    add     x1, x0, #64
    dc      civac, x1
    .if \irq                            /* the next record replaces that of a timer tick, so the last one shows */
    dsb     sy
    mrs     x1, S3_0_C12_C12_2
    sub     x1, x1, #27
    cbz     x1, 9f
    .endif
    adrp    x0, trace_ring
    ldr     x1, [x0, #TRACE_AT]
    add     x1, x1, #64
    .if TRACE_WRAP
    and     x1, x1, #0x1fff
    .endif
    str     x1, [x0, #TRACE_AT]
    dc      civac, x0
    dsb     sy
9:  mrs     x1, tpidrro_el0
    mrs     x0, tpidr_el0
    .endm

    .global trace_call, trace_sync_sp0, trace_sync_spx, trace_serror_sp0, trace_irq_sp0, trace_fiq_sp0, trace_mmu, trace_arm_init, trace_panic
trace_sync_sp0:
    record  1, vector=1
    b       vec_sync_sp0
trace_sync_spx:
    record  2, vector=1
    b       vec_sync_spx
trace_serror_sp0:
    record  3, vector=1
    b       vec_serror_sp0
trace_irq_sp0:
    record  4, vector=1, irq=1
    b       vec_irq_sp0
trace_fiq_sp0:
    record  5, vector=1
    b       vec_fiq_sp0
trace_mmu:
    record  10
    mov     x0, #0x300000               /* the instruction this replaced */
    b       site_mmu + 4
trace_arm_init:
    record  11
    nop
    b       site_arm_init + 4
trace_panic:                            /* x0 = format, x30 = caller, variable arguments on the stack */
    record  20
    adrp    x16, trace_ring
    ldr     x17, [x16, #TRACE_AT]
    tbnz    x17, #13, 1f
    add     x16, x16, x17
    str     x0, [x16, #8]               /* over ESR, ELR, FAR: format and arguments */
    ldr     x17, [sp]
    str     x17, [x16, #16]
    ldr     x17, [sp, #8]
    str     x17, [x16, #24]
    ldr     x17, [sp, #16]
    str     x17, [x16, #32]
    ldr     x17, [sp, #24]
    str     x17, [x16, #48]
    dc      civac, x16
    dsb     sy
1:  nop
    b       site_panic + 4

/* --trace-calls: a per-site stub saved x16 and x30 (the traced call's return address) at [sp]. Keeps all registers. */
trace_call:
    stp     x0, x1, [sp, #-32]!
    stp     x2, x17, [sp, #16]
    adrp    x16, trace_ring
    ldr     x17, [x16, #TRACE_AT]
    tbnz    x17, #13, 1f
    add     x16, x16, x17
    mov     x2, #30
    stp     x2, x0, [x16, #64]          /* kind, first two arguments, stack, return address */
    str     x1, [x16, #80]
    add     x2, sp, #48
    str     x2, [x16, #96]
    ldr     x2, [sp, #40]
    str     x2, [x16, #104]
    mrs     x2, daif
    str     x2, [x16, #112]
    mrs     x2, cntvct_el0
    str     x2, [x16, #120]
    add     x2, x16, #64
    dc      civac, x2
    adrp    x16, trace_ring
    add     x17, x17, #64
    .if TRACE_WRAP
    and     x17, x17, #0x1fff
    .endif
    str     x17, [x16, #TRACE_AT]
    dc      civac, x16
    dsb     sy
1:  ldp     x2, x17, [sp, #16]
    ldp     x0, x1, [sp], #32
    ret
