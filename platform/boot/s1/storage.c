// SPDX-License-Identifier: GPL-2.0
/* QEMU virt boot storage. Bus numbers 1..6 belong to the GPU ports.
 * Never enable PCI_PNP or probe unrelated NVMe controllers in S1. */
#include <asm/io.h>
#include <blk.h>
#include <dm.h>
#include <dm/device-internal.h>
#include <hang.h>
#include <linux/delay.h>
#include <nvme.h>
#include <pci.h>
#include <time.h>
#include "tgpu_storage.h"
#include <tgpu_bootlog.h>

#define FIRST_RP       3
#define STORAGE_BUS    7
#define STORAGE_RP     (FIRST_RP + STORAGE_BUS - 1)
#define IOMMU_BAR      0x40000000U
#define NVME_BAR       0x40100000U
#define WINDOW_SIZE    0x100000U
#define DDTP           ((void *)(IOMMU_BAR + 0x10))
#define DDTP_BUSY      BIT_ULL(4)
#define DDTP_TWO_LEVEL 3
#define CAP_SV39       BIT_ULL(9)
#define CAP_MSI_FLAT   BIT_ULL(22)
#define SLOT_STATUS    0x1a
#define SLOT_PRESENT   BIT(6)
#define LINK_TIMEOUT_MS 1000

static u64 directory[512] __aligned(4096);
static u64 contexts[64][8] __aligned(4096);
static u64 root[512] __aligned(4096);
static struct udevice *controller;
static bool mapped;
static bool running;

static int wait_link(struct udevice *port)
{
    int cap = dm_pci_find_capability(port, PCI_CAP_ID_EXP);
    u16 flags, status = 0, slot, ctl;
    u32 link;
    ulong start;

    if (!cap || dm_pci_read_config16(port, cap + PCI_EXP_FLAGS, &flags) ||
        ((flags & PCI_EXP_FLAGS_TYPE) >> 4) != PCI_EXP_TYPE_ROOT_PORT ||
        dm_pci_read_config32(port, cap + PCI_EXP_LNKCAP, &link) ||
        dm_pci_read_config16(port, cap + SLOT_STATUS, &slot))
        return -EINVAL;
    if (slot == 0xffff)
        return -EIO;
    tgpu_dbg("PCIE", "RP 00:%02x.0 PCIe cap=%#x LnkCap=%#x SlotSta=%#x",
             STORAGE_RP, cap, link, slot);
    if (!(slot & SLOT_PRESENT)) {
        printf("TGPU PCIe: RP 00:%02x.0 slot empty\n", STORAGE_RP);
        return -ENODEV;
    }

    /* Secondary bus reset reaches the NVMe endpoint, not the GPU ports.
     * virt supplies power and reference clock. It has no physical PHY. */
    if (dm_pci_read_config16(port, PCI_BRIDGE_CONTROL, &ctl) ||
        dm_pci_write_config16(port, PCI_BRIDGE_CONTROL, ctl | PCI_BRIDGE_CTL_BUS_RESET))
        return -EIO;
    mdelay(2);
    if (dm_pci_write_config16(port, PCI_BRIDGE_CONTROL, ctl & ~PCI_BRIDGE_CTL_BUS_RESET))
        return -EIO;
    mdelay(100);
    start = get_timer(0);
    tgpu_dbg("PCIE", "storage bus reset deasserted, polling LnkSta timeout_ms=%u",
             LINK_TIMEOUT_MS);
    do {
        if (dm_pci_read_config16(port, cap + PCI_EXP_LNKSTA, &status) ||
            status == 0xffff)
            return -EIO;
        if (!(status & PCI_EXP_LNKSTA_LT) && (status & PCI_EXP_LNKSTA_NLW) &&
            (status & PCI_EXP_LNKSTA_CLS) &&
            (!(link & PCI_EXP_LNKCAP_DLLLARC) || (status & PCI_EXP_LNKSTA_DLLLA))) {
            printf("TGPU PCIe: RP 00:%02x.0 link ready, LnkSta=%04x speed-code=%u x%u\n",
                   STORAGE_RP, status, status & PCI_EXP_LNKSTA_CLS,
                   (status & PCI_EXP_LNKSTA_NLW) >> PCI_EXP_LNKSTA_NLW_SHIFT);
            return 0;
        }
        mdelay(1);
    } while (get_timer(start) < LINK_TIMEOUT_MS);
    printf("TGPU PCIe: link timeout, LnkSta=%04x\n", status);
    return -ETIMEDOUT;
}

static int enumerate_ports(void)
{
    struct udevice *port;
    for (int bus = 1; bus <= STORAGE_BUS; bus++) {
        u32 buses = (bus << 8) | (bus << 16), value;
        int rc = dm_pci_bus_find_bdf(PCI_BDF(0, FIRST_RP + bus - 1, 0), &port);

        if (rc || device_get_uclass_id(port) != UCLASS_PCI)
            return -ENODEV;
        if (bus == STORAGE_BUS) {
            rc = wait_link(port);
            if (rc)
                return rc;
        }
        /* DM allocates the secondary sequence on probe. The bridge must
         * route configuration requests before its child scan begins. */
        if (dm_pci_write_config32(port, PCI_PRIMARY_BUS, buses) ||
            dm_pci_read_config32(port, PCI_PRIMARY_BUS, &value) ||
            (value & 0xffffff) != buses)
            return -EIO;
        rc = device_probe(port);
        if (rc || dev_seq(port) != bus)
            return rc ? rc : -EINVAL;
        tgpu_dbg("PCIE", "RP 00:%02x.0 bus register=%#x secondary=%u",
                 FIRST_RP + bus - 1, value, bus);
    }

    /* Type 1 non-prefetchable window. Keep the IOMMU on the root side. */
    u32 window = ((NVME_BAR + WINDOW_SIZE - 1) & 0xfff00000) | (NVME_BAR >> 16);
    u32 actual;
    u16 command, enable = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
    if (dm_pci_write_config32(port, PCI_MEMORY_BASE, window) ||
        dm_pci_read_config32(port, PCI_MEMORY_BASE, &actual) || actual != window ||
        dm_pci_write_config16(port, PCI_COMMAND, enable) ||
        dm_pci_read_config16(port, PCI_COMMAND, &command) ||
        (command & enable) != enable)
        return -EIO;
    tgpu_dbg("PCIE", "storage bridge window=%#x command=%#x", actual, command);
    return 0;
}

/* The board reserves two non-overlapping low MMIO windows. Size both
 * halves with decode disabled and check the address before enabling MEM. */
static int map_bar0(struct udevice *dev, u32 addr)
{
    u32 lo, hi;
    u64 size;
    if (dm_pci_write_config16(dev, PCI_COMMAND, 0) ||
        dm_pci_write_config32(dev, PCI_BASE_ADDRESS_0, ~0U) ||
        dm_pci_write_config32(dev, PCI_BASE_ADDRESS_1, ~0U) ||
        dm_pci_read_config32(dev, PCI_BASE_ADDRESS_0, &lo) ||
        dm_pci_read_config32(dev, PCI_BASE_ADDRESS_1, &hi))
        return -EIO;
    size = ~((((u64)hi << 32) | lo) & PCI_BASE_ADDRESS_MEM_MASK) + 1;
    tgpu_dbg("PCIE", "RID=%04x BAR0 sizing mask=%08x:%08x",
             dm_pci_get_bdf(dev) >> 8, hi, lo);
    if ((lo & (PCI_BASE_ADDRESS_SPACE_IO | PCI_BASE_ADDRESS_MEM_TYPE_MASK)) !=
        PCI_BASE_ADDRESS_MEM_TYPE_64 || !size || size > WINDOW_SIZE ||
        (size & (size - 1)) || (addr & (size - 1)))
        return -EINVAL;
    if (dm_pci_write_config32(dev, PCI_BASE_ADDRESS_0, addr) ||
        dm_pci_write_config32(dev, PCI_BASE_ADDRESS_1, 0) ||
        dm_pci_read_config32(dev, PCI_BASE_ADDRESS_0, &lo) ||
        dm_pci_read_config32(dev, PCI_BASE_ADDRESS_1, &hi) ||
        (lo & PCI_BASE_ADDRESS_MEM_MASK) != addr || hi ||
        dm_pci_write_config16(dev, PCI_COMMAND, PCI_COMMAND_MEMORY))
        return -EIO;
    printf("TGPU PCIe: RID=%04x BAR0=%08x bytes=%llu\n",
           dm_pci_get_bdf(dev) >> 8, addr, size);
    return 0;
}

static int set_directory(u64 value)
{
    ulong start = get_timer(0);
    mb();
    writeq(value, DDTP);
    do {
        u64 actual = readq(DDTP);
        if (!(actual & DDTP_BUSY)) {
            tgpu_trace("IOMMU", "DDTP request=%#llx readback=%#llx", value, actual);
            return actual == value ? 0 : -EIO;
        }
    } while (get_timer(start) < 100);
    return -ETIMEDOUT;
}

static int allow_storage_dma(unsigned rid)
{
    u64 cap = readq((void *)IOMMU_BAR);
    u64 *dc = contexts[rid & 63];
    int rc;

    if (rid >= BIT(15) || readq(DDTP) || !(cap & CAP_SV39) || !(cap & CAP_MSI_FLAT))
        return -EINVAL;
    tgpu_dbg("IOMMU", "CAP=%#llx DDT index=%u context=%u", cap, rid >> 6, rid & 63);
    /* Two GiB RAM, U/R/W/A/D, no X. The extended device context occupies
     * eight words. Only the boot endpoint gets a valid directory path. */
    root[2] = (0x80000000UL >> 2) | 0xd7;
    root[3] = (0xc0000000UL >> 2) | 0xd7;
    dc[3] = (8ULL << 60) | ((ulong)root >> 12);
    dc[0] = 1;
    directory[rid >> 6] = ((ulong)contexts >> 2) | 1;
    tgpu_dbg("IOMMU", "Sv39 storage DMA 0x80000000..0xffffffff RW NX");
    mapped = true;
    rc = set_directory(((ulong)directory >> 2) | DDTP_TWO_LEVEL);
    if (!rc)
        printf("TGPU IOMMU: DDT2 active, NVMe RID=%04x only\n", rid);
    return rc;
}

static int stop_storage(void)
{
    int rc = 0;
    u16 command;
    if (running) {
        rc = nvme_shutdown(controller);
        tgpu_dbg("NVME", "controller shutdown returned %d", rc);
        running = false;
    }
    if (controller &&
        (dm_pci_write_config16(controller, PCI_COMMAND, PCI_COMMAND_MEMORY) ||
         dm_pci_read_config16(controller, PCI_COMMAND, &command) ||
         (command & PCI_COMMAND_MASTER)))
        rc = -EIO;
    else if (controller)
        tgpu_dbg("PCIE", "NVMe DMA revoked PCI_COMMAND=%#x", command);
    if (mapped && set_directory(0)) {
        puts("TGPU storage: DDTP did not return to OFF\n");
        rc = -EIO;
    } else if (mapped)
        tgpu_dbg("IOMMU", "storage translation disabled, DDTP readback=0");
    mapped = false;
    return rc;
}

void tgpu_storage_stop(void)
{
    if (stop_storage()) {
        puts("TGPU NVMe: handoff refused, shutdown or DMA revoke failed\n");
        hang();
    }
    puts("TGPU NVMe: shutdown complete, RDY=0 BME=0 DDTP=OFF\n");
}

struct blk_desc *tgpu_storage_start(void)
{
    struct udevice *iommu, *dev, *ns;
    struct blk_desc *disk;
    const char *stage = "IOMMU discovery";
    u32 id, class, nsid;
    int rc = dm_pci_bus_find_bdf(PCI_BDF(0, 1, 0), &iommu);

    if (rc || dm_pci_read_config32(iommu, PCI_VENDOR_ID, &id) || id != 0x00141b36)
        goto fail;
    tgpu_dbg("PCIE", "IOMMU 00:01.0 vendor:device=%04x:%04x", id & 0xffff, id >> 16);
    stage = "root port";
    rc = enumerate_ports();
    if (rc)
        goto fail;
    stage = "NVMe endpoint";
    rc = dm_pci_bus_find_bdf(PCI_BDF(STORAGE_BUS, 0, 0), &dev);
    if (rc || device_get_uclass_id(dev) != UCLASS_NVME ||
        dm_pci_read_config32(dev, PCI_CLASS_REVISION, &class) ||
        (class >> 8) != PCI_CLASS_STORAGE_EXPRESS)
        goto fail;
    tgpu_dbg("PCIE", "NVMe %02x:00.0 class=%06x rev=%02x", STORAGE_BUS,
             class >> 8, class & 0xff);
    stage = "BAR0";
    rc = map_bar0(iommu, IOMMU_BAR);
    if (!rc)
        rc = map_bar0(dev, NVME_BAR);
    if (rc)
        goto fail;
    controller = dev;
    stage = "IOMMU directory";
    rc = allow_storage_dma(dm_pci_get_bdf(dev) >> 8);
    if (rc)
        goto fail;
    /* Probe exactly this endpoint and its namespace. No global NVMe scan. */
    stage = "NVMe queues";
    rc = device_probe(controller);
    if (rc)
        goto fail;
    running = true;
    stage = "namespace";
    rc = blk_get_from_parent(controller, &ns);
    if (rc)
        goto fail;
    rc = nvme_get_namespace_id(ns, &nsid, NULL);
    if (rc || nsid != 1)
        goto fail;
    disk = dev_get_uclass_plat(ns);
    if (!disk || disk->blksz != 512 || !disk->lba)
        goto fail;
    printf("TGPU NVMe: %02x:00.0 ready, NSID=1 blocks=%llu block-size=%lu\n",
           STORAGE_BUS, (u64)disk->lba, (ulong)disk->blksz);
    return disk;

fail:
    printf("TGPU storage: %s failed (%d)\n", stage, rc ? rc : -EINVAL);
    if (stop_storage())
        puts("TGPU storage: cleanup failed\n");
    hang();
}
