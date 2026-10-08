/* One lane owns one output dimension for one query head. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* probabilities */
    lw      a2, 4(a0)       /* V cache head */
    lw      a3, 8(a0)       /* output head */
    lw      a4, 12(a0)      /* head dimension */
    lw      a5, 16(a0)      /* active positions */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    slli    t1, t1, 5
    andi    t2, t0, 31
    add     t0, t1, t2
    bgeu    t0, a4, .Ldone
    slli    t1, t0, 2
    add     a2, a2, t1
    add     a3, a3, t1
    slli    a4, a4, 2
    fmv.w.x f1, x0
.Lsum:
    flw     f2, 0(a1)
    flw     f3, 0(a2)
    fmul.s  f4, f2, f3, rne
    fadd.s  f1, f1, f4, rne
    addi    a1, a1, 4
    add     a2, a2, a4
    addi    a5, a5, -1
    bne     a5, x0, .Lsum
    fsw     f1, 0(a3)
.Ldone:
    ebreak
