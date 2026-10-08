#include "tu_contract.h"

/* TODO S02: add supervisor-only Sv39 mappings for BAR0, a bounded BAR2
 * aperture and BAR4 on all discovered cards.  Do not set PTE_U. */
int tu_mmio_map(const TuPciDevice *devices, u32 count)
{
    (void)devices;
    (void)count;
    tu_puts("TU TODO S02 kernel MMIO mapping\n");
    return -1;
}
