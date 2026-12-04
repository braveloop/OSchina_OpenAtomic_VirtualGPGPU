#include <rvos/platform.h>
#include <rvos/of.h>
#include <rvos/pci.h>

#define PCI_OF_SPACE_IO 1U
#define PCI_OF_SPACE_MEM32 2U
#define PCI_OF_SPACE_MEM64 3U

static unsigned long cells64(const unsigned int *p)
{
    return ((unsigned long)p[0] << 32) | p[1];
}

static int parse_host(const PlatformDevice *device, PciHostConfig *host)
{
    DeviceNode parent;
    unsigned int address_cells, size_cells, interrupt_cells;
    unsigned int reg[4], buses[2], ranges[PCI_HOST_WINDOWS * 7];
    unsigned int mask[4], irq_map[PCI_HOST_IRQ_ROUTES * 6];
    if (of_parent(&device->of_node, &parent) ||
        of_get_u32(&parent, "#address-cells", &address_cells) ||
        of_get_u32(&parent, "#size-cells", &size_cells) ||
        address_cells != 2 || size_cells != 2 ||
        of_get_cells(&parent, "ranges", 0, 0) != 0 ||
        of_get_u32(&device->of_node, "#address-cells", &address_cells) ||
        of_get_u32(&device->of_node, "#size-cells", &size_cells) ||
        of_get_u32(&device->of_node, "#interrupt-cells", &interrupt_cells) ||
        address_cells != 3 || size_cells != 2 || interrupt_cells != 1)
        return -2;
    if (of_get_cells(&device->of_node, "reg", reg, 4) != 4)
        return -3;
    host->ecam_base = cells64(reg);
    host->ecam_size = cells64(reg + 2);
    if (!host->ecam_base || host->ecam_size < 0x100000UL)
        return -3;
    if (of_get_cells(&device->of_node, "bus-range", buses, 2) != 2)
        return -4;
    host->bus_first = buses[0];
    host->bus_last = buses[1];
    if (host->bus_first != 0 || host->bus_last > 255 ||
        host->bus_first > host->bus_last ||
        ((unsigned long)host->bus_last + 1) * 0x100000UL > host->ecam_size)
        return -4;

    int count = of_get_cells(&device->of_node, "ranges", ranges,
                             PCI_HOST_WINDOWS * 7);
    if (count <= 0 || count % 7)
        return -5;
    for (int i = 0; i < count; i += 7) {
        unsigned int flags = ranges[i];
        unsigned int space = (flags >> 24) & 3;
        if ((space != PCI_OF_SPACE_IO && space != PCI_OF_SPACE_MEM32 &&
             space != PCI_OF_SPACE_MEM64) || (flags & 0x00ffffffU))
            return -5;
        PciWindow *window = &host->windows[host->window_count++];
        window->space = space;
        window->prefetch = (flags & 0x40000000U) != 0;
        window->bus_base = cells64(ranges + i + 1);
        window->cpu_base = cells64(ranges + i + 3);
        window->size = cells64(ranges + i + 5);
        if (!window->size ||
            window->bus_base + window->size < window->bus_base ||
            window->cpu_base + window->size < window->cpu_base)
            return -5;
    }

    if (of_get_cells(&device->of_node, "interrupt-map-mask", mask, 4) != 4 ||
        mask[1] || mask[2])
        return -6;
    host->irq_mask_address = mask[0];
    host->irq_mask_pin = mask[3];
    count = of_get_cells(&device->of_node, "interrupt-map", irq_map,
                         PCI_HOST_IRQ_ROUTES * 6);
    if (count <= 0 || count % 6)
        return -6;
    unsigned int parent_phandle;
    if (of_get_u32(&device->of_node, "interrupt-parent", &parent_phandle))
        return -6;
    for (int i = 0; i < count; i += 6) {
        DeviceNode controller;
        unsigned int icells, acells;
        if (irq_map[i + 1] || irq_map[i + 2] ||
            irq_map[i + 4] != parent_phandle ||
            of_find_phandle(&device->of_node, irq_map[i + 4], &controller) ||
            !of_device_compatible(&controller, "riscv,plic0") ||
            of_get_u32(&controller, "#interrupt-cells", &icells) ||
            of_get_u32(&controller, "#address-cells", &acells) ||
            icells != 1 || acells != 0)
            return -6;
        PciIrqRoute *route = &host->irqs[host->irq_count++];
        route->child_address = irq_map[i];
        route->pin = irq_map[i + 3];
        route->irq = irq_map[i + 5];
        if (!route->irq || route->irq >= 127)
            return -6;
    }
    host->irq_controller = parent_phandle;

    unsigned int iommu_map[4], iommu_cells;
    if (of_get_cells(&device->of_node, "iommu-map", iommu_map, 4) != 4)
        return -7;
    DeviceNode supplier;
    if (of_find_phandle(&device->of_node, iommu_map[1], &supplier) ||
        !of_device_compatible(&supplier, "riscv,iommu") ||
        of_get_u32(&supplier, "#iommu-cells", &iommu_cells) ||
        iommu_cells != 1 || !iommu_map[3] ||
        iommu_map[0] >= 0x10000U ||
        iommu_map[2] >= 0x10000U ||
        iommu_map[3] > 0x10000U - iommu_map[0] ||
        iommu_map[3] > 0x10000U - iommu_map[2])
        return -7;
    host->iommu_rid_base = iommu_map[0];
    host->iommu_phandle = iommu_map[1];
    host->iommu_sid_base = iommu_map[2];
    host->iommu_length = iommu_map[3];
    host->iommu_map_mask = 0xffffU;
    unsigned int iommu_mask;
    if (of_get_u32(&device->of_node, "iommu-map-mask", &iommu_mask) == 0)
        host->iommu_map_mask = iommu_mask;
    return 0;
}

static int ecam_probe(const PlatformDevice *device)
{
    PciHostConfig host = {0};
    int ret = parse_host(device, &host);
    if (ret || !platform_device_bound_phandle(host.irq_controller) ||
        !platform_device_bound_phandle(host.iommu_phandle))
        return ret ? ret : -8;
    ret = pci_host_register(&host);
    if (ret)
        return ret;
    pci_map_kernel_ecam();
    ret = pci_host_probe();
    return ret < 0 ? ret : 0;
}

int pci_register_ecam_driver(void)
{
    static const PlatformId ids[] = {
        {"pci-host-ecam-generic"}, {0}
    };
    static const PlatformDriver driver = {{"pci-host-ecam"}, ids, ecam_probe};
    return platform_driver_register(&driver);
}
