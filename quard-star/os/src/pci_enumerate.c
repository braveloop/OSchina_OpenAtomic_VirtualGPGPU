#include <timeros/os.h>
#include <timeros/pci.h>

static u64 align_up_u64(u64 value, u64 alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

static int probe_bar(PciDevice *device, int index)
{
    u16 offset = PCI_CFG_BAR(index);
    u8 bus = device->bus;
    u8 dev = device->dev;
    u8 func = device->func;
    u32 original_low = pci_config_read32(bus, dev, func, offset);
    bool is_io = (original_low & PCI_BAR_SPACE_IO) != 0;
    bool is_64 = !is_io &&
        ((original_low & PCI_BAR_TYPE_MASK) == PCI_BAR_TYPE_64);
    bool prefetch = !is_io && (original_low & PCI_BAR_PREFETCH);
    u32 address_mask = is_io ? ~0x3u : ~0xfu;
    u32 original_high = is_64 ?
        pci_config_read32(bus, dev, func, offset + 4) : 0;

    pci_config_write32(bus, dev, func, offset, 0xffffffffu);
    if (is_64) {
        pci_config_write32(bus, dev, func, offset + 4, 0xffffffffu);
    }

    u32 size_low = pci_config_read32(bus, dev, func, offset);
    u32 size_high = is_64 ?
        pci_config_read32(bus, dev, func, offset + 4) : 0;

    pci_config_write32(bus, dev, func, offset, original_low);
    if (is_64) {
        pci_config_write32(bus, dev, func, offset + 4, original_high);
    }

    u64 address = (u64)(original_low & address_mask);
    u64 size_bits = (u64)(size_low & address_mask);

    if (is_64) {
        address |= (u64)original_high << 32;
        size_bits |= (u64)size_high << 32;
        if (!size_bits) {
            device->bar[index].size = 0;
            device->bar[index].is_64 = true;
            return 2;
        }
    } else {
        if (!size_bits) {
            device->bar[index].size = 0;
            return 1;
        }
        size_bits |= 0xffffffff00000000ULL;
    }

    PciBar *bar = &device->bar[index];
    bar->addr = address;
    bar->size = size_bits ? (~size_bits + 1) : 0;
    bar->is_64 = is_64;
    bar->is_io = is_io;
    bar->prefetch = prefetch;
    return is_64 ? 2 : 1;
}

static bool assign_bars(PciDevice *device)
{
    u64 next32 = PCIE_MMIO_BASE;
    u64 end32 = PCIE_MMIO_BASE + PCIE_MMIO_SIZE;
    u64 next64 = PCIE_MMIO_HIGH_BASE;
    u64 end64 = PCIE_MMIO_HIGH_BASE + PCIE_MMIO_HIGH_SIZE;

    for (int index = 0; index < 6; ) {
        PciBar *bar = &device->bar[index];
        int slots = bar->is_64 ? 2 : 1;

        if (!bar->size) {
            index += slots;
            continue;
        }

        bool use_high = bar->is_64 && bar->prefetch;
        u64 address = use_high ? align_up_u64(next64, bar->size)
                               : align_up_u64(next32, bar->size);
        u64 limit = use_high ? end64 : end32;
        if (address + bar->size < address ||
            address + bar->size > limit) {
            return false;
        }

        u32 flags = 0;
        if (bar->is_io) {
            flags = PCI_BAR_SPACE_IO;
        } else {
            if (bar->is_64) {
                flags |= PCI_BAR_TYPE_64;
            }
            if (bar->prefetch) {
                flags |= PCI_BAR_PREFETCH;
            }
        }

        pci_config_write32(device->bus, device->dev, device->func,
                           PCI_CFG_BAR(index), (u32)address | flags);
        if (bar->is_64) {
            pci_config_write32(device->bus, device->dev, device->func,
                               PCI_CFG_BAR(index) + 4,
                               (u32)(address >> 32));
        }

        bar->addr = address;
        if (use_high) {
            next64 = address + bar->size;
        } else {
            next32 = address + bar->size;
        }
        index += slots;
    }

    return true;
}

bool pci_find_device(u16 vendor, u16 device, PciDevice *out)
{
    out->bus = 0;
    out->dev = 0;
    out->func = 0;
    out->vendor_id = 0;
    out->device_id = 0;
    out->int_pin = 0;
    out->plic_irq = 0;
    for (int index = 0; index < 6; index++) {
        out->bar[index].addr = 0;
        out->bar[index].size = 0;
        out->bar[index].is_64 = false;
        out->bar[index].is_io = false;
        out->bar[index].prefetch = false;
    }

    for (u8 dev = 0; dev < 32; dev++) {
        u16 vendor0 = pci_config_read16(0, dev, 0, PCI_CFG_VENDOR_ID);
        if (vendor0 == PCI_INVALID_VENDOR) {
            continue;
        }

        u8 header = pci_config_read8(0, dev, 0, PCI_CFG_HEADER_TYPE);
        u8 functions = (header & 0x80) ? 8 : 1;

        for (u8 func = 0; func < functions; func++) {
            u16 found_vendor = pci_config_read16(
                0, dev, func, PCI_CFG_VENDOR_ID);
            if (found_vendor == PCI_INVALID_VENDOR) {
                continue;
            }

            u16 found_device = pci_config_read16(
                0, dev, func, PCI_CFG_DEVICE_ID);
            if (found_vendor != vendor || found_device != device) {
                continue;
            }

            out->bus = 0;
            out->dev = dev;
            out->func = func;
            out->vendor_id = found_vendor;
            out->device_id = found_device;

            u16 command = pci_config_read16(
                0, dev, func, PCI_CFG_COMMAND);
            pci_config_write16(0, dev, func, PCI_CFG_COMMAND,
                command & ~(PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE));

            for (int index = 0; index < 6; ) {
                index += probe_bar(out, index);
            }
            if (!assign_bars(out)) {
                pci_config_write16(0, dev, func, PCI_CFG_COMMAND, command);
                return false;
            }

            out->int_pin = pci_config_read8(
                0, dev, func, PCI_CFG_INT_PIN);
            if (out->int_pin >= 1 && out->int_pin <= 4) {
                out->plic_irq = PCIE_IRQ_BASE +
                    ((dev + out->int_pin - 1) % 4);
            }
            return true;
        }
    }

    return false;
}

void pci_enable_device(PciDevice *device)
{
    u16 command = pci_config_read16(device->bus, device->dev,
                                    device->func, PCI_CFG_COMMAND);
    command |= PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER;
    pci_config_write16(device->bus, device->dev, device->func,
                       PCI_CFG_COMMAND, command);
}

void pci_dump_device(const PciDevice *device)
{
    printk("GPGPU found at %x:%x.%x vendor=%x device=%x pin=%d irq=%d\n",
           device->bus, device->dev, device->func,
           device->vendor_id, device->device_id,
           device->int_pin, device->plic_irq);

    for (int index = 0; index < 6; index++) {
        const PciBar *bar = &device->bar[index];
        if (!bar->size) {
            continue;
        }
        printk("BAR%d addr=%lx size=%lx %s%s%s\n", index,
               bar->addr, bar->size,
               bar->is_64 ? "64bit " : "32bit ",
               bar->is_io ? "io " : "mem ",
               bar->prefetch ? "prefetch" : "");
    }
}
