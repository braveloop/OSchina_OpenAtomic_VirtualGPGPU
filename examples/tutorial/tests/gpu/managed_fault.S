/* U21: dereference one GPUVA supplied by the argument block. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      t0, 0(a0)
    lw      t1, 0(t0)
    ebreak
