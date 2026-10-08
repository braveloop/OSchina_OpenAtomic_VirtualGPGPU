/* Strict greater-than keeps the first token on an FP32 tie. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* logits */
    lw      a2, 4(a0)       /* output token */
    lw      a3, 8(a0)       /* vocab, bounded by host API */
    csrrs   t0, mhartid, x0
    bne     t0, x0, .Ldone
    flw     f1, 0(a1)
    addi    t1, x0, 1
    addi    t2, x0, 0
.Lloop:
    bgeu    t1, a3, .Lstore
    addi    a1, a1, 4
    flw     f2, 0(a1)
    flt.s   t3, f1, f2
    beq     t3, x0, .Lnext
    fmv.x.w t3, f2
    fmv.w.x f1, t3
    add     t2, t1, x0
.Lnext:
    addi    t1, t1, 1
    jal     x0, .Lloop
.Lstore:
    sw      t2, 0(a2)
.Ldone:
    ebreak
