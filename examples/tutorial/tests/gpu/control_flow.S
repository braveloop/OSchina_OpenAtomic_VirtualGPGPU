/* U07: two forward joins, per-lane loop counts, and an early lane-0 exit. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)           /* input VRAM offset */
    lw      a2, 4(a0)           /* output VRAM offset */
    csrrs   t0, mhartid, x0
    slli    t1, t0, 2
    add     a1, a1, t1
    add     a2, a2, t1
    lw      t2, 0(a1)

    andi    t3, t0, 1
    beq     t3, x0, .Leven
    addi    t2, t2, 11
    jal     x0, .Lparity_join
.Leven:
    addi    t2, t2, 3
    andi    t3, t0, 3
    beq     t3, x0, .Lmultiple_four
    addi    t2, t2, 5
    jal     x0, .Lnested_join
.Lmultiple_four:
    addi    t2, t2, 7
.Lnested_join:
.Lparity_join:
    andi    t3, t0, 3
    addi    t3, t3, 1
.Lloop:
    addi    t2, t2, 2
    addi    t3, t3, -1
    bne     t3, x0, .Lloop
    sw      t2, 0(a2)
    bne     t0, x0, .Lcontinue
    ebreak                      /* lane 0 exits while peers remain active */
.Lcontinue:
    addi    t2, t2, 1
    sw      t2, 0(a2)
    ebreak
