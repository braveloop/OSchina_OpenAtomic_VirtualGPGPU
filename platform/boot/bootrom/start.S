/* SPDX-License-Identifier: GPL-2.0 */
.section .text.entry, "ax"
.global _start
_start:
    csrci mstatus, 8
    csrw mie, zero
    bnez a0, 1f
    la sp, __stack_top
    la a0, ready
    call authenticate
1:
    la t0, ready
2:
    lw t1, 0(t0)
    beqz t1, 2b
    fence r, rw
    fence.i
    csrr a0, mhartid
    li a1, 0x86000000
    li a2, 0
    li t0, 0x80000000
    jr t0
.section .data
.align 3
ready: .word 0
