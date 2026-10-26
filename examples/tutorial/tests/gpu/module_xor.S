/* U29: distinct RV32 image using XORI, within this SIMT ISA subset. */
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
    xori t4, t4, 0x5a5
    add t1, a3, t0
    sw t4, 0(t1)
    ebreak
