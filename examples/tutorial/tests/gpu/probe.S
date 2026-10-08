.option norvc
.option norelax
.section .text
.globl _start
_start:
    # a0 points to a u32 output VRAM offset.
    lw a1, 0(a0)
    csrrs t0, mhartid, x0
    addi x0, x0, 123
    addi t1, t0, -7
    xori t1, t1, -85
    sub t1, t1, x0
    slli t2, t0, 31
    srli t2, t2, 31
    add t1, t1, t2
    slli t3, t0, 2
    add t3, a1, t3
    sw t1, 0(t3)
    ebreak
