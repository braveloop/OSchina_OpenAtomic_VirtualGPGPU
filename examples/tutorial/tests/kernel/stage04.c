#include "tu_contract.h"
#include "iommu.h"
#include "../../../../shared/riscv_iommu_abi.h"
#include <rvos/os.h>

static TuRing rings[TU_CARD_COUNT];

static int transfer(TuRing *ring, u64 physical, u64 vram,
                    bool device_writes)
{
    GPGPUCommand command = {0};
    u64 seqno;

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = physical; /* CPU physical API, never wire IOVA. */
    command.kernel_args = vram;
    command.grid_dim[0] = 256U;
    command.flags = device_writes ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0;
    return tu_ring_submit(ring, &command, &seqno) ||
           tu_ring_wait(ring, seqno);
}

int tu_test_stage04(void)
{
    DmaBuffer page = {0};
    TuIommuMap *mapping = 0;
    u64 iova = 0;
    u8 *bytes;
    int result = -1;
    u32 initialized = 0;

    if (dma_alloc_pages(0, &page))
        return -1;
    bytes = page.cpu_addr;
    if (tu_iommu_map(0, page.phys_addr, 256U, false,
                     &mapping, &iova) ||
        iova < RV_IOMMU_IOVA_BASE ||
        iova >= RV_IOMMU_IOVA_BASE + RV_IOMMU_IOVA_SIZE ||
        iova == page.phys_addr || mapping->physical != page.phys_addr ||
        mapping->device_writes || tu_iommu_live(0) != 1U ||
        tu_iommu_unmap(mapping))
        goto done;
    mapping = 0;
    if (tu_iommu_live(0))
        goto done;
    for (u32 card = 0; card < tu_device_count; card++) {
        if (tu_ring_init(&rings[card], &tu_devices[card],
                         TU_RING_OFFSET, TU_RING_ENTRIES))
            goto done;
        initialized++;
        for (u32 j = 0; j < 256U; j++)
            bytes[j] = (u8)(card * 29U + j);
        if (transfer(&rings[card], page.phys_addr, 0x28000U, false))
            goto done;
        for (u32 j = 0; j < 256U; j++)
            bytes[j] = 0;
        if (transfer(&rings[card], page.phys_addr, 0x28000U, true))
            goto done;
        for (u32 j = 0; j < 256U; j++) {
            if (bytes[j] != (u8)(card * 29U + j))
                goto done;
        }
        if (tu_iommu_live(card))
            goto done;
    }
    if (tu_iommu_faults())
        goto done;
    tu_puts("TU S04 CHECK nonidentity Sv39 H2D D2H cards=");
    tu_print_dec(tu_device_count);
    tu_puts("\n");
    result = 0;
done:
    if (mapping && tu_iommu_unmap(mapping))
        return -1; /* Do not return backing after failed invalidation. */
    for (u32 card = 0; card < initialized; card++) {
        if (tu_ring_reset(&rings[card]))
            return -1;
    }
    dma_free_pages(&page);
    return result;
}
