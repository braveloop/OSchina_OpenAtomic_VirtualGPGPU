/* One 128-thread CTA reduces squared inputs in shared memory. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* x */
    lw      a2, 4(a0)       /* gamma */
    lw      a3, 8(a0)       /* y */
    lw      a4, 12(a0)      /* mean, root, reciprocal */
    lw      a5, 16(a0)      /* length */
    lw      a6, 20(a0)      /* epsilon FP32 bits */
    lw      a7, 24(a0)      /* length FP32 bits */
    csrrs   t0, mhartid, x0
    add     t1, t0, x0
    fmv.w.x f1, x0
.Lsum:
    bgeu    t1, a5, .Lsum_done
    slli    t2, t1, 2
    add     t2, a1, t2
    flw     f2, 0(t2)
    fmul.s  f2, f2, f2, rne
    fadd.s  f1, f1, f2, rne
    addi    t1, t1, 128
    jal     x0, .Lsum
.Lsum_done:
    fmv.x.w t3, f1
    slli    t4, t0, 2
    .word   ((28 << 20) | (29 << 15) | (2 << 12) | 0x2b)
    .word   0x0000002b
    addi    t2, x0, 64
.Lreduce:
    bgeu    t0, t2, .Lskip
    add     t5, t0, t2
    slli    t5, t5, 2
    .word   ((30 << 15) | (1 << 12) | (31 << 7) | 0x2b)
    fmv.w.x f2, t6
    .word   ((29 << 15) | (1 << 12) | (28 << 7) | 0x2b)
    fmv.w.x f1, t3
    fadd.s  f1, f1, f2, rne
    fmv.x.w t3, f1
    .word   ((28 << 20) | (29 << 15) | (2 << 12) | 0x2b)
.Lskip:
    .word   0x0000002b
    srli    t2, t2, 1
    bne     t2, x0, .Lreduce
    addi    t4, x0, 0
    .word   ((29 << 15) | (1 << 12) | (28 << 7) | 0x2b)
    fmv.w.x f1, t3
    fmv.w.x f2, a7
    fdiv.s  f3, f1, f2, rne
    fmv.w.x f4, a6
    fadd.s  f4, f3, f4, rne
    fsqrt.s f5, f4, rne
    lw      t3, 28(a0)      /* FP32 one, supplied as raw bits */
    fmv.w.x f6, t3
    fdiv.s  f6, f6, f5, rne
    bne     t0, x0, .Loutput
    fsw     f3, 0(a4)
    fsw     f5, 4(a4)
    fsw     f6, 8(a4)
.Loutput:
    add     t1, t0, x0
.Lout_loop:
    bgeu    t1, a5, .Ldone
    slli    t2, t1, 2
    add     t5, a1, t2
    flw     f1, 0(t5)
    add     t5, a2, t2
    flw     f2, 0(t5)
    fmul.s  f1, f1, f2, rne
    fmul.s  f1, f1, f6, rne
    add     t5, a3, t2
    fsw     f1, 0(t5)
    addi    t1, t1, 128
    jal     x0, .Lout_loop
.Ldone:
    ebreak
