/* U11: same CTA-local result plus a bounded 64-round cancellation workload. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* input BAR2 offset */
    lw      a2, 4(a0)       /* output BAR2 offset */
    lw      a3, 8(a0)       /* round */
    lw      a4, 12(a0)      /* block threads: 32, 64, 128 */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13      /* CTA ID */
    slli    t2, t0, 19
    srli    t2, t2, 19      /* CTA-local thread ID */

    /* linear = CTA * block + tid, without a multiply extension. */
    slli    t3, t1, 5
    addi    s6, x0, 32
    beq     a4, s6, .Llinear
    slli    t3, t1, 6
    addi    s6, x0, 64
    beq     a4, s6, .Llinear
    slli    t3, t1, 7
.Llinear:
    add     t3, t3, t2
    slli    t3, t3, 2
    add     t6, a1, t3
    lw      s0, 0(t6)       /* I(linear) */

    slli    t4, a4, 3       /* spare = two banks * block * 4 */
    .word   ((29 << 15) | (1 << 12) | (9 << 7) | 0x2b) /* LDS.W s1 */
    slli    t4, t2, 2       /* bank0[tid] */
    .word   ((8 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* STS.W s0 */
    .word   0x0000002b     /* all original CTA participants publish bank0 */

    bne     t2, x0, .Lspare_done
    addi    t6, t1, 1
    slli    t4, a4, 3
    .word   ((31 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* spare=cta+1 */
.Lspare_done:
    addi    s4, t2, -32
    bge     s4, x0, .Lprevious
    add     s4, s4, a4
.Lprevious:
    slli    t4, s4, 2
    .word   ((29 << 15) | (1 << 12) | (30 << 7) | 0x2b) /* LDS.W prev */
    add     s2, s0, t5
    add     s2, s2, t1
    add     s2, s2, a3
    add     s2, s2, s1
    slli    t4, a4, 2       /* bank1 base */
    slli    t6, t2, 2
    add     t4, t4, t6
    .word   ((18 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* bank1[tid] */
    .word   0x0000002b     /* all bank1 values become visible */

    addi    s4, t2, 32
    blt     s4, a4, .Lnext
    sub     s4, s4, a4
.Lnext:
    slli    t4, s4, 2
    slli    t6, a4, 2
    add     t4, t4, t6
    .word   ((29 << 15) | (1 << 12) | (30 << 7) | 0x2b) /* bank1[next] */
    add     s2, s2, t5
    add     s3, t2, t1
    add     s3, s3, a3
    addi    s3, s3, 1       /* acc increment: tid + cta + round + 1 */
    addi    s4, x0, 64
.Lbounded:
    add     s2, s2, s3
    addi    s4, s4, -1
    bne     s4, x0, .Lbounded
    add     t6, a2, t3
    sw      s2, 0(t6)
    ebreak
