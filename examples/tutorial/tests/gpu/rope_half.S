/* Half-split RoPE, q[2][4] and k[4], with precomputed sin/cos[2]. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* q input */
    lw      a2, 4(a0)       /* k input */
    lw      a3, 8(a0)       /* sin for position */
    lw      a4, 12(a0)      /* cos for position */
    lw      a5, 16(a0)      /* q output */
    lw      a6, 20(a0)      /* k output */
    csrrs   t0, mhartid, x0
    addi    t4, x0, 4
    bgeu    t0, t4, .Ldone
    andi    t1, t0, 1
    slli    t2, t1, 2
    add     t3, a3, t2
    flw     f1, 0(t3)
    add     t3, a4, t2
    flw     f2, 0(t3)
    srli    t2, t0, 1
    slli    t2, t2, 4       /* four FP32 words per query head */
    slli    t5, t1, 2
    add     t2, t2, t5
    add     t3, a1, t2
    flw     f3, 0(t3)
    flw     f4, 8(t3)
    fmul.s  f5, f3, f2, rne
    fmul.s  f6, f4, f1, rne
    fsub.s  f5, f5, f6, rne
    fmul.s  f6, f4, f2, rne
    fmul.s  f7, f3, f1, rne
    fadd.s  f6, f6, f7, rne
    add     t3, a5, t2
    fsw     f5, 0(t3)
    fsw     f6, 8(t3)
    addi    t4, x0, 2
    bgeu    t0, t4, .Ldone
    slli    t2, t0, 2
    add     t3, a2, t2
    flw     f3, 0(t3)
    flw     f4, 8(t3)
    fmul.s  f5, f3, f2, rne
    fmul.s  f6, f4, f1, rne
    fsub.s  f5, f5, f6, rne
    fmul.s  f6, f4, f2, rne
    fmul.s  f7, f3, f1, rne
    fadd.s  f6, f6, f7, rne
    add     t3, a6, t2
    fsw     f5, 0(t3)
    fsw     f6, 8(t3)
.Ldone:
    ebreak
