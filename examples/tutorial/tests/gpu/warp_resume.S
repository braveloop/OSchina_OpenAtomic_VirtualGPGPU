/* U34: one Warp parks on Managed LW; its peer and prior SW run once. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* Managed target GPUVA */
    lw      a2, 4(a0)       /* writable output GPUVA */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 5
    andi    t1, t1, 3       /* Warp within CTA */
    andi    t2, t0, 31      /* lane */
    slli    t3, t2, 2
    add     t4, a2, t3
    bne     t1, x0, .Lpeer
    addi    t5, x0, 1
    sw      t5, 0(t4)       /* committed before the fault */
    add     t6, a1, t3
    lw      t5, 0(t6)       /* all lanes fault together */
    sw      t5, 256(t4)
    ebreak
.Lpeer:
    addi    t5, x0, 85
    sw      t5, 128(t4)     /* must run while Warp 0 waits */
    ebreak
