#include "tu_contract.h"
#include "../../../../shared/gpgpu_abi.h"

int tu_test_device_stage02(void)
{
    if (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT)
        return -1;
    for (u32 i = 0; i < tu_device_count; ++i) {
        volatile u32 *control = (volatile u32 *)tu_devices[i].bar[0].addr;

        if (control[GPGPU_REG_DEV_ID / 4U] != GPGPU_DEV_ID_VALUE ||
            control[GPGPU_REG_DEV_VERSION / 4U] !=
                (TU_DEVICE_VERSION_BASE | TU_STAGE) ||
            control[GPGPU_REG_DEV_CAPS / 4U] != 0 ||
            control[GPGPU_REG_VRAM_SIZE_LO / 4U] != 0 ||
            control[GPGPU_REG_VRAM_SIZE_HI / 4U] != 1)
            return -1;
    }

    /* The first 16 MiB is mapped.  Distinct values at one offset test every
     * present card without assuming a second card exists in the 1-card run. */
    for (u32 i = 0; i < tu_device_count; ++i) {
        volatile u32 *word =
            (volatile u32 *)(tu_devices[i].bar[2].addr + 0x2000);
        *word = 0x12340000U + i;
    }
    for (u32 i = 0; i < tu_device_count; ++i) {
        volatile u32 *word =
            (volatile u32 *)(tu_devices[i].bar[2].addr + 0x2000);
        if (*word != 0x12340000U + i)
            return -1;
    }

    /* A doorbell is registered, but S02 has no ring executor.  An attempted
     * submission must report unsupported rather than pretending completion. */
    volatile u32 *control = (volatile u32 *)tu_devices[0].bar[0].addr;
    volatile u32 *doorbell = (volatile u32 *)tu_devices[0].bar[4].addr;
    doorbell[0] = 1;
    if ((control[GPGPU_REG_ERROR_STATUS / 4U] & GPGPU_ERR_INVALID_CMD) == 0)
        return -1;

    tu_puts("TU DEVICE S02 CHECK cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" limited MMIO, BAR2 readback, no ring\n");
    return 0;
}
