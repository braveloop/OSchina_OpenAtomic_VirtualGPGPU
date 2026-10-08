/* Final residual addition, separate from down GEMV. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* down projection */
    lw      a2, 4(a0)       /* residual */
    lw      a3, 8(a0)       /* final output */
    lw      a4, 12(a0)      /* length */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    slli    t1, t1, 5
    andi    t2, t0, 31
    add     t0, t1, t2
    bgeu    t0, a4, .Ldone
    slli    t0, t0, 2
    add     a1, a1, t0
    add     a2, a2, t0
    add     a3, a3, t0
    flw     f1, 0(a1)
    flw     f2, 0(a2)
    fadd.s  f3, f1, f2, rne
    fsw     f3, 0(a3)
.Ldone:
    ebreak
