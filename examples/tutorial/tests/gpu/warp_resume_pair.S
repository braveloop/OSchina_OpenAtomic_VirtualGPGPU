/* Focused host fixture: two CTAs, two Warps each, independent output slots.
 * a0 -> {managed_va_cta0, managed_va_cta1, output_va}.  Each Warp 0 writes
 * its mark before the faulting LW; a replay from the kernel start makes it 2.
 */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13      /* CTA identity, not worker index */
    slli    t2, t1, 2
    add     t3, a0, t2
    lw      a1, 0(t3)       /* Managed GPUVA for this CTA */
    lw      a2, 8(a0)       /* Common output GPUVA */
    slli    t2, t1, 9      /* 512 bytes per CTA */
    add     a2, a2, t2
    andi    t2, t0, 31      /* Lane */
    slli    t2, t2, 2
    add     a2, a2, t2
    srli    t3, t0, 5
    andi    t3, t3, 3      /* Warp within CTA */
    bne     t3, x0, .Lpeer
    lw      t4, 0(a2)
    addi    t4, t4, 1
    sw      t4, 0(a2)       /* Must remain 1 across WAITING/RESUME */
    add     a1, a1, t2
    lw      t4, 0(a1)       /* Managed fault: preserve this PC and mask */
    sw      t4, 256(a2)
    ebreak
.Lpeer:
    addi    t4, x0, 85
    sw      t4, 128(a2)     /* Peer can retire while Warp 0 waits */
    ebreak
