/* U24: separate CTA output slots, five distinct GPU virtual pages. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* A GPUVA */
    lw      a2, 4(a0)       /* B GPUVA */
    lw      a3, 8(a0)       /* C GPUVA */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13      /* CTA index */
    andi    t2, t0, 31      /* lane in this 32-thread CTA */
    slli    t1, t1, 5
    add     t2, t2, t1      /* distinct 0..63 output positions */
    slli    t2, t2, 2
    add     t3, a1, t2
    lw      t4, 0(t3)
    add     t3, a2, t2
    lw      t5, 0(t3)
    add     t4, t4, t5
    add     t3, a3, t2
    sw      t4, 0(t3)
    ebreak
