.section .text
.globl _start
_start:
    lw    a1, 0(a0)
    lw    a2, 4(a0)
    lw    a3, 8(a0)

    csrr  t0, mhartid
    andi  t0, t0, 0x1f
loop:
    bgeu  t0, a3, done
    slli  t1, t0, 2
    add   t2, a1, t1
    add   t3, a2, t1
    lw    t4, 0(t2)
    sw    t4, 0(t3)
    addi  t0, t0, 32
    j     loop
done:
    ebreak
