/* Diagnostic build only (el1_only.py --trace): records of the first kernel exceptions, panics and a few marks, for
 * the time before the console works. 64 bytes each in the unused driver data region, cleaned to memory at once so
 * that the loader's second core can copy them out. Uses TPIDR_EL0 and TPIDRRO_EL0 as scratch: user space breaks. */
    .text
    .macro  record id
    msr     tpidr_el0, x0
    msr     tpidrro_el0, x1
    adrp    x0, trace_ring
    ldr     x1, [x0]
    tbnz    x1, #13, 9f                 /* full */
    add     x0, x0, x1
    mov     x1, #\id
    str     x1, [x0, #64]
    mrs     x1, esr_el1
    str     x1, [x0, #72]
    mrs     x1, elr_el1
    str     x1, [x0, #80]
    mrs     x1, far_el1
    str     x1, [x0, #88]
    mrs     x1, sp_el0
    str     x1, [x0, #96]
    str     x30, [x0, #104]
    mrs     x1, spsr_el1
    str     x1, [x0, #112]
    mrs     x1, cntvct_el0
    str     x1, [x0, #120]
    add     x1, x0, #64
    dc      civac, x1
    adrp    x0, trace_ring
    ldr     x1, [x0]
    add     x1, x1, #64
    str     x1, [x0]
    dc      civac, x0
    dsb     sy
9:  mrs     x1, tpidrro_el0
    mrs     x0, tpidr_el0
    .endm

    .global trace_sync_sp0, trace_sync_spx, trace_serror_sp0, trace_mmu, trace_arm_init, trace_panic
trace_sync_sp0:
    record  1
    b       vec_sync_sp0
trace_sync_spx:
    record  2
    b       vec_sync_spx
trace_serror_sp0:
    record  3
    b       vec_serror_sp0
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
    ldr     x17, [x16]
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
