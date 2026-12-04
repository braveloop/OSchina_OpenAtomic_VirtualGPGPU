#ifndef RVOS_PCI_H
#define RVOS_PCI_H

#include <rvos/types.h>
#include <rvos/device.h>
#include <rvos/pci_platform.h>

#define GPU_VRAM_WINDOW_SIZE (16UL * 1024 * 1024)
#define GPGPU_VENDOR_ID 0x1234
#define GPGPU_DEVICE_ID 0x1337
#define GPU_MAX_DEVICES 6U
#define PCI_MAX_DEVICES 256U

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

typedef struct {
    u64 addr;       /* Translated guest CPU physical address. */
    u64 bus_addr;   /* Address programmed into PCI configuration space. */
    u64 size;
    bool is_64;
    bool is_io;
    bool prefetch;
} PciBar;

struct PciDriver;

typedef struct PciDevice {
    struct device dev_model;
    u8 bus;
    u8 dev;
    u8 func;
    u16 vendor_id;
    u16 device_id;
    u8 int_pin;
    u32 plic_irq;
    PciBar bar[6];
} PciDevice;

typedef struct {
    u16 vendor;
    u16 device;
} PciId;

typedef struct PciDriver {
    struct device_driver driver;
    const PciId *id_table;
    int (*probe)(PciDevice *device, const PciId *id);
} PciDriver;

extern PciDevice *gpu_pci_devices[GPU_MAX_DEVICES];
extern u32 gpu_pci_device_count;

int pci_host_register(const PciHostConfig *config);
int pci_register_ecam_driver(void);
int pci_host_dma_rid(const PciDevice *device, u32 iommu_phandle, u32 *rid);
const PciHostConfig *pci_host_config(void);
u32 pci_config_read32(u8 bus, u8 dev, u8 func, u16 off);
u16 pci_config_read16(u8 bus, u8 dev, u8 func, u16 off);
u8 pci_config_read8(u8 bus, u8 dev, u8 func, u16 off);
void pci_config_write32(u8 bus, u8 dev, u8 func, u16 off, u32 value);
void pci_config_write16(u8 bus, u8 dev, u8 func, u16 off, u16 value);
int pci_host_probe(void);
u32 pci_device_count(void);
int pci_host_scan_complete(void);
int pci_device_probe_error_count(void);
u32 pci_count_matching_devices(const PciDriver *driver);
int pci_register_driver(const PciDriver *driver);
int pci_enable_device_mem(PciDevice *device);
void pci_set_master(PciDevice *device);
void pci_disable_device(PciDevice *device);
void pci_dump_device(const PciDevice *device);
void pci_map_kernel_ecam(void);
void gpu_map_kernel_device_mmio(const PciDevice *device);
void gpu_unmap_kernel_device_mmio(const PciDevice *device);
int gpu_register_pci_driver(void);
int gpu_selftest(const PciDevice *device);

#endif
