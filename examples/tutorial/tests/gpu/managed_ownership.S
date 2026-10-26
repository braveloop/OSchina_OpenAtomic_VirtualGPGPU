/* U23: Managed LW faults, then the same Warp writes migrated ownership. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)
    lw      a2, 4(a0)
    csrrs   t0, mhartid, x0
    srli    t1, t0, 5
    andi    t2, t0, 31
    slli    t3, t2, 2
    add     t4, a2, t3
    bne     t1, x0, .Lpeer
    addi    t5, x0, 1
    sw      t5, 0(t4)
    add     t6, a1, t3
    lw      t5, 0(t6)
    addi    t5, t5, 1
    sw      t5, 0(t6)
    sw      t5, 256(t4)
    ebreak
.Lpeer:
    addi    t5, x0, 85
    sw      t5, 128(t4)
    ebreak
