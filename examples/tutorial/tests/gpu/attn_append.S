/* Copy the next key/value vector into the position selected by the caller. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* new K */
    lw      a2, 4(a0)       /* new V */
    lw      a3, 8(a0)       /* K cache position */
    lw      a4, 12(a0)      /* V cache position */
    lw      a5, 16(a0)      /* head dimension */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    slli    t1, t1, 5
    andi    t2, t0, 31
    add     t0, t1, t2
    bgeu    t0, a5, .Ldone
    slli    t0, t0, 2
    add     a1, a1, t0
    add     a2, a2, t0
    add     a3, a3, t0
    add     a4, a4, t0
    flw     f1, 0(a1)
    flw     f2, 0(a2)
    fsw     f1, 0(a3)
    fsw     f2, 0(a4)
.Ldone:
    ebreak
