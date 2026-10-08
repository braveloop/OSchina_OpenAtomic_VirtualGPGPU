/* 8-token, 8-component private embedding; one lane writes one component. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* embedding table */
    lw      a2, 4(a0)       /* token ID */
    lw      a3, 8(a0)       /* output */
    csrrs   t0, mhartid, x0
    addi    t3, x0, 8
    bgeu    t0, t3, .Ldone
    slli    t1, a2, 5
    slli    t2, t0, 2
    add     t1, t1, t2
    add     t1, a1, t1
    flw     f1, 0(t1)
    add     t2, a3, t2
    fsw     f1, 0(t2)
.Ldone:
    ebreak
