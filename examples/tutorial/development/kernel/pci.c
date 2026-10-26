#include "tu_contract.h"

static volatile u8 *tu_cfg(u8 bus, u8 dev, u8 function, u16 offset)
{
    return (volatile u8 *)(PCIE_ECAM_BASE +
                          ((u64)bus << 20) +
                          ((u64)dev << 15) +
                          ((u64)function << 12) +
                          (offset & 0xfffU));
}

static u8 tu_read8(u8 bus, u8 dev, u8 function, u16 offset)
{
    return *tu_cfg(bus, dev, function, offset);
}

static u16 tu_read16(u8 bus, u8 dev, u8 function, u16 offset)
{
    return *(volatile u16 *)tu_cfg(bus, dev, function, offset & ~1U);
}

static u32 tu_read32(u8 bus, u8 dev, u8 function, u16 offset)
{
    return *(volatile u32 *)tu_cfg(bus, dev, function, offset & ~3U);
}

static void tu_write16(u8 bus, u8 dev, u8 function,
                       u16 offset, u16 value)
{
    *(volatile u16 *)tu_cfg(bus, dev, function, offset & ~1U) = value;
}

static void tu_write32(u8 bus, u8 dev, u8 function,
                       u16 offset, u32 value)
{
    *(volatile u32 *)tu_cfg(bus, dev, function, offset & ~3U) = value;
}

static u64 tu_align_up(u64 value, u64 alignment)
{
    return (value + alignment - 1U) & ~(alignment - 1U);
}

static int tu_probe_bar(TuPciDevice *card, u32 index)
{
    u16 offset = PCI_CFG_BAR(index);
    u8 bus = card->bus;
    u8 dev = card->dev;
    u8 function = card->func;

    u32 low = tu_read32(bus, dev, function, offset);
    bool io = (low & PCI_BAR_SPACE_IO) != 0;
    bool wide = !io &&
                (low & PCI_BAR_TYPE_MASK) == PCI_BAR_TYPE_64;

    u32 mask = io ? ~3U : ~15U;
    u32 high = wide
             ? tu_read32(bus, dev, function, offset + 4U)
             : 0;

    u64 size_bits;

    tu_write32(bus, dev, function, offset, ~0U);

    if (wide)
        tu_write32(bus, dev, function, offset + 4U, ~0U);

    size_bits = tu_read32(bus, dev, function, offset) & mask;

    if (wide) {
        size_bits |=
            (u64)tu_read32(bus, dev, function, offset + 4U) << 32;
    } else if (size_bits) {
        size_bits |= 0xffffffff00000000ULL;
    }

    tu_write32(bus, dev, function, offset, low);

    if (wide)
        tu_write32(bus, dev, function, offset + 4U, high);

    card->bar[index].size = size_bits ? ~size_bits + 1U : 0;
    card->bar[index].is_64 = wide;
    card->bar[index].is_io = io;
    card->bar[index].prefetch =
        !io && (low & PCI_BAR_PREFETCH);

    return wide ? 2 : 1;
}

static int tu_assign_bars(TuPciDevice *card,
                          u64 *next32, u64 *next64)
{
    for (u32 index = 0; index < 6;) {
        PciBar *bar = &card->bar[index];
        u32 slots = bar->is_64 ? 2U : 1U;

        u64 *next = bar->is_64 && bar->prefetch
                  ? next64
                  : next32;

        u64 limit = next == next64
                  ? PCIE_MMIO_HIGH_BASE + PCIE_MMIO_HIGH_SIZE
                  : PCIE_MMIO_BASE + PCIE_MMIO_SIZE;

        u64 address;
        u32 flags;

        if (!bar->size) {
            index += slots;
            continue;
        }

        if (bar->is_io ||
            (bar->size & (bar->size - 1U)) ||
            *next > ~0ULL - (bar->size - 1U))
            return -1;

        address = tu_align_up(*next, bar->size);

        if (address < *next ||
            address > limit ||
            bar->size > limit - address)
            return -1;

        flags = (bar->is_64 ? PCI_BAR_TYPE_64 : 0) |
                (bar->prefetch ? PCI_BAR_PREFETCH : 0);

        tu_write32(card->bus, card->dev, card->func,
                   PCI_CFG_BAR(index),
                   (u32)address | flags);

        if (bar->is_64) {
            tu_write32(card->bus, card->dev, card->func,
                       PCI_CFG_BAR(index) + 4U,
                       (u32)(address >> 32));
        }

        bar->addr = address;
        *next = address + bar->size;

        index += slots;
    }

    return 0;
}

u32 tu_pci_discover(TuPciDevice *out, u32 capacity)
{
    u64 next32 = PCIE_MMIO_BASE;
    u64 next64 = PCIE_MMIO_HIGH_BASE;
    u32 count = 0;

    if (!out || !capacity)
        return 0;

    for (u8 dev = 0; dev < 32; ++dev) {
        u16 vendor0 = tu_read16(0, dev, 0, PCI_CFG_VENDOR_ID);
        u8 functions;

        if (vendor0 == PCI_INVALID_VENDOR)
            continue;

        functions =
            (tu_read8(0, dev, 0, PCI_CFG_HEADER_TYPE) & 0x80U)
            ? 8U
            : 1U;

        for (u8 function = 0; function < functions; ++function) {
            u16 vendor =
                tu_read16(0, dev, function, PCI_CFG_VENDOR_ID);
            u16 device =
                tu_read16(0, dev, function, PCI_CFG_DEVICE_ID);

            TuPciDevice *card;
            u16 original_command;

            if (vendor != GPGPU_VENDOR_ID ||
                device != GPGPU_DEVICE_ID)
                continue;

            if (count == capacity)
                return count;

            card = &out[count];

            for (u32 byte = 0; byte < sizeof(*card); ++byte)
                ((u8 *)card)[byte] = 0;

            card->bus = 0;
            card->dev = dev;
            card->func = function;
            card->vendor_id = vendor;
            card->device_id = device;

            original_command =
                tu_read16(0, dev, function, PCI_CFG_COMMAND);

            tu_write16(0, dev, function, PCI_CFG_COMMAND,
                       original_command &
                       ~(PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE));

            for (u32 index = 0; index < 6;)
                index += tu_probe_bar(card, index);

            if (tu_assign_bars(card, &next32, &next64) != 0) {
                tu_write16(0, dev, function, PCI_CFG_COMMAND,
                           original_command);
                return 0;
            }

            tu_write16(0, dev, function, PCI_CFG_COMMAND,
                       original_command | PCI_CMD_MEM_SPACE);

            card->int_pin =
                tu_read8(0, dev, function, PCI_CFG_INT_PIN);

            ++count;
        }
    }

    return count;
}
