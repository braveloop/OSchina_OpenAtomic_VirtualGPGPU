/* U10: raw FP moves, GPR pending-load RAW/WAW, and one selected operation. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* input A offset */
    lw      a2, 4(a0)       /* input B offset */
    lw      a3, 8(a0)       /* arithmetic result offset */
    lw      a4, 12(a0)      /* FSW raw-move result offset */
    lw      a5, 16(a0)      /* FMV.X.W integer result offset */
    lw      a6, 20(a0)      /* 0=FADD.S, otherwise FMUL.S */
    csrrs   t0, mhartid, x0
    slli    t1, t0, 2
    add     a1, a1, t1
    add     a2, a2, t1
    add     a3, a3, t1
    add     a4, a4, t1
    add     a5, a5, t1
    flw     f1, 0(a1)       /* FP load does not count as integer LW */
    flw     f2, 0(a2)
    lw      t4, 0(a1)       /* integer pending LW */
    fmv.w.x f0, t4          /* RAW: must see the loaded raw bits */
    fsw     f1, 0(a4)       /* FLW preserves NaN payload and signed zero */
    lw      t5, 0(a2)       /* late integer response targets t5 */
    fmv.x.w t5, f0          /* WAW: late response must not overwrite move */
    .word   0x0000002b     /* drain pending LW before observing t5 */
    sw      t5, 0(a5)
    beq     a6, x0, .Ladd
    fmul.s  f3, f1, f2, rne
    jal     x0, .Lstore
.Ladd:
    fadd.s  f3, f1, f2, rne
.Lstore:
    fsw     f3, 0(a3)
    ebreak
