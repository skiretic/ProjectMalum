// SPDX-License-Identifier: MIT
//
// For fjcvtzs_load.c: loads every register from a frame, runs one FJCVTZS (or eight of the same, which have the same result), and
// stores every register. sp is the frame's address meanwhile, so that all 31 registers are free; a signal goes below it.
.equ IN_X, 0
.equ OUT_X, 256
.equ IN_Q, 512
.equ OUT_Q, 1024
.equ IN_NZCV, 1536                          // FPSR and FPCR follow
.equ OUT_NZCV, 1560
.equ SAVED, 1584                            // sp, x19 to x30, d8 to d15

.text
.p2align 4
// void fj_run(struct frame *f, const void *stub)
.globl _fj_run
_fj_run:
    add     x9, x0, #SAVED
    mov     x10, sp
    stp     x10, x19, [x9]
    stp     x20, x21, [x9, #16]
    stp     x22, x23, [x9, #32]
    stp     x24, x25, [x9, #48]
    stp     x26, x27, [x9, #64]
    stp     x28, x29, [x9, #80]
    stp     x30, xzr, [x9, #96]
    stp     d8, d9, [x9, #112]
    stp     d10, d11, [x9, #128]
    stp     d12, d13, [x9, #144]
    stp     d14, d15, [x9, #160]
    mov     x16, x1
    mov     sp, x0
.irp n, 0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30
    ldr     q\n, [sp, #(IN_Q + 16 * \n)]
.endr
.irp n, 1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31
    ldr     q\n, [sp, #(IN_Q + 16 * \n)]
.endr
    ldr     x0, [sp, #IN_NZCV]
    ldr     x1, [sp, #(IN_NZCV + 8)]
    ldr     x2, [sp, #(IN_NZCV + 16)]
    msr     nzcv, x0
    msr     fpsr, x1
    msr     fpcr, x2
.irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30
    ldr     x\n, [sp, #(IN_X + 8 * \n)]
.endr
    br      x16                             // the stub loads x16 and x17

Lsave:
.irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30
    str     x\n, [sp, #(OUT_X + 8 * \n)]
.endr
    mrs     x0, nzcv
    mrs     x1, fpsr
    mrs     x2, fpcr
    str     x0, [sp, #OUT_NZCV]
    str     x1, [sp, #(OUT_NZCV + 8)]
    str     x2, [sp, #(OUT_NZCV + 16)]
    msr     fpcr, xzr
.irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    str     q\n, [sp, #(OUT_Q + 16 * \n)]
.endr
    add     x9, sp, #SAVED
    ldp     x10, x19, [x9]
    ldp     x20, x21, [x9, #16]
    ldp     x22, x23, [x9, #32]
    ldp     x24, x25, [x9, #48]
    ldp     x26, x27, [x9, #64]
    ldp     x28, x29, [x9, #80]
    ldr     x30, [x9, #96]
    ldp     d8, d9, [x9, #112]
    ldp     d10, d11, [x9, #128]
    ldp     d12, d13, [x9, #144]
    ldp     d14, d15, [x9, #160]
    mov     sp, x10
    ret

// [Dn][Wd]: 0x1e7e0000 is FJCVTZS W0, D0. As words, so that every assembler takes them.
.macro STUBS count, words
.set insn, 0x1e7e0000
.rept 1024
    ldp     x16, x17, [sp, #(IN_X + 128)]
.rept \count
    .long   insn
.endr
    b       Lsave
.rept \words - \count - 2
    nop
.endr
.set insn, insn + 1
.endr
.endm

.p2align 4
.globl _fj_one, _fj_eight
_fj_one:
    STUBS   1, 4
_fj_eight:
    STUBS   8, 12
