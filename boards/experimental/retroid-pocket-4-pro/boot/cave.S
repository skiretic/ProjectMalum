/* SPDX-License-Identifier: MIT
 *
 * EL1-only support code, linked into the add-on slot of the kernelcache by el1_only.py.
 * The vendor hypervisor keeps EL2, so nothing below the kernel can answer its HVC calls. */
#include "ramlog.h"
#include "ram.h"
#define THREAD_PREEMPTION 416           /* the thread's count of disable_preemption, as in lck_ticket_lock */
#define CORES_PA 0x2000fd000            /* cores.h */
    .text
    .global el1_hvc, gic_bpr0, gic_igrpen0, ramlog_init, ramlog_tr0, ramlog_td0, ramlog_rr0, ramlog_rd0, wdt_switch
    .global console_both, screen_test_text, message_unknown, message_name, message_crumb, core_entry
    .global storm_text, storm_panic
    .global ram_holes, ram_steal_panic, ram_clean, sched_choose, sched_check, sched_select, sched_take, sched_idle

/* Answers one HVC. A per-site stub saved x30 at [sp]; [sp, #8] is free. Changes x0 only and keeps the
 * flags, as the EL2 stub does. */
el1_hvc:
    str     x1, [sp, #8]
    mov     w1, #0x7777                 /* a message of the EL1 shim */
    eor     w1, w1, w0, lsr #16
    cbz     w1, 5f
    mov     w1, #0xc100                 /* Apple CPU service calls: success. The kernel spins otherwise */
    eor     w1, w1, w0, lsr #16
    cbz     w1, 1f
    movz    w1, #0x8400, lsl #16        /* PSCI_VERSION: 1.1 */
    eor     w1, w1, w0
    cbz     w1, 2f
    sub     w1, w1, #8                  /* SYSTEM_OFF and SYSTEM_RESET: firmware */
    lsr     w1, w1, #1
    cbz     w1, 3f
    movz    w1, #0xc400, lsl #16
    movk    w1, #3
    eor     w1, w1, w0
    cbz     w1, hvc_core_on             /* secondary.c */
    mov     x0, #-1                     /* not supported */
    b       4f
1:  mov     x0, #0
    b       4f
2:  mov     w0, #1
    movk    w0, #1, lsl #16
    b       4f
3:  mrs     x1, id_aa64pfr0_el1         /* no EL3: QEMU, which answers PSCI by HVC */
    ubfx    x1, x1, #12, #4
    cbz     x1, hvc_firmware
    smc     #0
    b       4f
hvc_firmware:
    hvc     #0
4:  ldr     x1, [sp, #8]
    ret
    .macro  call_c routine, arg0        /* with the caller's x1 to x17 and flags kept, and its x1 to x3 as arguments */
    ldr     x1, [sp, #8]
    stp     x29, x30, [sp, #-176]!
    mov     x29, sp
    stp     x1, x2, [sp, #16]
    stp     x3, x4, [sp, #32]
    stp     x5, x6, [sp, #48]
    stp     x7, x8, [sp, #64]
    stp     x9, x10, [sp, #80]
    stp     x11, x12, [sp, #96]
    stp     x13, x14, [sp, #112]
    stp     x15, x16, [sp, #128]
    mrs     x4, nzcv
    stp     x17, x4, [sp, #144]
    \arg0
    bl      \routine
    ldp     x17, x4, [sp, #144]
    msr     nzcv, x4
    ldp     x15, x16, [sp, #128]
    ldp     x13, x14, [sp, #112]
    ldp     x11, x12, [sp, #96]
    ldp     x9, x10, [sp, #80]
    ldp     x7, x8, [sp, #64]
    ldp     x5, x6, [sp, #48]
    ldp     x3, x4, [sp, #32]
    ldp     x1, x2, [sp, #16]
    ldp     x29, x30, [sp], #176
    .endm
5:  call_c  shim_message, "and w0, w0, #0xffff"
    mov     x0, #-1
    ret
hvc_core_on:
    call_c  core_on, "ldp x0, x1, [sp, #16]"        /* target, entry */
    ret

/* A new core, from the firmware: EL1, MMU and caches off, at the physical address. */
core_entry:
    msr     daifset, #0xf
    mrs     x1, sctlr_el1               /* for the record */
    ldr     x9, =0x30d00800             /* as loader.S's enter_kernel */
    msr     sctlr_el1, x9
    mov     x9, #(3 << 20)
    msr     cpacr_el1, x9
    isb
    movz    x10, #(CORES_PA >> 32), lsl #32
    movk    x10, #((CORES_PA >> 16) & 0xffff), lsl #16
    movk    x10, #(CORES_PA & 0xffff)
    ldr     x20, [x10, #64]             /* CH_ENTRY */
    ldr     x11, [x10, #24]             /* CH_SHIFT */
    mrs     x0, mpidr_el1
    and     x0, x0, #0xffff
    lsr     x0, x0, x11
    add     x9, x0, #1                  /* CORE_STACK_TOP */
    add     x9, x10, x9, lsl #9
    add     x9, x9, #0xa00
    mov     sp, x9
    bl      core_main
    mrs     x9, S3_0_C12_C12_5          /* ICC_SRE_EL1.SRE */
    orr     x9, x9, #1
    msr     S3_0_C12_C12_5, x9
    isb
    mov     x9, #0xf0
    msr     S3_0_C4_C6_0, x9            /* ICC_PMR_EL1 */
    dsb     sy
    ic      iallu
    dsb     sy
    isb
    br      x20
    .ltorg
message_unknown:
    .asciz  "[EL1-SHIM] unknown instruction, pc, pa: "
message_name:
    .asciz  " in "
message_crumb:
    .asciz  "[EL1-SHIM] "
storm_text:                             /* the order of storm() in message.c */
    .asciz  "[EL1-SHIM] interrupt storm. Message, number: \0 core: \0 pending: \0 running priority: \0 mask: \0 timer control: \0 ISR: \0 GICD_CTLR: \0 group: \0 enabled: \0 pending: \0 active: "
storm_panic:
    .asciz  "interrupt storm, see the line before"
    .balign 4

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

/* Serial console in RAM, see ramlog.h. Mapped as a device through /arm-io/uart0. When it is full, the last RL_TAIL
 * bytes become a ring: the start of a boot and its end are both worth keeping. */
ramlog_td0:
    adrp    x8, g_pl011_base
    ldr     x8, [x8, #:lo12:g_pl011_base]
    cbz     x8, 1f
    ldr     x9, [x8, #RL_COUNT]
    add     x11, x9, #1
    ldr     x10, [x8, #RL_SIZE]
    subs    x12, x9, x10
    b.lo    2f
    and     x12, x12, #(RL_TAIL - 1)
    sub     x9, x10, #RL_TAIL
    add     x9, x9, x12
2:  add     x10, x8, x9
    strb    w0, [x10, #RL_TEXT]
    str     x11, [x8, #RL_COUNT]
    dsb     sy
1:  ret
ramlog_tr0:
    mov     w0, #1
    ret
ramlog_rr0:
ramlog_rd0:
    mov     w0, #0
    ret

/* The serial port's init function, called once its registers are mapped: map the watchdog's too. */
ramlog_init:
    stp     x29, x30, [sp, #-32]!
    mov     x29, sp
    str     x19, [sp, #16]
    adrp    x19, g_pl011_base
    ldr     x19, [x19, #:lo12:g_pl011_base]
    cbz     x19, 1f
    ldr     x0, [x19, #RL_WDT_VA]
    cbnz    x0, 1f
    ldr     x0, [x19, #RL_WDT_PA]
    cbz     x0, 1f
    mov     x1, #0x1000
    bl      ml_io_map
    str     x0, [x19, #RL_WDT_VA]
    movz    x0, #(CORES_PA >> 32), lsl #32
    movk    x0, #((CORES_PA >> 16) & 0xffff), lsl #16
    movk    x0, #(CORES_PA & 0xc000)
    mov     x1, #0x4000
    bl      ml_io_map
    add     x0, x0, #(CORES_PA & 0x3000)
    adrp    x1, g_cores_va
    str     x0, [x1, #:lo12:g_cores_va]
    ldr     x0, [x19, #RL_DISP_PA]
    cbz     x0, 1f
    mov     x1, #0x4000
    bl      ml_io_map
    str     x0, [x19, #RL_DISP_VA]
1:  ldr     x19, [sp, #16]
    ldp     x29, x30, [sp], #32
    ret

/* Restart the watchdog, at most once a second and not after RL_LAST, and look whether the display runs. In place of machine_switch_context's PACIBSP,
 * where x3 to x17 are free. Also counts the switches of each core.
 * Thread switches show health better than timer ticks do: ticks go on while a thread spins with preemption off or an
 * interrupt keeps coming back. An idle kernel still switches threads, for its timers. */
wdt_switch:
    mrs     x3, mpidr_el1               /* the core's number is in Aff1 on the MT6893, in Aff0 in QEMU */
    orr     x3, x3, x3, lsr #8
    and     x3, x3, #7
    adrp    x4, core_switches
    add     x4, x4, #:lo12:core_switches
    add     x4, x4, x3, lsl #6
    ldp     x5, x6, [x4]                /* switches, loops timed */
    add     x5, x5, #1
    str     x5, [x4]
    cmp     x6, #8
    b.hs    12f
    /* The core's speed with MMU and caches on: 2048 * 64 additions, each waiting for the one before, about 0.1 ms.
     * The shortest of eight counts, so that a cold cache or a slow start does not. */
    add     x6, x6, #1
    str     x6, [x4, #8]
    mov     x7, #2048
    isb
    mrs     x5, cntvct_el0
11: .rept   64
    add     x8, x8, #1
    .endr
    subs    x7, x7, #1
    b.ne    11b
    isb
    mrs     x6, cntvct_el0
    sub     x6, x6, x5
    ldr     x5, [x4, #16]
    cbz     x5, 13f
    cmp     x6, x5
    b.hs    12f
13: str     x6, [x4, #16]
12: adrp    x3, g_pl011_base
    ldr     x3, [x3, #:lo12:g_pl011_base]
    cbz     x3, 1f
    ldr     x4, [x3, #RL_WDT_VA]
    cbz     x4, 1f
    ldr     x5, [x3, #RL_NEXT]
    mrs     x6, cntvct_el0
    cmp     x6, x5
    b.lo    1f
    mrs     x7, cntfrq_el0
    add     x7, x6, x7
    str     x7, [x3, #RL_NEXT]
    adrp    x5, g_cores_va
    ldr     x5, [x5, #:lo12:g_cores_va]
    cbz     x5, 10f
    adrp    x7, core_switches
    add     x7, x7, #:lo12:core_switches
    mov     w8, #8
9:  ldr     x10, [x7, #16]
    ldr     x9, [x7], #64
    str     x9, [x5, #0x1c0]            /* CORE_RECORD(core)[CR_SWITCHES] */
    str     x10, [x5, #0x1d8]           /* CR_LOOP */
    add     x5, x5, #0x100
    subs    w8, w8, #1
    b.ne    9b
10: ldr     x5, [x3, #RL_LAST]
    cmp     x6, x5
    b.hs    4f
    mov     w7, #0x1971
    str     w7, [x4, #8]                /* WDT_RESTART */
    str     x6, [x3, #RL_KICKED]
    ldr     x7, [x3, #RL_KICKS]
    add     x7, x7, #1
    str     x7, [x3, #RL_KICKS]
4:    ldr     x4, [x3, #RL_DISP_VA]
    cbz     x4, 3f
    add     x7, x4, #0x3000             /* RDMA0: has a frame ended since the last time? */
    ldr     w5, [x7, #4]
    str     wzr, [x7, #4]
    tbz     w5, #2, 5f
    str     x6, [x3, #RL_FRAME_AT]
    ldr     x7, [x3, #RL_FRAMES]
    add     x7, x7, #1
    str     x7, [x3, #RL_FRAMES]
5:  ldr     x7, [x3, #RL_CHECKS]
    add     x7, x7, #1
    str     x7, [x3, #RL_CHECKS]
    add     x7, x4, #0x1000             /* OVL0_2L, layer 0's address */
    ldr     w5, [x7, #0xf40]
    str     x5, [x3, #RL_SCANOUT]
3:  ldr     x7, [x3, #RL_TEST]
    cbnz    x7, 2f
1:  b       wdt_switch_back
/* Deliberate failures (pack.py --test) to prove that the watchdog still ends a broken run. */
2:  ldr     x5, [x3, #RL_TEST_AT]
    cmp     x6, x5
    b.lo    1b
    cmp     x7, #RL_TEST_PANIC
    b.eq    7f
    b.hi    1b                          /* screen.c's */
    mrs     x7, tpidr_el1               /* the harder case: preemption is off, but timer ticks go on */
    ldr     w6, [x7, #THREAD_PREEMPTION]
    add     w6, w6, #1
    str     w6, [x7, #THREAD_PREEMPTION]
    msr     daifclr, #3
6:  mrs     x6, cntvct_el0
    str     x6, [x3, #RL_ALIVE]
    b       6b
7:  adr     x0, 8f
    bl      panic
8:  .asciz  "deliberate panic (pack.py --test)"
screen_test_text:
    .asciz  "deliberate panic in the console (pack.py --test)"
ram_steal_panic:                        /* ram.c */
    .asciz  "ram.c: the kernel's first allocations reach a hole in the memory"
    .balign 8
#define X(from, to) .quad from, to;
ram_holes:
    RAM_HOLES(X)
    .quad   0, 0

/* Before a76_cache.S cleans [x9, x9 + x14) through the kernel's mapping of its memory, for each page that somebody maps uncached:
 * a hole is not mapped there, and has no lines in the caches. x16 = return address. Changes x9 to x15, as the original. */
ram_clean:
    cbz     x14, 3f
    adr     x10, ram_holes
1:  ldp     x11, x12, [x10], #16
    cbz     x12, 2f
    cmp     x9, x11
    ccmp    x9, x12, #2, hs
    b.hs    1b
3:  br      x16
2:  b       a76_clean_rest

/* The kernel sends its console to the serial port or to the screen. In place of the branch from serial_putc_options to
 * its body: first there, then also to the screen, where the video console ignores it until it has one. */
console_both:
    stp     x0, x30, [sp, #-16]!
    bl      serial_putc_body
    ldp     x0, x30, [sp], #16
    b       vcputc_options

/* The scheduler, see sched_big.h. In place of choose_processor's PACIBSP: x0 set, x1 hint, x2 thread, x3 options. */
sched_choose:
    stp     x0, x1, [sp, #-48]!
    stp     x2, x3, [sp, #16]
    str     x30, [sp, #32]
    bl      sched_prefer
    ldr     x30, [sp, #32]
    ldp     x2, x3, [sp, #16]
    ldp     x0, x1, [sp], #48
    hint    #27                         /* PACIBSP */
    b       choose_processor_back

/* csw_check_locked's call of the run queue's check: x0 processor; its thread is in x20. Returns the reason to interrupt it, or 0. */
sched_check:
    stp     x0, x30, [sp, #-16]!
    bl      processor_csw_check
    cbnz    w0, 1f
    ldr     x0, [sp]
    mov     x1, x20
    bl      sched_should_leave          /* 1 is AST_PREEMPT */
1:  ldr     x30, [sp, #8]
    add     sp, sp, #16
    ret

/* In place of thread_select's str w9, [sp, #84]. w8: the thread cannot go on here; w9: it has to find another core; x20: processor;
 * x25: thread; [sp, #88]: the reason's address. Only w8 and w9 are in use here. */
sched_select:
    tbnz    w8, #0, 1f
    ldr     x2, [sp, #88]
    stp     x8, x9, [sp, #-32]!
    str     x30, [sp, #16]
    mov     x0, x20
    mov     x1, x25
    bl      sched_leaves
    ldr     x30, [sp, #16]
    ldp     x8, x9, [sp], #32
    cbz     w0, 1f
    mov     w8, #1
    mov     w9, #1
1:  str     w9, [sp, #84]
    ret

/* thread_select's call that takes a thread from the queue. x19: set; x20: processor. */
sched_take:
    stp     x29, x30, [sp, #-32]!
    bl      clutch_choose_thread
    str     x0, [sp, #16]
    cbz     x0, 1f
    mov     x2, x0
    mov     x0, x19
    mov     x1, x20
    bl      sched_took
1:  ldr     x0, [sp, #16]
    ldp     x29, x30, [sp], #32
    ret

/* thread_select's pset_unlock before it returns the idle thread. x0: lock; x19: set; x20: processor. */
sched_idle:
    stp     x0, x30, [sp, #-16]!
    mov     x0, x19
    mov     x1, x20
    bl      sched_pull
    ldr     x1, [sp]
    str     x0, [sp]
    mov     x0, x1
    bl      pset_unlock
    ldr     x0, [sp]
    cbz     x0, 1f
    bl      cause_ast_check
1:  ldr     x30, [sp, #8]
    add     sp, sp, #16
    ret
