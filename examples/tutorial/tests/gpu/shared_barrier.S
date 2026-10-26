/* U08: bank0 holds original inputs; bank1 holds second-generation sums.
 * custom-1 opcode 0x2b: funct3 0 BAR, 1 LDS.W, 2 STS.W. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)            /* input VRAM offset */
    lw      a2, 4(a0)            /* output VRAM offset */
    lw      a3, 8(a0)            /* warps in this CTA: 1..4 */
    csrrs   t0, mhartid, x0     /* grid=1: CTA-local thread 0..block-1 */
    andi    t1, t0, 31          /* lane */
    srli    t2, t0, 5           /* warp */
    slli    t4, t0, 2           /* shared[thread] byte offset */
    add     a1, a1, t4
    lw      t3, 0(a1)
    .word   ((28 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* STS.W t3,0(t4) */
    .word   0x0000002b         /* BAR: all original CTA threads */

    addi    t4, t2, -1
    bge     t4, x0, .Lprev_ready
    addi    t4, a3, -1
.Lprev_ready:
    slli    t4, t4, 5
    add     t4, t4, t1
    slli    t4, t4, 2
    .word   ((29 << 15) | (1 << 12) | (30 << 7) | 0x2b) /* LDS.W t5,0(t4) */
    add     t6, t3, t5
    slli    t5, a3, 7           /* bank1 base = warps * 32 * 4 */
    slli    t4, t0, 2
    add     t4, t4, t5
    .word   ((31 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* STS.W t6,0(t4) */
    .word   0x0000002b         /* next barrier generation */

    addi    t4, t2, 1
    blt     t4, a3, .Lnext_ready
    addi    t4, x0, 0
.Lnext_ready:
    slli    t4, t4, 5
    add     t4, t4, t1
    slli    t4, t4, 2
    slli    t5, a3, 7
    add     t4, t4, t5
    .word   ((29 << 15) | (1 << 12) | (30 << 7) | 0x2b) /* LDS.W t5,0(t4) */
    slli    t4, t0, 2
    add     a2, a2, t4
    sw      t5, 0(a2)
    ebreak
