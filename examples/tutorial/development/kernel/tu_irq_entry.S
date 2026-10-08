.section .text
.align 2
.global tu_irq_entry
tu_irq_entry:
    /* TODO S03: save all live GPRs, call tu_irq_trap, restore, sret. */
1:  wfi
    j 1b
