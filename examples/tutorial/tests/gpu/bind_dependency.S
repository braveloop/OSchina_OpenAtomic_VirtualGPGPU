/* U26: a bounded real input job, then mapped-data and permission probes. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* output GPUVA */
    lw      a2, 4(a0)       /* newly bound data GPUVA */
    lw      a3, 8(a0)       /* round */
    lw      a4, 12(a0)      /* 0=long, 1=read, 2=illegal write */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13      /* CTA ID */
    andi    t2, t0, 31      /* lane */
    slli    t3, t1, 5
    add     t3, t3, t2      /* CTA * 32 + lane */
    slli    t5, t3, 2
    beq     a4, x0, .Llong
    add     t6, a2, t5
    lw      s0, 0(t6)
    addi    s1, x0, 2
    beq     a4, s1, .Lbad_store
    add     s0, s0, t3
    add     s0, s0, a3
    jal     x0, .Lwrite
.Lbad_store:
    sw      s0, 0(t6)      /* R-only data mapping must fault. */
    ebreak
.Llong:
    add     s0, t2, t1
    add     s0, s0, a3
    addi    s0, s0, 1
    addi    s1, x0, 512
    addi    s2, x0, 0
.Lloop:
    add     s2, s2, s0
    addi    s1, s1, -1
    bne     s1, x0, .Lloop
    add     s0, s2, t3
.Lwrite:
    add     t6, a1, t5
    sw      s0, 0(t6)
    ebreak
