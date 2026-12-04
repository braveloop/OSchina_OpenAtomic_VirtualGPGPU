#include <rvos/os.h>
#include <rvos/pci.h>

extern PageTable kernel_pagetable;

void pci_map_kernel_ecam(void)
{
    const PciHostConfig *host = pci_host_config();
    if (!host)
        panic("PCI host absent before MMIO mapping");
    PageTable_map(&kernel_pagetable,
        virt_addr_from_size_t(host->ecam_base),
        phys_addr_from_size_t(host->ecam_base),
        0x100000UL, PTE_R | PTE_W);
    sfence_vma();
}

static PciHostConfig host;
static bool host_ready;

int pci_host_register(const PciHostConfig *config)
{
    if (!config || host_ready || config->bus_first != 0 ||
        config->ecam_size < 0x100000UL || !config->window_count ||
        !config->irq_count)
        return -1;
    host = *config; /* No pointer into the firmware-owned FDT survives. */
    host_ready = true;
    return 0;
}

const PciHostConfig *pci_host_config(void)
{
    return host_ready ? &host : 0;
}

static inline volatile void *ecam_addr(u8 bus, u8 dev, u8 func, u16 off)
{
    if (!host_ready || bus < host.bus_first || bus > host.bus_last ||
        dev >= 32 || func >= 8 || off >= 4096 ||
        ((u64)(bus - host.bus_first) << 20) +
        ((u64)dev << 15) + ((u64)func << 12) + off >= host.ecam_size)
        return 0;
    return (volatile void *)(host.ecam_base +
                             ((u64)(bus - host.bus_first) << 20) +
                             ((u64)dev << 15) + ((u64)func << 12) + off);
}

u32 pci_config_read32(u8 bus, u8 dev, u8 func, u16 off)
{
    volatile void *p = ecam_addr(bus, dev, func, off & ~3u);
    return p ? *(volatile u32 *)p : 0xffffffffU;
}

u16 pci_config_read16(u8 bus, u8 dev, u8 func, u16 off)
{
    volatile void *p = ecam_addr(bus, dev, func, off & ~1u);
    return p ? *(volatile u16 *)p : 0xffffU;
}

u8 pci_config_read8(u8 bus, u8 dev, u8 func, u16 off)
{
    volatile void *p = ecam_addr(bus, dev, func, off);
    return p ? *(volatile u8 *)p : 0xffU;
}

void pci_config_write32(u8 bus, u8 dev, u8 func, u16 off, u32 value)
{
    volatile void *p = ecam_addr(bus, dev, func, off & ~3u);
    if (p) *(volatile u32 *)p = value;
}

void pci_config_write16(u8 bus, u8 dev, u8 func, u16 off, u16 value)
{
    volatile void *p = ecam_addr(bus, dev, func, off & ~1u);
    if (p) *(volatile u16 *)p = value;
}

int pci_host_dma_rid(const PciDevice *device, u32 iommu_phandle, u32 *rid)
{
    if (!host_ready || !device || !rid ||
        iommu_phandle != host.iommu_phandle)
        return -1;
    u32 requester = ((u32)device->bus << 8) |
                    ((u32)device->dev << 3) | device->func;
    requester &= host.iommu_map_mask;
    if (requester < host.iommu_rid_base ||
        requester - host.iommu_rid_base >= host.iommu_length)
        return -1;
    *rid = host.iommu_sid_base + requester - host.iommu_rid_base;
    return 0;
}
