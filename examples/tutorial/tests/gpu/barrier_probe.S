/* U08: expose thread/warp fields and a second shared barrier generation. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)            /* output VRAM offset */
    lw      a2, 4(a0)            /* per-card/per-round bias */
    lw      a3, 8(a0)            /* number of warps */
    csrrs   t0, mhartid, x0
    andi    t1, t0, 31          /* lane field [4:0] */
    srli    t2, t0, 5           /* grid=1: warp field [12:5] */
    slli    t4, a3, 7           /* spare after all per-thread slots */
    .word   ((29 << 15) | (1 << 12) | (8 << 7) | 0x2b) /* LDS.W s0: zero before any STS */
    slli    t4, t0, 2
    slli    t3, t2, 8
    add     t3, t3, t1
    add     t3, t3, a2
    .word   ((28 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* STS.W */
    .word   0x0000002b         /* generation 0 */
    .word   ((29 << 15) | (1 << 12) | (30 << 7) | 0x2b) /* LDS.W */
    addi    t5, t5, 1
    .word   ((30 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* STS.W */
    bne     t0, x0, .Lspare_done
    addi    t6, x0, 1
    slli    t4, a3, 7
    .word   ((31 << 20) | (29 << 15) | (2 << 12) | 0x2b) /* thread0 writes spare=1 */
.Lspare_done:
    .word   0x0000002b         /* generation 1 */

    addi    t4, t2, -1
    bge     t4, x0, .Lprior_ready
    addi    t4, a3, -1
.Lprior_ready:
    slli    t4, t4, 5
    add     t4, t4, t1
    slli    t4, t4, 2
    .word   ((29 << 15) | (1 << 12) | (30 << 7) | 0x2b) /* LDS.W */
    add     t5, t5, s0         /* stale shared would change output */
    slli    t4, t0, 2
    add     a1, a1, t4
    sw      t5, 0(a1)
    ebreak
