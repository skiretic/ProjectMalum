/* EL1-only support code, linked into the add-on slot of the kernelcache by el1_only.py.
 * The vendor hypervisor keeps EL2, so nothing below the kernel can answer its HVC calls. */
    .text
    .global el1_hvc, gic_bpr0, gic_igrpen0, ramlog_init, ramlog_tr0, ramlog_td0, ramlog_rr0, ramlog_rd0

/* Answers one HVC. A per-site stub saved x30 at [sp]; [sp, #8] is free. Changes x0 only and keeps the
 * flags, as the EL2 stub does. */
el1_hvc:
    str     x1, [sp, #8]
    mov     w1, #0xc100                 /* Apple CPU service calls: success. The kernel spins otherwise */
    eor     w1, w1, w0, lsr #16
    cbz     w1, 1f
    movz    w1, #0x8400, lsl #16        /* PSCI_VERSION: 1.1 */
    eor     w1, w1, w0
    cbz     w1, 2f
    sub     w1, w1, #8                  /* SYSTEM_OFF and SYSTEM_RESET: firmware */
    lsr     w1, w1, #1
    cbz     w1, 3f
    mov     x0, #-1                     /* not supported. CPU_ON too, until secondaries are brought up */
    b       4f
1:  mov     x0, #0
    b       4f
2:  mov     w0, #1
    movk    w0, #1, lsl #16
    b       4f
3:  smc     #0
4:  ldr     x1, [sp, #8]
    ret

/* ICC_BPR0_EL1 = 0 and ICC_IGRPEN0_EL1 = x8, unless the distributor has two security states (GICD_CTLR.DS = 0).
 * Interrupt group 0 is then the firmware's: with SCR_EL3.FIQ set the access traps to EL3 and never returns.
 * Called as el1_hvc is, and keeps all registers and the flags. */
    .macro  if_group0 reg, value
    str     x1, [sp, #8]
    adrp    x1, g_gicd_va
    ldr     x1, [x1, #:lo12:g_gicd_va]
    ldr     w1, [x1]
    tbz     w1, #6, 1f
    msr     \reg, \value
1:  ldr     x1, [sp, #8]
    ret
    .endm
gic_bpr0:
    if_group0 S3_0_C12_C8_3, xzr
gic_igrpen0:
    if_group0 S3_0_C12_C12_6, x8

/* Serial console in RAM: { u64 magic, u64 bytes written, u64 capacity }, text from +0x40. It does not wrap:
 * the start of a boot is worth more than its end. Mapped as a device through /arm-io/uart0. */
ramlog_td0:
    adrp    x8, g_pl011_base
    ldr     x8, [x8, #:lo12:g_pl011_base]
    cbz     x8, 1f
    ldr     x9, [x8, #8]
    ldr     x10, [x8, #16]
    sub     x10, x10, x9
    cbz     x10, 1f
    add     x10, x8, x9
    strb    w0, [x10, #0x40]
    add     x9, x9, #1
    str     x9, [x8, #8]
    dsb     sy
1:  ret
ramlog_tr0:
    mov     w0, #1
    ret
ramlog_rr0:
ramlog_rd0:
    mov     w0, #0
ramlog_init:
    ret
