#include "tu_test_support.h"
#include <rvos/mmio.h>

volatile u32 *tu_unit_reg(const TuRing *ring, u32 offset)
{
    return (volatile u32 *)(ring->card->bar[0].addr + offset);
}

u64 tu_unit_read64(const TuRing *ring, u32 low, u32 high)
{
    u32 first, last, lo;

    do {
        first = *tu_unit_reg(ring, high);
        lo = *tu_unit_reg(ring, low);
        last = *tu_unit_reg(ring, high);
    } while (first != last);
    return ((u64)last << 32) | lo;
}

int tu_unit_copy(TuRing *ring, DmaBuffer *page, u64 vram_offset,
                 void *buffer, u32 bytes, bool from_vram)
{
    u8 *staging, *data = buffer;

    if (!ring || !page || !page->cpu_addr || !buffer || !bytes ||
        bytes > TU_DMA_PAGE_BYTES)
        return -1;
    staging = page->cpu_addr;
    if (!from_vram) {
        for (u32 i = 0; i < bytes; ++i)
            staging[i] = data[i];
    }
    if (tu_dma_transfer(ring, page->phys_addr, vram_offset,
                        bytes, from_vram) != 0)
        return -1;
    if (from_vram) {
        for (u32 i = 0; i < bytes; ++i)
            data[i] = staging[i];
    }
    return 0;
}

int tu_unit_expect_fault(TuRing *ring, u64 seqno, u64 old_completed,
                         u32 error_bits)
{
    u32 error;
    u64 fault, completed;

    if (tu_ring_wait(ring, seqno) == 0)
        return -1;
    mmio_acquire();
    error = *tu_unit_reg(ring, GPGPU_REG_ERROR_STATUS);
    fault = tu_unit_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                          GPGPU_REG_FAULT_SEQ_HI);
    completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                              GPGPU_REG_COMPLETED_SEQ_HI);
    return (error & error_bits) == error_bits && fault == seqno &&
           completed == old_completed ? 0 : -1;
}

int tu_unit_reset_all(TuRing *rings, u32 count, DmaBuffer *page)
{
    bool cleanup_ok = true;

    for (u32 i = 0; i < count; ++i) {
        if (tu_ring_reset(&rings[i]) != 0)
            cleanup_ok = false;
    }
    if (!cleanup_ok) {
        tu_puts("TU UNIT CLEANUP FAIL: DMA page retained\n");
        return -1;
    }
    if (page && page->cpu_addr)
        dma_free_pages(page);
    return 0;
}
