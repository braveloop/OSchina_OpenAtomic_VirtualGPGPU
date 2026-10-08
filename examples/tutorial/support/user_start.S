    .option norvc
    .option norelax
    .section .text.start, "ax", @progbits
    .globl _start
_start:
    /* The kernel supplies the user stack and task slot in a0 for main. */
    call main
    /* EXIT consumes main's signed status in a0 and never returns. */
    mv a1, zero
    mv a2, zero
    li a7, 93
    ecall
1:
    j 1b
