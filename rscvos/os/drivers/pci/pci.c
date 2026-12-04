#include <rvos/os.h>
#include <rvos/pci.h>

static PciDevice devices[PCI_MAX_DEVICES];
static u32 device_count;
static int scan_complete;
static u64 next_address[PCI_HOST_WINDOWS];
static const struct bus_type pci_bus;

static u64 align_up_u64(u64 value, u64 alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

static int probe_bar(PciDevice *device, int index)
{
    u16 off = PCI_CFG_BAR(index);
    u8 bus = device->bus, dev = device->dev, func = device->func;
    u32 low = pci_config_read32(bus, dev, func, off);
    bool io = (low & PCI_BAR_SPACE_IO) != 0;
    u32 type = low & PCI_BAR_TYPE_MASK;
    if (!io && type != 0 && type != PCI_BAR_TYPE_64)
        return -1;
    bool wide = !io && type == PCI_BAR_TYPE_64;
    if (wide && index == 5)
        return -1;
    u32 high = wide ? pci_config_read32(bus, dev, func, off + 4) : 0;
    pci_config_write32(bus, dev, func, off, 0xffffffffU);
    if (wide) pci_config_write32(bus, dev, func, off + 4, 0xffffffffU);
    u32 mask_low = pci_config_read32(bus, dev, func, off);
    u32 mask_high = wide ? pci_config_read32(bus, dev, func, off + 4) : 0;
    pci_config_write32(bus, dev, func, off, low);
    if (wide) pci_config_write32(bus, dev, func, off + 4, high);
    u64 mask = (u64)(mask_low & (io ? ~3U : ~15U));
    if (wide) mask |= (u64)mask_high << 32;
    if (!mask)
        return wide ? 2 : 1;
    if (!wide) mask |= 0xffffffff00000000ULL;
    u64 size = ~mask + 1;
    if (!size || (size & (size - 1)))
        return -1;
    PciBar *bar = &device->bar[index];
    bar->size = size;
    bar->is_64 = wide;
    bar->is_io = io;
    bar->prefetch = !io && (low & PCI_BAR_PREFETCH);
    return wide ? 2 : 1;
}

static int allocate_bars(PciDevice *device)
{
    const PciHostConfig *host = pci_host_config();
    for (int index = 0; index < 6; ) {
        PciBar *bar = &device->bar[index];
        int slots = bar->is_64 ? 2 : 1;
        if (!bar->size) { index += slots; continue; }
        int chosen = -1;
        u64 bus_address = 0;
        for (u32 w = 0; w < host->window_count; w++) {
            const PciWindow *win = &host->windows[w];
            if (bar->is_io ? win->space != 1 :
                (win->space == 1 || (win->space == 3 && !bar->is_64) ||
                 (bar->prefetch != !!win->prefetch)))
                continue;
            u64 address = align_up_u64(next_address[w], bar->size);
            if (address < next_address[w] || address < win->bus_base ||
                address - win->bus_base > win->size ||
                bar->size > win->size - (address - win->bus_base) ||
                (!bar->is_64 && address + bar->size > 0x100000000ULL))
                continue;
            chosen = (int)w;
            bus_address = address;
            break;
        }
        if (chosen < 0)
            return -1;
        const PciWindow *win = &host->windows[chosen];
        bar->bus_addr = bus_address;
        bar->addr = win->cpu_base + (bus_address - win->bus_base);
        next_address[chosen] = bus_address + bar->size;
        u32 flags = bar->is_io ? PCI_BAR_SPACE_IO :
            ((bar->is_64 ? PCI_BAR_TYPE_64 : 0) |
             (bar->prefetch ? PCI_BAR_PREFETCH : 0));
        pci_config_write32(device->bus, device->dev, device->func,
                           PCI_CFG_BAR(index), (u32)bus_address | flags);
        if (bar->is_64)
            pci_config_write32(device->bus, device->dev, device->func,
                               PCI_CFG_BAR(index) + 4,
                               (u32)(bus_address >> 32));
        index += slots;
    }
    return 0;
}

static int route_irq(PciDevice *device)
{
    const PciHostConfig *host = pci_host_config();
    if (!device->int_pin)
        return 0;
    if (device->int_pin > 4)
        return -1;
    u32 child_address = (u32)device->dev << 11 | (u32)device->func << 8;
    for (u32 i = 0; i < host->irq_count; i++) {
        const PciIrqRoute *route = &host->irqs[i];
        if (((route->child_address ^ child_address) &
             host->irq_mask_address) == 0 &&
            ((route->pin ^ device->int_pin) & host->irq_mask_pin) == 0) {
            device->plic_irq = route->irq;
            return 0;
        }
    }
    return -1;
}

int pci_host_probe(void)
{
    const PciHostConfig *host = pci_host_config();
    if (!host || device_count)
        return -1;
    for (u32 w = 0; w < host->window_count; w++)
        next_address[w] = host->windows[w].bus_base;
    /* This QEMU IOMMU path supports only direct functions on root bus zero. */
    for (u8 dev = 0; dev < 32; dev++) {
        if (pci_config_read16(0, dev, 0, PCI_CFG_VENDOR_ID) ==
            PCI_INVALID_VENDOR)
            continue;
        u8 functions = (pci_config_read8(0, dev, 0,
                         PCI_CFG_HEADER_TYPE) & 0x80) ? 8 : 1;
        for (u8 func = 0; func < functions; func++) {
            u16 vendor = pci_config_read16(0, dev, func, PCI_CFG_VENDOR_ID);
            if (vendor == PCI_INVALID_VENDOR)
                continue;
            if (device_count == PCI_MAX_DEVICES)
                return -2;
            PciDevice *found = &devices[device_count];
            memset(found, 0, sizeof(*found));
            found->bus = 0; found->dev = dev; found->func = func;
            found->vendor_id = vendor;
            found->device_id = pci_config_read16(0, dev, func,
                                                  PCI_CFG_DEVICE_ID);
            u8 header = pci_config_read8(0, dev, func,
                                          PCI_CFG_HEADER_TYPE) & 0x7f;
            u8 class = pci_config_read8(0, dev, func, 0x0b);
            u8 subclass = pci_config_read8(0, dev, func, 0x0a);
            if (header == 1 || (class == 6 && subclass == 4)) {
                printk("PCI downstream bridge unsupported at %x:%x.%x\n",
                       0, dev, func);
                return -3;
            }
            if (header != 0)
                return -3;
            u16 command = pci_config_read16(0, dev, func,
                                            PCI_CFG_COMMAND);
            pci_config_write16(0, dev, func, PCI_CFG_COMMAND,
                command & ~(PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE |
                            PCI_CMD_BUS_MASTER));
            for (int index = 0; index < 6; ) {
                int slots = probe_bar(found, index);
                if (slots < 0)
                    return -4;
                index += slots;
            }
            if (allocate_bars(found))
                return -5;
            found->int_pin = pci_config_read8(0, dev, func,
                                              PCI_CFG_INT_PIN);
            if (route_irq(found))
                return -6;
            pci_dump_device(found);
            device_count++;
        }
    }
    for (u32 i = 0; i < device_count; i++) {
        devices[i].dev_model.bus = &pci_bus;
        if (device_register(&devices[i].dev_model))
            return -7;
    }
    scan_complete = 1;
    return (int)device_count;
}

int pci_enable_device_mem(PciDevice *device)
{
    u16 command = pci_config_read16(device->bus, device->dev,
                                    device->func, PCI_CFG_COMMAND);
    bool memory = false;
    for (int i = 0; i < 6; i++)
        if (device->bar[i].size && !device->bar[i].is_io)
            memory = true;
    if (!memory)
        return -1;
    pci_config_write16(device->bus, device->dev, device->func,
                       PCI_CFG_COMMAND, command | PCI_CMD_MEM_SPACE);
    return 0;
}

void pci_set_master(PciDevice *device)
{
    u16 command = pci_config_read16(device->bus, device->dev,
                                    device->func, PCI_CFG_COMMAND);
    pci_config_write16(device->bus, device->dev, device->func,
                       PCI_CFG_COMMAND, command | PCI_CMD_BUS_MASTER);
}

void pci_disable_device(PciDevice *device)
{
    u16 command = pci_config_read16(device->bus, device->dev,
                                    device->func, PCI_CFG_COMMAND);
    pci_config_write16(device->bus, device->dev, device->func,
        PCI_CFG_COMMAND, command & ~(PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE |
                                     PCI_CMD_BUS_MASTER));
}

static const PciId *pci_matching_id(const PciDevice *device,
                                    const PciDriver *driver)
{
    for (const PciId *id = driver->id_table; id->vendor; id++)
        if (id->vendor == device->vendor_id &&
            id->device == device->device_id)
            return id;
    return 0;
}

u32 pci_count_matching_devices(const PciDriver *driver)
{
    if (!driver || !driver->id_table)
        return 0;
    u32 count = 0;
    for (u32 i = 0; i < device_count; i++)
        if (pci_matching_id(&devices[i], driver))
            count++;
    return count;
}

static int pci_match(const struct device *dev,
                     const struct device_driver *driver)
{
    return pci_matching_id((const PciDevice *)dev,
                           (const PciDriver *)driver) != 0;
}

static int pci_probe(struct device *dev, const struct device_driver *driver)
{
    PciDevice *pci = (PciDevice *)dev;
    const PciDriver *pdrv = (const PciDriver *)driver;
    const PciId *id = pci_matching_id(pci, pdrv);
    return pdrv->probe(pci, id);
}

static const struct bus_type pci_bus = {"pci", pci_match, pci_probe};

int pci_register_driver(const PciDriver *driver)
{
    if (!driver || !driver->id_table || !driver->probe)
        return -1;
    return driver_register(&driver->driver, &pci_bus);
}

u32 pci_device_count(void) { return device_count; }
int pci_host_scan_complete(void) { return scan_complete; }

int pci_device_probe_error_count(void)
{
    int errors = 0;
    for (u32 i = 0; i < device_count; i++)
        errors += devices[i].dev_model.probe_error != 0;
    return errors;
}

void pci_dump_device(const PciDevice *device)
{
    printk("PCI found at %x:%x.%x vendor=%x device=%x pin=%d irq=%d\n",
           device->bus, device->dev, device->func,
           device->vendor_id, device->device_id,
           device->int_pin, device->plic_irq);
    for (int index = 0; index < 6; index++) {
        const PciBar *bar = &device->bar[index];
        if (bar->size)
            printk("BAR%d addr=%lx bus=%lx size=%lx %s%s%s\n", index,
                   bar->addr, bar->bus_addr, bar->size,
                   bar->is_64 ? "64bit " : "32bit ",
                   bar->is_io ? "io " : "mem ",
                   bar->prefetch ? "prefetch" : "");
    }
}
