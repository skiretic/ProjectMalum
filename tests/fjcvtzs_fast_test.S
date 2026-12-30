#include "fjcvtzs_fast.h"
.text
.globl _usual
.p2align 2
_usual:
    mov     x8, x1
    mov     x5, x0
    FJCVTZS_USUAL Lslow
    stp     x3, x6, [x8]
    str     x5, [x8, #16]
    mov     x0, #1
    ret
Lslow:
    str     x5, [x8, #16]
    mov     x0, #0
    ret
