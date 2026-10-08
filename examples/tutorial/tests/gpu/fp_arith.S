/* U08: three FP32 arithmetic results per lane, with exact raw-bit outputs. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* input A VRAM offset */
    lw      a2, 4(a0)       /* input B VRAM offset */
    lw      a3, 8(a0)       /* FADD result offset */
    lw      a4, 12(a0)      /* FSUB result offset */
    lw      a5, 16(a0)      /* FMUL result offset */
    csrrs   t0, mhartid, x0
    slli    t1, t0, 2
    add     a1, a1, t1
    add     a2, a2, t1
    add     a3, a3, t1
    add     a4, a4, t1
    add     a5, a5, t1
    flw     f1, 0(a1)
    flw     f2, 0(a2)
    fadd.s  f3, f1, f2, rne
    fsub.s  f4, f1, f2, rne
    fmul.s  f5, f1, f2, rne
    fsw     f3, 0(a3)
    fsw     f4, 0(a4)
    fsw     f5, 0(a5)
    ebreak
