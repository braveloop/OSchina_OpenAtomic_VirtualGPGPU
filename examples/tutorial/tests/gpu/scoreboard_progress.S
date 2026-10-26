/* U09 P2: warp0 waits for a load while other warps issue independent ALU. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)            /* input VRAM offset: prologue LW 1 */
    lw      a2, 4(a0)            /* output VRAM offset: prologue LW 2 */
    csrrs   t0, mhartid, x0
    slli    a3, t0, 2
    add     a1, a1, a3
    add     a2, a2, a3
    srli    t2, t0, 5           /* grid=1: warp index */
    beq     t2, x0, .Lload
    addi    t4, x0, 32
.Lindependent:
    addi    t5, t5, 1           /* 32 iterations unrelated to LW destination */
    addi    t4, t4, -1
    bne     t4, x0, .Lindependent
.Lload:
    lw      t1, 0(a1)            /* body LW 1: x */
    add     t3, t1, t0          /* RAW, warp0 blocks immediately */
    addi    t3, t3, 3
    sw      t3, 0(a2)           /* x + tid + 3 */
    ebreak
