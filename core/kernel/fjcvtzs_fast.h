// SPDX-License-Identifier: MIT
//
// The usual FJCVTZS Wd, Dn, for flagm_fast.S: 1 <= |Dn| < 2^31, or +0.0. For these no rounding mode, flush to zero or
// other setting of FPCR matters, the result fits in Wd, and the only exception flag that can be raised is IXC.
//
// In: x5 = Dn. Out: x3 = Wd with zeros above it, x6 = NZCV.Z: 1 if nothing was cut off, else FPSR.IXC is due. Everything else
// (smaller, larger, -0.0, infinity, NaN) branches to \slow with x5 unchanged. Clobbers x0, x7 and the flags. No constant data, and
// no FP register: tests/fjcvtzs_fast_test.S compares it with the instruction itself on an Arm Mac.
// clang-format off: this is assembly
.macro FJCVTZS_USUAL slow
    ubfx    x6, x5, #52, #11
    sub     x6, x6, #1023                   // the exponent
    cmp     x6, #30
    b.hi    1f                              // also if it is negative
    mov     x0, #52
    sub     x0, x0, x6                      // so many bits of the mantissa are behind the point: 22 to 52
    and     x7, x5, #0x000fffffffffffff
    orr     x7, x7, #0x0010000000000000
    lsr     x3, x7, x0
    lsl     x6, x3, x0
    cmp     x6, x7
    cset    x6, eq
    cmp     x5, #0
    cneg    w3, w3, lt
    b       2f
1:
    cbnz    x5, \slow
    mov     x3, #0
    mov     x6, #1
2:
.endm
