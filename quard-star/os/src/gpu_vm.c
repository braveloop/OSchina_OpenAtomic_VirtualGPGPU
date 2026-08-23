#include <timeros/os.h>
#include <timeros/pci.h>
#include <timeros/plic.h>

extern PageTable kernel_pagetable;

void gpu_map_kernel_mmio(void)
{
    PageTable_map(&kernel_pagetable,
        virt_addr_from_size_t(PLIC_BASE),
        phys_addr_from_size_t(PLIC_BASE),
        PLIC_SIZE, PTE_R | PTE_W);

    PageTable_map(&kernel_pagetable,
        virt_addr_from_size_t(PCIE_ECAM_BASE),
        phys_addr_from_size_t(PCIE_ECAM_BASE),
        PCIE_ECAM_MAP_SIZE, PTE_R | PTE_W);

    if (!g_gpu_found) {
        return;
    }

    if (g_gpu.bar[0].size) {
        PageTable_map(&kernel_pagetable,
            virt_addr_from_size_t(g_gpu.bar[0].addr),
            phys_addr_from_size_t(g_gpu.bar[0].addr),
            g_gpu.bar[0].size, PTE_R | PTE_W);
    }

    if (g_gpu.bar[2].size) {
        u64 window = g_gpu.bar[2].size < GPU_VRAM_WINDOW_SIZE
                   ? g_gpu.bar[2].size : GPU_VRAM_WINDOW_SIZE;
        PageTable_map(&kernel_pagetable,
            virt_addr_from_size_t(g_gpu.bar[2].addr),
            phys_addr_from_size_t(g_gpu.bar[2].addr),
            window, PTE_R | PTE_W);
    }

    if (g_gpu.bar[4].size) {
        PageTable_map(&kernel_pagetable,
            virt_addr_from_size_t(g_gpu.bar[4].addr),
            phys_addr_from_size_t(g_gpu.bar[4].addr),
            g_gpu.bar[4].size, PTE_R | PTE_W);
    }
}
