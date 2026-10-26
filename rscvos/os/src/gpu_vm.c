#include <rvos/os.h>
#include <rvos/pci.h>
#include <rvos/plic.h>
#include <rvos/iommu.h>

extern PageTable kernel_pagetable;

void gpu_map_kernel_mmio(void)
{
    PageTable_map(&kernel_pagetable,
        virt_addr_from_size_t(RV_IOMMU_BASE),
        phys_addr_from_size_t(RV_IOMMU_BASE),
        RV_IOMMU_PAGE_SIZE, PTE_R | PTE_W);
    PageTable_map(&kernel_pagetable,
        virt_addr_from_size_t(PLIC_BASE),
        phys_addr_from_size_t(PLIC_BASE),
        PLIC_SIZE, PTE_R | PTE_W);

    PageTable_map(&kernel_pagetable,
        virt_addr_from_size_t(PCIE_ECAM_BASE),
        phys_addr_from_size_t(PCIE_ECAM_BASE),
        PCIE_ECAM_MAP_SIZE, PTE_R | PTE_W);

    if (!gpu_pci_device_count) {
        return;
    }

    for (u32 ordinal = 0; ordinal < gpu_pci_device_count; ordinal++) {
        PciDevice *gpu = &gpu_pci_devices[ordinal];

        if (gpu->bar[0].size) {
            PageTable_map(&kernel_pagetable,
                virt_addr_from_size_t(gpu->bar[0].addr),
                phys_addr_from_size_t(gpu->bar[0].addr),
                gpu->bar[0].size, PTE_R | PTE_W);
        }
        if (gpu->bar[2].size) {
            u64 window = gpu->bar[2].size < GPU_VRAM_WINDOW_SIZE
                       ? gpu->bar[2].size : GPU_VRAM_WINDOW_SIZE;
            PageTable_map(&kernel_pagetable,
                virt_addr_from_size_t(gpu->bar[2].addr),
                phys_addr_from_size_t(gpu->bar[2].addr),
                window, PTE_R | PTE_W);
        }
        if (gpu->bar[4].size) {
            PageTable_map(&kernel_pagetable,
                virt_addr_from_size_t(gpu->bar[4].addr),
                phys_addr_from_size_t(gpu->bar[4].addr),
                gpu->bar[4].size, PTE_R | PTE_W);
        }
    }
}
