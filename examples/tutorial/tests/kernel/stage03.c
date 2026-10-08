#include "tu_contract.h"
#include <rvos/os.h>
#include <rvos/mmio.h>
#include <rvos/plic.h>

static TuRing tu_rings[TU_CARD_COUNT];

static int tu_dma(TuRing *ring, u32 ordinal, u64 phys, u32 bytes,
                  bool from_vram, u64 offset)
{
    GPGPUCommand command = {0};
    u64 seqno;

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = phys;
    command.kernel_args = offset;
    command.grid_dim[0] = bytes;
    command.flags = from_vram ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0;
    if (tu_ring_submit(ring, &command, &seqno) != 0) {
        tu_puts("TU S03 DIAG submit card=");
        tu_print_dec(ordinal);
        tu_puts(from_vram ? " D2H\n" : " H2D\n");
        return -1;
    }
    if (tu_ring_wait(ring, seqno) != 0) {
        tu_puts("TU S03 DIAG wait card=");
        tu_print_dec(ordinal);
        tu_puts(" seq=");
        tu_print_hex(seqno);
        tu_puts(from_vram ? " D2H\n" : " H2D\n");
        return -1;
    }
    return 0;
}

static void tu_diag_irq(void)
{
    volatile u32 *control = (volatile u32 *)tu_devices[0].bar[0].addr;
    u32 irq = PCIE_IRQ_BASE +
        ((tu_devices[0].dev + tu_devices[0].int_pin - 1U) % 4U);
    u64 enable_addr = PLIC_BASE + PLIC_ENABLE_BASE +
        (u64)PLIC_HART0_S_CONTEXT * PLIC_ENABLE_STRIDE +
        (irq / 32U) * 4U;
    u64 sie, sip, sstatus;

    __asm__ volatile("csrr %0, sie" : "=r"(sie));
    __asm__ volatile("csrr %0, sip" : "=r"(sip));
    __asm__ volatile("csrr %0, sstatus" : "=r"(sstatus));
    tu_puts("TU S03 IRQ DIAG head=");
    tu_print_dec(control[GPGPU_REG_RING_HEAD / 4U]);
    tu_puts(" tail=");
    tu_print_dec(control[GPGPU_REG_RING_TAIL / 4U]);
    tu_puts(" complete=");
    tu_print_hex(((u64)control[GPGPU_REG_COMPLETED_SEQ_HI / 4U] << 32) |
                 control[GPGPU_REG_COMPLETED_SEQ_LO / 4U]);
    tu_puts(" fault=");
    tu_print_hex(((u64)control[GPGPU_REG_FAULT_SEQ_HI / 4U] << 32) |
                 control[GPGPU_REG_FAULT_SEQ_LO / 4U]);
    tu_puts(" error=");
    tu_print_hex(control[GPGPU_REG_ERROR_STATUS / 4U]);
    tu_puts(" irq=");
    tu_print_hex(control[GPGPU_REG_IRQ_STATUS / 4U]);
    tu_puts(" mask=");
    tu_print_hex(control[GPGPU_REG_IRQ_ENABLE / 4U]);
    tu_puts("\nTU S03 PLIC DIAG priority=");
    tu_print_hex(mmio_read32(PLIC_BASE + PLIC_PRIORITY_BASE +
                             (u64)irq * 4U));
    tu_puts(" pending=");
    tu_print_hex(mmio_read32(PLIC_BASE + 0x1000U +
                             (irq / 32U) * 4U));
    tu_puts(" enable=");
    tu_print_hex(mmio_read32(enable_addr));
    tu_puts(" sie=");
    tu_print_hex(sie);
    tu_puts(" sip=");
    tu_print_hex(sip);
    tu_puts(" sstatus=");
    tu_print_hex(sstatus);
    tu_puts("\n");
}

int tu_test_stage03(void)
{
    DmaBuffer page = {0};
    u8 *bytes;
    int result = -1;
    u32 ring_count = 0;
    bool cleanup_ok = true;

    if (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT) {
        tu_puts("TU S03 DIAG invalid card count\n");
        return -1;
    }
    if (tu_irq_init(tu_devices, tu_device_count) != 0) {
        tu_puts("TU S03 DIAG irq-init\n");
        return -1;
    }
    for (u32 i = 0; i < tu_device_count; ++i) {
        tu_rings[i].card = &tu_devices[i];
        ring_count = i + 1U;
        if (tu_ring_init(&tu_rings[i], &tu_devices[i], TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0) {
            tu_puts("TU S03 DIAG ring-init card=");
            tu_print_dec(i);
            tu_puts("\n");
            goto done;
        }
    }
    if (dma_alloc_pages(0, &page) != 0) {
        tu_puts("TU S03 DIAG dma-alloc\n");
        goto done;
    }
    bytes = page.cpu_addr;

    /* Write distinct content at the same VRAM offset on every card. */
    for (u32 i = 0; i < tu_device_count; ++i) {
        for (u32 j = 0; j < 256U; ++j)
            bytes[j] = (u8)(17U * i + j);
        if (tu_dma(&tu_rings[i], i, page.phys_addr, 256U, false,
                   0x20000U) != 0)
            goto done;
    }
    for (u32 i = 0; i < tu_device_count; ++i) {
        for (u32 j = 0; j < 256U; ++j)
            bytes[j] = 0;
        if (tu_dma(&tu_rings[i], i, page.phys_addr, 256U, true,
                   0x20000U) != 0)
            goto done;
        for (u32 j = 0; j < 256U; ++j) {
            if (bytes[j] != (u8)(17U * i + j)) {
                tu_puts("TU S03 DIAG data card=");
                tu_print_dec(i);
                tu_puts(" index=");
                tu_print_dec(j);
                tu_puts(" expected=");
                tu_print_dec((u8)(17U * i + j));
                tu_puts(" actual=");
                tu_print_dec(bytes[j]);
                tu_puts("\n");
                goto done;
            }
        }
    }
    /* Six more commands cross the four-slot ring boundary. */
    for (u32 n = 0; n < 6U; ++n) {
        bytes[0] = (u8)(0xa0U + n);
        if (tu_dma(&tu_rings[0], 0, page.phys_addr, 1U, false,
                   0x21000U + n) != 0)
            goto done;
    }
    for (u32 spins = 0; spins < 1000000U && !tu_irq_count(0); ++spins)
        __asm__ volatile("nop");
    if (!tu_irq_count(0)) {
        tu_puts("TU S03 DIAG irq-count\n");
        tu_diag_irq();
        goto done;
    }
    if (((volatile u32 *)tu_devices[0].bar[0].addr)
            [GPGPU_REG_RING_HEAD / 4U] < 8U) {
        tu_puts("TU S03 DIAG ring-head\n");
        tu_diag_irq();
        goto done;
    }
    if (tu_test_device_stage03(tu_rings, tu_device_count) != 0) {
        tu_puts("TU S03 DIAG device-matrix\n");
        goto done;
    }

    tu_puts("TU S03 CHECK cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" ring DMA fence INTx\n");
    result = 0;
done:
    for (u32 i = 0; i < ring_count; ++i) {
        if (tu_ring_reset(&tu_rings[i]) != 0)
            cleanup_ok = false;
    }
    if (!cleanup_ok) {
        tu_puts("TU S03 CLEANUP FAIL: DMA page retained\n");
        return -1;
    }
    if (page.cpu_addr)
        dma_free_pages(&page);
    return result;
}
