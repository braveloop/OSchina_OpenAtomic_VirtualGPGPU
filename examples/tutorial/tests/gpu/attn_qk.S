/* One lane computes one active cache position for one query head. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* query head */
    lw      a2, 4(a0)       /* K cache head */
    lw      a3, 8(a0)       /* scores */
    lw      a4, 12(a0)      /* head dimension */
    lw      a5, 16(a0)      /* active positions */
    lw      a6, 20(a0)      /* scale FP32 bits */
    csrrs   t0, mhartid, x0
    bgeu    t0, a5, .Ldone
    slli    a7, a4, 2
    add     t1, t0, x0
.Lposition:
    beq     t1, x0, .Lposition_done
    add     a2, a2, a7
    addi    t1, t1, -1
    jal     x0, .Lposition
.Lposition_done:
    add     t2, a1, x0
    add     t3, a2, x0
    add     t4, a4, x0
    fmv.w.x f1, x0
.Ldot:
    flw     f2, 0(t2)
    flw     f3, 0(t3)
    fmul.s  f4, f2, f3, rne
    fadd.s  f1, f1, f4, rne
    addi    t2, t2, 4
    addi    t3, t3, 4
    addi    t4, t4, -1
    bne     t4, x0, .Ldot
    fmv.w.x f2, a6
    fmul.s  f1, f1, f2, rne
    slli    t0, t0, 2
    add     a3, a3, t0
    fsw     f1, 0(a3)
.Ldone:
    ebreak
