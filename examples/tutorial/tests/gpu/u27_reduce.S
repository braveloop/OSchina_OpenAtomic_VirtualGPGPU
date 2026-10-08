/* U27: 16 CTAs x 32 lanes each reduce one distinct 512-word span. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* input GPUVA: 262144 words / 1 MiB */
    lw      a2, 4(a0)       /* output GPUVA: 512 sums */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13      /* CTA ID: 0..15 */
    slli    t1, t1, 5
    andi    t2, t0, 31      /* CTA-local lane: 0..31 */
    add     t1, t1, t2      /* linear output ID: 0..511 */
    slli    t3, t1, 11      /* 512 input words x 4 bytes */
    add     t3, a1, t3
    addi    t4, x0, 0       /* accumulator */
    addi    t5, x0, 512
.Lreduce:
    lw      t6, 0(t3)
    add     t4, t4, t6
    addi    t3, t3, 4
    addi    t5, t5, -1
    bne     t5, x0, .Lreduce
    slli    t1, t1, 2
    add     t1, a2, t1
    sw      t4, 0(t1)
    ebreak
