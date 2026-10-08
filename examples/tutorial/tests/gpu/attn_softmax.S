/* Stable softmax: maximum, host-exp-backed VEXP.S, sum, divide. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* scores */
    lw      a2, 4(a0)       /* probabilities */
    lw      a3, 8(a0)       /* max and denominator */
    lw      a4, 12(a0)      /* active positions */
    csrrs   t0, mhartid, x0
    bne     t0, x0, .Ldone
    flw     f1, 0(a1)
    addi    t0, x0, 1
.Lmax:
    bgeu    t0, a4, .Lmax_done
    slli    t1, t0, 2
    add     t1, a1, t1
    flw     f2, 0(t1)
    flt.s   t2, f1, f2
    beq     t2, x0, .Lmax_next
    fmv.x.w t2, f2
    fmv.w.x f1, t2
.Lmax_next:
    addi    t0, t0, 1
    jal     x0, .Lmax
.Lmax_done:
    fsw     f1, 0(a3)
    fmv.w.x f5, x0
    addi    t0, x0, 0
.Lexp:
    bgeu    t0, a4, .Lexp_done
    slli    t1, t0, 2
    add     t2, a1, t1
    flw     f2, 0(t2)
    fsub.s  f3, f2, f1, rne
    .word   ((0x7c << 25) | (3 << 15) | (4 << 7) | 0x53)
    fadd.s  f5, f5, f4, rne
    add     t2, a2, t1
    fsw     f4, 0(t2)
    addi    t0, t0, 1
    jal     x0, .Lexp
.Lexp_done:
    fsw     f5, 4(a3)
    addi    t0, x0, 0
.Lnorm:
    bgeu    t0, a4, .Ldone
    slli    t1, t0, 2
    add     t2, a2, t1
    flw     f4, 0(t2)
    fdiv.s  f4, f4, f5, rne
    fsw     f4, 0(t2)
    addi    t0, t0, 1
    jal     x0, .Lnorm
.Ldone:
    ebreak
