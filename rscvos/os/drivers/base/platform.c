#include <rvos/os.h>
#include <rvos/platform.h>
#include <rvos/of.h>

extern PageTable kernel_pagetable;
#define PLATFORM_MAX_DEVICES 128U
static PlatformDevice devices[PLATFORM_MAX_DEVICES];
static unsigned int device_count;

const PlatformId *of_match_device(const PlatformId *matches,
                                  const PlatformDevice *device)
{
    if (!matches || !device)
        return 0;
    for (const PlatformId *id = matches; id->compatible; id++)
        if (of_device_compatible(&device->of_node, id->compatible))
            return id;
    return 0;
}

static int platform_match(const struct device *dev,
                          const struct device_driver *driver)
{
    const PlatformDevice *pdev = (const PlatformDevice *)dev;
    const PlatformDriver *pdrv = (const PlatformDriver *)driver;
    return of_match_device(pdrv->of_match_table, pdev) != 0;
}

static int platform_probe(struct device *dev,
                          const struct device_driver *driver)
{
    return ((const PlatformDriver *)driver)->probe((PlatformDevice *)dev);
}
static const struct bus_type platform_bus = {
    "platform", platform_match, platform_probe
};

int of_platform_populate(void)
{
    if (device_count)
        return -1;
    DeviceNode root;
    if (of_find_node("/", &root))
        return -1;
    int previous = -1;
    DeviceNode node;
    while ((previous = of_next_device(previous, &node)) >= 0) {
        DeviceNode parent;
        if (of_parent(&node, &parent))
            continue;
        /* This fixed board instantiates root children and simple-bus children. */
        if (parent.node != root.node) {
            DeviceNode grandparent;
            if (of_parent(&parent, &grandparent) ||
                grandparent.node != root.node ||
                !of_device_compatible(&parent, "simple-bus"))
                continue;
        }
        if (device_count == PLATFORM_MAX_DEVICES)
            return -2;
        PlatformDevice *pdev = &devices[device_count++];
        pdev->dev.bus = &platform_bus;
        pdev->of_node = node;
        if (device_register(&pdev->dev))
            return -3;
    }
    return device_count ? 0 : -4;
}

int platform_driver_register(const PlatformDriver *driver)
{
    if (!driver || !driver->of_match_table || !driver->probe)
        return -1;
    return driver_register(&driver->driver, &platform_bus);
}

int platform_device_bound_phandle(unsigned int phandle)
{
    for (unsigned int i = 0; i < device_count; i++)
        if (of_phandle(&devices[i].of_node) == phandle)
            return device_is_bound(&devices[i].dev);
    return 0;
}

int platform_bound_count(const char *compatible)
{
    int count = 0;
    for (unsigned int i = 0; i < device_count; i++)
        if (of_device_compatible(&devices[i].of_node, compatible) &&
            device_is_bound(&devices[i].dev))
            count++;
    return count;
}

int platform_probe_error_count(void)
{
    int count = 0;
    for (unsigned int i = 0; i < device_count; i++)
        count += devices[i].dev.probe_error != 0;
    return count;
}

int platform_ioremap(const PlatformDevice *device,
                     unsigned long *base, unsigned long *size)
{
    if (!device || !base || !size)
        return -1;
    const DeviceNode *node = &device->of_node;
    DeviceNode parent;
    unsigned int address_cells, size_cells;
    if (of_parent(node, &parent) ||
        of_get_u32(&parent, "#address-cells", &address_cells) ||
        of_get_u32(&parent, "#size-cells", &size_cells) ||
        address_cells != 2 || size_cells != 2)
        return -1;
    unsigned int reg[4];
    if (of_get_cells(node, "reg", reg, 4) != 4)
        return -1;
    unsigned long phys = ((unsigned long)reg[0] << 32) | reg[1];
    unsigned long bytes = ((unsigned long)reg[2] << 32) | reg[3];
    if (!phys || !bytes || (phys & 0xfffUL) || (bytes & 0xfffUL) ||
        phys + bytes < phys)
        return -1;
    unsigned int dummy;
    if (of_get_cells(&parent, "ranges", &dummy, 0) != 0)
        return -1;
    PageTable_map(&kernel_pagetable,
                  virt_addr_from_size_t(phys),
                  phys_addr_from_size_t(phys), bytes, PTE_R | PTE_W);
    sfence_vma();
    *base = phys;
    *size = bytes;
    return 0;
}

void platform_iounmap(unsigned long base, unsigned long size)
{
    PageTable_unmap_range(&kernel_pagetable, base, size);
    sfence_vma();
}
