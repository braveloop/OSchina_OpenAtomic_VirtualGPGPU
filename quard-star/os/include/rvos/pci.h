#ifndef RVOS_PCI_H
#define RVOS_PCI_H

#include <rvos/types.h>

#define PCIE_ECAM_BASE 0x30000000UL
#define PCIE_MMIO_BASE 0x40000000UL
#define PCIE_MMIO_SIZE 0x40000000UL
#define PCIE_MMIO_HIGH_BASE 0x400000000UL
#define PCIE_MMIO_HIGH_SIZE 0x800000000UL
#define PCIE_IRQ_BASE 14
#define PCIE_ECAM_MAP_SIZE 0x00100000UL
#define GPU_VRAM_WINDOW_SIZE (16UL * 1024 * 1024)

#define PCI_CFG_VENDOR_ID   0x00
#define PCI_CFG_DEVICE_ID   0x02
#define PCI_CFG_COMMAND     0x04
#define PCI_CFG_HEADER_TYPE 0x0e
#define PCI_CFG_BAR(n)      (0x10 + (n) * 4)
#define PCI_CFG_INT_PIN     0x3d
#define PCI_INVALID_VENDOR  0xffff

#define PCI_CMD_IO_SPACE   (1 << 0)
#define PCI_CMD_MEM_SPACE  (1 << 1)
#define PCI_CMD_BUS_MASTER (1 << 2)

#define PCI_BAR_SPACE_IO  (1 << 0)
#define PCI_BAR_TYPE_MASK (3 << 1)
#define PCI_BAR_TYPE_64   (2 << 1)
#define PCI_BAR_PREFETCH  (1 << 3)

#define GPGPU_VENDOR_ID 0x1234
#define GPGPU_DEVICE_ID 0x1337
#define GPU_MAX_DEVICES 6U

typedef struct {
    u64 addr;
    u64 size;
    bool is_64;
    bool is_io;
    bool prefetch;
} PciBar;

typedef struct PciDevice {
    u8 bus;
    u8 dev;
    u8 func;
    u16 vendor_id;
    u16 device_id;
    u8 int_pin;
    u32 plic_irq;
    PciBar bar[6];
} PciDevice;

extern PciDevice gpu_pci_devices[GPU_MAX_DEVICES];
extern u32 gpu_pci_device_count;

u32 pci_config_read32(u8 bus, u8 dev, u8 func, u16 off);
u16 pci_config_read16(u8 bus, u8 dev, u8 func, u16 off);
u8 pci_config_read8(u8 bus, u8 dev, u8 func, u16 off);
void pci_config_write32(u8 bus, u8 dev, u8 func, u16 off, u32 value);
void pci_config_write16(u8 bus, u8 dev, u8 func, u16 off, u16 value);

u32 pci_find_devices(u16 vendor, u16 device, PciDevice *out, u32 capacity);
void pci_enable_device(PciDevice *device);
void pci_dump_device(const PciDevice *device);
void gpu_map_kernel_mmio(void);
void gpu_selftest(const PciDevice *device);

#endif
