/* SPDX-License-Identifier: MIT
 *
 * EL1 probe for the MT6893 (Retroid Pocket 4 Pro). Started from Linux with kexec, MMU off.
 * Records what EL1 may do under the vendor hypervisor, then resets through the watchdog block.
 * Log: three copies, because DRAM can lose bits over the reset. read_probe.py decodes it.
 * Entry: u64 id | state << 32 (1 = started, 2 = finished), u64 value, u64 ESR_EL1 (0 = no exception). */
#define LOG_PA    0x2000e0000   /* spare tail of the reserved, unmapped ramoops megabyte */
#define COPY_SIZE 0x4000
#define WDT_PA    0x10007000
#define MAGIC     0x31424f5250314c45  /* "EL1PROB1" */

.macro store3 reg, off
    str     \reg, [x20, #\off]
    str     \reg, [x21, #\off]
    str     \reg, [x22, #\off]
.endm
.macro begin id
    mov     x24, #\id
    movk    x24, #1, lsl #32
    store3  x24, 0
    dsb     sy
    mov     x25, #0
    mov     x26, #0
.endm
.macro finish
    isb
    mov     w24, w24
    orr     x24, x24, #(2 << 32)
    store3  x25, 8
    store3  x26, 16
    dsb     sy
    store3  x24, 0
    dsb     sy
    add     x20, x20, #24
    add     x21, x21, #24
    add     x22, x22, #24
.endm
.macro sysreg id, name
    begin   \id
    mrs     x25, \name
    finish
.endm
.macro call id, conduit, fid
    begin   \id
    ldr     x0, =\fid
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    \conduit #0
    mov     x25, x0
    finish
.endm

    .section .text, "ax"
    .global _start
_start:
    b       entry
    .long   0
    .quad   0                       /* text_offset */
    .quad   _end - _start           /* image_size */
    .quad   0xa                     /* little endian, 4 KiB kernel pages, load anywhere */
    .quad   0, 0, 0
    .ascii  "ARM\x64"
    .long   0

entry:
    msr     daifset, #0xf
    /* Watchdog first: 20 s, plain reset, no bark, restart without the power key. */
    ldr     x19, =WDT_PA
    ldr     w0, =((20 * 64) << 5 | 8)
    str     w0, [x19, #0x04]
    ldr     w0, =0x1971
    str     w0, [x19, #0x08]
    ldr     w0, =0x22000035
    str     w0, [x19, #0x00]
    dsb     sy

    ldr     x20, =LOG_PA
    add     x21, x20, #COPY_SIZE
    add     x22, x21, #COPY_SIZE
    mov     x0, x20
    mov     x1, #(3 * COPY_SIZE / 8)
1:  str     xzr, [x0], #8
    subs    x1, x1, #1
    b.ne    1b
    ldr     x0, =MAGIC
    store3  x0, 0
    dsb     sy
    add     x20, x20, #24
    add     x21, x21, #24
    add     x22, x22, #24
    adr     x0, vectors
    msr     vbar_el1, x0
    isb

    sysreg  1,  CurrentEL
    sysreg  2,  MIDR_EL1
    sysreg  3,  MPIDR_EL1
    sysreg  4,  REVIDR_EL1
    sysreg  5,  AIDR_EL1
    sysreg  6,  CTR_EL0
    sysreg  7,  ID_AA64PFR0_EL1
    sysreg  8,  ID_AA64PFR1_EL1
    sysreg  9,  ID_AA64MMFR0_EL1
    sysreg  10, ID_AA64MMFR1_EL1
    sysreg  11, ID_AA64MMFR2_EL1
    sysreg  12, ID_AA64ISAR0_EL1
    sysreg  13, ID_AA64ISAR1_EL1
    sysreg  14, ID_AA64DFR0_EL1
    sysreg  15, SCTLR_EL1
    sysreg  16, CNTFRQ_EL0
    sysreg  17, CNTVCT_EL0
    sysreg  18, CNTPCT_EL0
    sysreg  19, CNTP_CTL_EL0
    sysreg  20, S3_0_C12_C12_5      /* ICC_SRE_EL1 */
    sysreg  21, S3_0_C12_C12_7      /* ICC_IGRPEN1_EL1 */
    sysreg  22, S3_0_C4_C6_0        /* ICC_PMR_EL1 */
    sysreg  23, PMCR_EL0
    begin   30                      /* address where kexec placed this program */
    adr     x25, _start
    finish
    call    40, smc, 0x84000000     /* PSCI_VERSION */
    call    41, smc, 0x8400000a     /* PSCI_FEATURES(0) */
    call    42, hvc, 0x84000000
    call    43, hvc, 0xc1000005     /* a call that the vma2 kernel makes */
    begin   44                      /* WFE must return: the event stream or an event wakes it */
    sevl
    wfe
    finish
    /* Implementation-defined registers last: a trap to EL3 could be fatal. */
    sysreg  50, S3_4_C15_C0_4       /* Apple */
    sysreg  51, S3_0_C15_C4_0       /* Apple HID4 */
    sysreg  52, S3_0_C15_C0_0       /* Apple HID0 */
    sysreg  53, ACTLR_EL1
    sysreg  54, S3_0_C12_C8_3       /* ICC_BPR0_EL1: interrupt group 0 belongs to EL3 when SCR_EL3.FIQ is set */
    begin   99
    finish

reset:
    ldr     w0, =0x22000034
    str     w0, [x19, #0x00]
    ldr     w0, =0x1209
    str     w0, [x19, #0x14]
    dsb     sy
2:  wfe
    b       2b

skip:                               /* synchronous exception: note it, skip the instruction */
    mrs     x26, esr_el1
    mrs     x27, elr_el1
    /* HVC and SMC return after the instruction. Everything recorded here faulted on it. */
    add     x27, x27, #4
    msr     elr_el1, x27
    mov     x25, #0
    eret

    .balign 2048
vectors:
    .rept 16
    .balign 128
    b       skip
    .endr
    .balign 128
    .ltorg
    .balign 4096
_end:
