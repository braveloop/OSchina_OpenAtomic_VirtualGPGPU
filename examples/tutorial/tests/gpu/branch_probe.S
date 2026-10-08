/* U05: all six RV32 branch comparisons, including signed/unsigned split. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)           /* output VRAM offset */
    lw      a2, 4(a0)           /* per-card/per-round bias */
    csrrs   t0, mhartid, x0
    slli    t1, t0, 2
    add     a1, a1, t1
    addi    t2, x0, 0
    addi    t3, t0, -16

    beq     t0, x0, .Lbeq_hit
    jal     x0, .Lbeq_done
.Lbeq_hit:
    addi    t2, t2, 1
.Lbeq_done:
    bne     t0, x0, .Lbne_hit
    jal     x0, .Lbne_done
.Lbne_hit:
    addi    t2, t2, 2
.Lbne_done:
    blt     t3, x0, .Lblt_hit
    jal     x0, .Lblt_done
.Lblt_hit:
    addi    t2, t2, 4
.Lblt_done:
    bge     t3, x0, .Lbge_hit
    jal     x0, .Lbge_done
.Lbge_hit:
    addi    t2, t2, 8
.Lbge_done:
    addi    t4, x0, 16
    bltu    t3, t4, .Lbltu_hit
    jal     x0, .Lbltu_done
.Lbltu_hit:
    addi    t2, t2, 16
.Lbltu_done:
    bgeu    t3, t4, .Lbgeu_hit
    jal     x0, .Lbgeu_done
.Lbgeu_hit:
    addi    t2, t2, 32
.Lbgeu_done:
    add     t2, t2, a2
    sw      t2, 0(a1)
    ebreak
