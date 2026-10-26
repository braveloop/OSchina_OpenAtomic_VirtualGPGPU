#include "tu_contract.h"
#include <rvos/os.h>
#include "../../../../shared/riscv_iommu_abi.h"

extern PageTable kernel_pagetable;

static int tu_map_window(u64 base, u64 size)
{
    if (!size || (base & (PAGE_SIZE - 1U)) ||
        (size & (PAGE_SIZE - 1U)) || base > ~0ULL - size)
        return -1;
    PageTable_map(&kernel_pagetable, virt_addr_from_size_t(base),
                  phys_addr_from_size_t(base), size, PTE_R | PTE_W);
    return 0;
}

int tu_mmio_map(const TuPciDevice *devices, u32 count)
{
    if (!devices || !count || count > TU_CARD_COUNT)
        return -1;
    for (u32 i = 0; i < count; ++i) {
        const TuPciDevice *card = &devices[i];

        if (card->bar[0].size != (1U << 20) ||
            card->bar[2].size != TU_VRAM_SIZE ||
            card->bar[4].size != (1U << 16) ||
            tu_map_window(card->bar[0].addr, card->bar[0].size) != 0 ||
            tu_map_window(card->bar[2].addr, TU_MAPPED_VRAM_SIZE) != 0 ||
            tu_map_window(card->bar[4].addr, card->bar[4].size) != 0)
            return -1;
    }
#if TU_STAGE >= 3
    /* S03 sets PCI Bus Master after S02 installs Sv39.  ECAM must remain
     * reachable as supervisor-only CPU MMIO at that later point. */
    if (tu_map_window(PCIE_ECAM_BASE, PCIE_ECAM_MAP_SIZE) != 0)
        return -1;
#endif
#if TU_IOMMU
    if (tu_map_window(RV_IOMMU_BASE, RV_IOMMU_PAGE_SIZE) != 0)
        return -1;
#endif
    return 0;
}
