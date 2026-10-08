/* Row-major W[K,N], x[K], optional bias[N], y[N]. One lane owns a column. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* W */
    lw      a2, 4(a0)       /* x */
    lw      a3, 8(a0)       /* bias */
    lw      a4, 12(a0)      /* y */
    lw      a5, 16(a0)      /* K */
    lw      a6, 20(a0)      /* N */
    lw      a7, 24(a0)      /* bias enabled */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    slli    t1, t1, 5
    andi    t2, t0, 31
    add     t1, t1, t2
    bgeu    t1, a6, .Ldone
    slli    t2, t1, 2
    add     a1, a1, t2
    add     a4, a4, t2
    slli    a6, a6, 2       /* bytes between consecutive W rows */
    fmv.w.x f1, x0
    beq     a7, x0, .Lloop
    add     a3, a3, t2
    flw     f1, 0(a3)
.Lloop:
    flw     f2, 0(a1)
    flw     f3, 0(a2)
    fmul.s  f4, f2, f3, rne
    fadd.s  f1, f1, f4, rne
    add     a1, a1, a6
    addi    a2, a2, 4
    addi    a5, a5, -1
    bne     a5, x0, .Lloop
    fsw     f1, 0(a4)
.Ldone:
    ebreak
