.option norvc
.option norelax
.section .text
.globl _start
_start:
    # a0 is the VRAM offset of {a,b,c}, each a u32 VRAM offset.
    lw a1, 0(a0)
    lw a2, 4(a0)
    lw a3, 8(a0)
    csrrs t0, mhartid, x0
    andi t0, t0, 31
    slli t1, t0, 2
    add t2, a1, t1
    lw t3, 0(t2)
    add t4, a2, t1
    lw t5, 0(t4)
    add t6, t3, t5
    add t2, a3, t1
    sw t6, 0(t2)
    ebreak
