#include "tu_contract.h"

static u16 tu_device_config16(u8 bus, u8 dev, u8 function, u16 offset)
{
    u64 address = PCIE_ECAM_BASE + ((u64)bus << 20) +
        ((u64)dev << 15) + ((u64)function << 12) + offset;
    return *(volatile u16 *)address;
}

int tu_test_device_stage01(void)
{
    if (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT)
        return -1;
    for (u32 i = 0; i < tu_device_count; ++i) {
        const TuPciDevice *card = &tu_devices[i];

        if (tu_device_config16(card->bus, card->dev, card->func,
                               PCI_CFG_VENDOR_ID) != GPGPU_VENDOR_ID ||
            tu_device_config16(card->bus, card->dev, card->func,
                               PCI_CFG_DEVICE_ID) != GPGPU_DEVICE_ID ||
            !card->bar[0].is_64 || card->bar[0].is_io ||
            !card->bar[2].is_64 || !card->bar[2].prefetch ||
            card->bar[2].is_io || card->bar[4].is_64 ||
            card->bar[4].is_io)
            return -1;
    }
    tu_puts("TU DEVICE S01 CHECK PCI identity and BAR attributes\n");
    return 0;
}
