#include <rvos/os.h>
#include <rvos/pci.h>

extern PageTable kernel_pagetable;

void gpu_map_kernel_device_mmio(const PciDevice *device)
{
    const int bars[] = {0, 2, 4};
    for (int i = 0; i < 3; i++) {
        const PciBar *bar = &device->bar[bars[i]];
        if (!bar->size || bar->is_io)
            continue;
        u64 size = bars[i] == 2 && bar->size > GPU_VRAM_WINDOW_SIZE
                 ? GPU_VRAM_WINDOW_SIZE : bar->size;
        PageTable_map(&kernel_pagetable,
            virt_addr_from_size_t(bar->addr),
            phys_addr_from_size_t(bar->addr),
            size, PTE_R | PTE_W);
    }
    sfence_vma();
}

void gpu_unmap_kernel_device_mmio(const PciDevice *device)
{
    const int bars[] = {0, 2, 4};
    for (int i = 0; i < 3; i++) {
        const PciBar *bar = &device->bar[bars[i]];
        if (!bar->size || bar->is_io)
            continue;
        u64 size = bars[i] == 2 && bar->size > GPU_VRAM_WINDOW_SIZE
                 ? GPU_VRAM_WINDOW_SIZE : bar->size;
        PageTable_unmap_range(&kernel_pagetable, bar->addr, size);
    }
    sfence_vma();
}
