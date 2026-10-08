#include "tu_contract.h"

TuPciDevice tu_devices[TU_CARD_COUNT];
u32 tu_device_count;

static u16 tu_test_command(const TuPciDevice *card)
{
    u64 address = PCIE_ECAM_BASE + ((u64)card->bus << 20) +
        ((u64)card->dev << 15) + ((u64)card->func << 12) +
        PCI_CFG_COMMAND;
    return *(volatile u16 *)address;
}

int tu_test_stage01(void)
{
    tu_device_count = tu_pci_discover(tu_devices, TU_CARD_COUNT);
    if (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT)
        return -1;
    for (u32 i = 0; i < tu_device_count; ++i) {
        const TuPciDevice *card = &tu_devices[i];
        u16 command = tu_test_command(card);

        if (card->bus != 0 || card->dev != i + 1U || card->func != 0 ||
            card->vendor_id != GPGPU_VENDOR_ID ||
            card->device_id != GPGPU_DEVICE_ID ||
            card->bar[0].size != (1U << 20) ||
            card->bar[2].size != TU_VRAM_SIZE ||
            card->bar[4].size != (1U << 16) ||
            card->bar[2].addr != PCIE_MMIO_HIGH_BASE + i * TU_VRAM_SIZE ||
            card->bar[0].addr < PCIE_MMIO_BASE ||
            card->bar[0].addr + card->bar[0].size >
                PCIE_MMIO_BASE + PCIE_MMIO_SIZE ||
            card->bar[4].addr < PCIE_MMIO_BASE ||
            card->bar[4].addr + card->bar[4].size >
                PCIE_MMIO_BASE + PCIE_MMIO_SIZE ||
            (command & PCI_CMD_MEM_SPACE) == 0 ||
            (command & PCI_CMD_BUS_MASTER) != 0)
            return -1;
        tu_puts("TU S01 CARD bdf=0:");
        tu_print_dec(card->dev);
        tu_puts(".0 bar2=");
        tu_print_hex(card->bar[2].addr);
        tu_puts(" size=");
        tu_print_hex(card->bar[2].size);
        tu_puts("\n");
    }
    if (tu_test_device_stage01() != 0)
        return -1;
    tu_puts("TU S01 CHECK cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" PCI endpoints, BAR sizing and MEM decode\n");
    return 0;
}
