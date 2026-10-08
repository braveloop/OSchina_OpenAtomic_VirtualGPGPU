#include "tu_contract.h"
#include <rvos/os.h>

static volatile u32 *tu_control(const TuRing *ring)
{
    return (volatile u32 *)ring->card->bar[0].addr;
}

static u64 tu_fence_value(volatile u32 *control)
{
    return ((u64)control[GPGPU_REG_COMPLETED_SEQ_HI / 4U] << 32) |
           control[GPGPU_REG_COMPLETED_SEQ_LO / 4U];
}

static int tu_raw_post(TuRing *ring, const GPGPUCommand *command)
{
    volatile GPGPUCommand *slot =
        (volatile GPGPUCommand *)(ring->card->bar[2].addr + ring->offset +
        (ring->tail & (ring->entries - 1U)) * GPGPU_CMD_SIZE);
    volatile u32 *control = tu_control(ring);
    volatile u32 *doorbell = (volatile u32 *)ring->card->bar[4].addr;

    *slot = *command;
    __asm__ volatile("fence rw,ow" ::: "memory");
    control[GPGPU_REG_RING_TAIL / 4U] = ++ring->tail;
    __asm__ volatile("fence iorw,iorw" ::: "memory");
    doorbell[0] = 1U;
    return 0;
}

static int tu_expect_fault(TuRing *ring, u64 old_completed)
{
    volatile u32 *control = tu_control(ring);

    for (u32 spin = 0; spin < 20000000U; ++spin) {
        if (control[GPGPU_REG_ERROR_STATUS / 4U])
            return tu_fence_value(control) == old_completed ? 0 : -1;
    }
    return -1;
}

static int tu_reinit(TuRing *ring)
{
    return tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
}

static int tu_fault_matrix(TuRing *ring, u64 phys)
{
    volatile u32 *control = tu_control(ring);
    volatile u32 *doorbell = (volatile u32 *)ring->card->bar[4].addr;
    GPGPUCommand bad = {0};
    u64 seqno;

    /* An idle doorbell retires nothing. */
    seqno = tu_fence_value(control);
    doorbell[0] = 1U;
    if (tu_fence_value(control) != seqno ||
        control[GPGPU_REG_ERROR_STATUS / 4U])
        return -1;

    /* Non-power-of-two configuration must not publish a fence. */
    if (tu_ring_reset(ring) != 0)
        return -1;
    control[GPGPU_REG_RING_BASE_LO / 4U] = (u32)TU_RING_OFFSET;
    control[GPGPU_REG_RING_SIZE / 4U] = 3U;
    control[GPGPU_REG_RING_CTRL / 4U] = GPGPU_RING_ENABLE;
    doorbell[0] = 1U;
    if (tu_expect_fault(ring, 0) != 0 ||
        !(control[GPGPU_REG_ERROR_STATUS / 4U] & GPGPU_ERR_RING_FAULT) ||
        tu_reinit(ring) != 0)
        return -1;

    /* Direct TAIL writes cannot move backward or exceed free slots. */
    control[GPGPU_REG_RING_TAIL / 4U] = ~0U;
    if (tu_expect_fault(ring, 0) != 0 || tu_reinit(ring) != 0)
        return -1;
    control[GPGPU_REG_RING_TAIL / 4U] = TU_RING_ENTRIES + 1U;
    if (tu_expect_fault(ring, 0) != 0 || tu_reinit(ring) != 0)
        return -1;

    /* Keep one entry unconsumed without ringing, then reject mutations. */
    control[GPGPU_REG_RING_TAIL / 4U] = 1U;
    control[GPGPU_REG_RING_BASE_LO / 4U] = (u32)TU_RING_OFFSET + 64U;
    if (tu_expect_fault(ring, 0) != 0 || tu_reinit(ring) != 0)
        return -1;
    control[GPGPU_REG_RING_TAIL / 4U] = 1U;
    control[GPGPU_REG_RING_SIZE / 4U] = TU_RING_ENTRIES * 2U;
    if (tu_expect_fault(ring, 0) != 0 || tu_reinit(ring) != 0)
        return -1;

    bad.version = GPGPU_CMD_VERSION;
    bad.opcode = GPGPU_CMD_DMA;
    bad.kernel_addr = phys;
    bad.kernel_args = 0x23000U;
    bad.grid_dim[0] = 64U;
    /* Sequence zero is not strictly newer than the reset watermark. */
    if (tu_raw_post(ring, &bad) != 0 ||
        tu_expect_fault(ring, 0) != 0 ||
        tu_ring_wait(ring, bad.seqno) == 0 ||
        tu_reinit(ring) != 0)
        return -1;

    bad.seqno = ring->next_seq++;
    bad.kernel_args = TU_VRAM_SIZE - 2U;
    if (tu_raw_post(ring, &bad) != 0 ||
        tu_expect_fault(ring, 0) != 0 ||
        tu_reinit(ring) != 0)
        return -1;

    bad.seqno = ring->next_seq++;
    bad.kernel_args = 0x23000U;
    bad.flags = GPGPU_CMD_FLAG_VM;
    if (tu_raw_post(ring, &bad) != 0 ||
        tu_expect_fault(ring, 0) != 0 ||
        tu_reinit(ring) != 0)
        return -1;

    /* A PCI bus-master-disabled endpoint must not read guest RAM. */
    bad.seqno = ring->next_seq++;
    bad.flags = 0;
    u64 cfg = PCIE_ECAM_BASE + ((u64)ring->card->dev << 15) +
              ((u64)ring->card->func << 12) + PCI_CFG_COMMAND;
    u16 original = *(volatile u16 *)cfg;
    *(volatile u16 *)cfg = original & ~PCI_CMD_BUS_MASTER;
    if (tu_raw_post(ring, &bad) != 0 ||
        tu_expect_fault(ring, 0) != 0) {
        *(volatile u16 *)cfg = original;
        return -1;
    }
    *(volatile u16 *)cfg = original;
    return tu_reinit(ring);
}

static int tu_irq_mask_test(TuRing *ring, u64 phys)
{
    volatile u32 *control = tu_control(ring);
    GPGPUCommand command = {0};
    u64 before = tu_irq_count(0);
    u64 seqno;

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = phys;
    command.kernel_args = 0x24000U;
    command.grid_dim[0] = 32U;
    control[GPGPU_REG_IRQ_ENABLE / 4U] = 0;
    if (tu_ring_submit(ring, &command, &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0 ||
        tu_irq_count(0) != before ||
        !(control[GPGPU_REG_IRQ_STATUS / 4U] & GPGPU_IRQ_DMA_DONE))
        return -1;
    control[GPGPU_REG_IRQ_ENABLE / 4U] =
        GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_ERROR;
    for (u32 spin = 0; spin < 1000000U && tu_irq_count(0) == before; ++spin)
        __asm__ volatile("nop");
    return tu_irq_count(0) > before ? 0 : -1;
}

static int tu_shared_line_test(TuRing *rings, u32 count, u64 phys)
{
    GPGPUCommand command = {0};
    u64 seq0, seq4, before0, before4, before_shared;

    if (count != TU_CARD_COUNT)
        return 0;
    if (((rings[0].card->dev + rings[0].card->int_pin - 1U) % 4U) !=
        ((rings[4].card->dev + rings[4].card->int_pin - 1U) % 4U))
        return -1;
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = phys;
    command.kernel_args = 0x25000U;
    command.grid_dim[0] = 16U;
    before0 = tu_irq_count(0);
    before4 = tu_irq_count(4);
    before_shared = tu_irq_shared_count();
    __asm__ volatile("csrc sstatus, %0" :: "r"(1ULL << 1) : "memory");
    tu_control(&rings[0])[GPGPU_REG_IRQ_ENABLE / 4U] = 0;
    tu_control(&rings[4])[GPGPU_REG_IRQ_ENABLE / 4U] = 0;
    if (tu_ring_submit(&rings[0], &command, &seq0) != 0 ||
        tu_ring_submit(&rings[4], &command, &seq4) != 0 ||
        tu_ring_wait(&rings[0], seq0) != 0 ||
        tu_ring_wait(&rings[4], seq4) != 0) {
        __asm__ volatile("csrs sstatus, %0" :: "r"(1ULL << 1) : "memory");
        return -1;
    }
    tu_control(&rings[0])[GPGPU_REG_IRQ_ENABLE / 4U] =
        GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_ERROR;
    tu_control(&rings[4])[GPGPU_REG_IRQ_ENABLE / 4U] =
        GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_ERROR;
    __asm__ volatile("csrs sstatus, %0" :: "r"(1ULL << 1) : "memory");
    for (u32 spin = 0; spin < 1000000U &&
         tu_irq_shared_count() == before_shared; ++spin)
        __asm__ volatile("nop");
    return tu_irq_count(0) > before0 && tu_irq_count(4) > before4 &&
           tu_irq_shared_count() > before_shared ? 0 : -1;
}

static int tu_pending_reset_test(TuRing *ring, u64 phys)
{
    GPGPUCommand command = {0};
    u64 seqno;

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = phys;
    command.kernel_args = 0x26000U;
    command.grid_dim[0] = 16U;
    if (tu_ring_submit(ring, &command, &seqno) != 0)
        return -1;
    /* Deliberately enter cleanup before waiting for the posted command.
     * The reset acknowledgment invalidates the old fence before page free. */
    if (tu_ring_reset(ring) != 0 || tu_ring_wait(ring, seqno) == 0)
        return -1;
    return tu_reinit(ring);
}

int tu_test_device_stage03(TuRing *rings, u32 count)
{
    DmaBuffer page = {0};
    int result = -1;
    bool cleanup_ok = true;

    if (!rings || !count || dma_alloc_pages(0, &page) != 0)
        return -1;
    if (tu_fault_matrix(&rings[0], page.phys_addr) != 0 ||
        tu_irq_mask_test(&rings[0], page.phys_addr) != 0 ||
        tu_shared_line_test(rings, count, page.phys_addr) != 0 ||
        tu_pending_reset_test(&rings[0], page.phys_addr) != 0)
        goto done;
    tu_puts("TU DEVICE S03 CHECK faults, IRQ mask and shared line\n");
    result = 0;
done:
    for (u32 i = 0; i < count; ++i) {
        if (tu_ring_reset(&rings[i]) != 0)
            cleanup_ok = false;
    }
    if (!cleanup_ok) {
        tu_puts("TU DEVICE S03 CLEANUP FAIL: DMA page retained\n");
        return -1;
    }
    dma_free_pages(&page);
    return result;
}
