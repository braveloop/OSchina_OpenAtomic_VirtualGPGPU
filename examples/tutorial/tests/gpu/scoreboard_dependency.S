/* U07 P1: six body LW per lane, RAW/WAW/capacity and BAR/EBREAK drain. */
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

    lw      t1, 0(a1)            /* body LW 1: x */
    addi    t2, t0, 7           /* independent ALU can issue */
    add     t3, t1, t2          /* RAW on t1 */
    lw      t4, 0(a1)            /* body LW 2: x */
    addi    t4, x0, 11          /* WAW: must wait for t4 response */
    lw      x0, 0(a1)            /* body LW 3: response but no GPR dependency */
    lw      t5, 0(a1)            /* body LW 4: pending capacity, not RAW */
    addi    t5, t5, 1           /* RAW on t5 */
    add     t6, t3, t4
    add     t6, t6, t5          /* 2*x + tid + 19 */
    sw      t6, 0(a2)

    lw      a4, 0(a1)            /* body LW 5: BAR must drain this response */
    .word   0x0000002b         /* one same-site CTA barrier */
    lw      x0, 0(a1)            /* body LW 6: EBREAK must drain this response */
    ebreak
