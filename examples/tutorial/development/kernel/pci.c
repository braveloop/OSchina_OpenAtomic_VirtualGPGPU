#include "tu_contract.h"

/* TODO S01: scan bus 0 ECAM; size/restore/assign BAR0,2,4; enable MEM.
 * Do not delegate to production pci_find_devices: this is your driver. */
u32 tu_pci_discover(TuPciDevice *out, u32 capacity)
{
    (void)out;
    (void)capacity;
    tu_puts("TU TODO S01 kernel PCI discovery\n");
    return 0;
}
