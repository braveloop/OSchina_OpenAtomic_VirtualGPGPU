/* U45: one CTA / one Warp, with observed load and dependency transitions. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)
    lw      a2, 4(a0)
    csrrs   t0, mhartid, x0
    slli    t1, t0, 2
    add     a1, a1, t1
    add     a2, a2, t1
    lw      t2, 0(a1)
    addi    t3, t0, 7
    add     t4, t2, t3
    lw      t5, 0(a1)
    add     t6, t4, t5
    sw      t6, 0(a2)
    ebreak
