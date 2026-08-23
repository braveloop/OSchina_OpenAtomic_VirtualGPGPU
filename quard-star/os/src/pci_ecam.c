#include <timeros/pci.h>

static inline volatile void *ecam_addr(u8 bus, u8 dev, u8 func, u16 off)
{
    return (volatile void *)(PCIE_ECAM_BASE
                             + ((u64)bus << 20)
                             + ((u64)dev << 15)
                             + ((u64)func << 12)
                             + (off & 0xfff));
}

u32 pci_config_read32(u8 bus, u8 dev, u8 func, u16 off)
{
    return *(volatile u32 *)ecam_addr(bus, dev, func, off & ~3u);
}

u16 pci_config_read16(u8 bus, u8 dev, u8 func, u16 off)
{
    return *(volatile u16 *)ecam_addr(bus, dev, func, off & ~1u);
}

u8 pci_config_read8(u8 bus, u8 dev, u8 func, u16 off)
{
    return *(volatile u8 *)ecam_addr(bus, dev, func, off);
}

void pci_config_write32(u8 bus, u8 dev, u8 func, u16 off, u32 value)
{
    *(volatile u32 *)ecam_addr(bus, dev, func, off & ~3u) = value;
}

void pci_config_write16(u8 bus, u8 dev, u8 func, u16 off, u16 value)
{
    *(volatile u16 *)ecam_addr(bus, dev, func, off & ~1u) = value;
}
