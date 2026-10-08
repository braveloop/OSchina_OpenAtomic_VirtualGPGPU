#include "tu_contract.h"

int tu_irq_init(const TuPciDevice *cards, u32 count)
{
    (void)cards;
    (void)count;
    /* TODO S03: map PLIC, install S-mode trap, route shared INTx lines. */
    return -1;
}

u64 tu_irq_count(u32 ordinal)
{
    (void)ordinal;
    return 0;
}

u64 tu_irq_shared_count(void)
{
    return 0;
}

void tu_irq_trap(u64 cause)
{
    (void)cause;
    for (;;)
        __asm__ volatile("wfi");
}
