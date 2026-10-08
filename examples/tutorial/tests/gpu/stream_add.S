/* U21: one RV32 image serves both FIFO-dependent and independent streams. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw a1, 0(a0)                /* input A GPUVA */
    lw a2, 4(a0)                /* input B GPUVA */
    lw a3, 8(a0)                /* output GPUVA */
    csrrs t0, mhartid, x0
    andi t0, t0, 31
    slli t0, t0, 2
    add t1, a1, t0
    lw t2, 0(t1)
    add t1, a2, t0
    lw t3, 0(t1)
    add t4, t2, t3
    /* Bounded numerical work keeps a real Job pending across scheduler steps. */
    addi t5, x0, 512
.Lwork:
    addi t4, t4, 1
    addi t4, t4, -1
    addi t5, t5, -1
    bne t5, x0, .Lwork
    add t1, a3, t0
    sw t4, 0(t1)
    ebreak
