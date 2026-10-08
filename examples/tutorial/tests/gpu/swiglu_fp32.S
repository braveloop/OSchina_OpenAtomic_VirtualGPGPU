/* SiLU(gate) * up; neither GEMV nor residual is hidden in this kernel. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* gate */
    lw      a2, 4(a0)       /* up */
    lw      a3, 8(a0)       /* intermediate */
    lw      a4, 12(a0)      /* length */
    lw      a5, 16(a0)      /* FP32 one bits */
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
    fmv.w.x f3, x0
    fsub.s  f3, f3, f1, rne
    .word   ((0x7c << 25) | (3 << 15) | (4 << 7) | 0x53)
    fmv.w.x f5, a5
    fadd.s  f4, f5, f4, rne
    fdiv.s  f1, f1, f4, rne
    fmul.s  f1, f1, f2, rne
    fsw     f1, 0(a3)
.Ldone:
    ebreak
