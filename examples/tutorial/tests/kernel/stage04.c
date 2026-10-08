#include "tu_contract.h"
#include <rvos/os.h>
#include <rvos/mmio.h>

extern const u8 tu_gpu_vec_add_start[], tu_gpu_vec_add_end[];
extern const u8 tu_gpu_probe_start[], tu_gpu_probe_end[];

static TuRing tu_stage04_rings[TU_CARD_COUNT];

static int tu_stage04_h2d(TuRing *ring, DmaBuffer *page, u64 offset,
                          const void *source, u32 bytes)
{
    const u8 *input = source;
    u8 *staging = page->cpu_addr;

    if (!source || !bytes || bytes > TU_DMA_PAGE_BYTES)
        return -1;
    for (u32 i = 0; i < bytes; ++i)
        staging[i] = input[i];
    return tu_dma_transfer(ring, page->phys_addr, offset, bytes, false);
}

static int tu_stage04_d2h(TuRing *ring, DmaBuffer *page, u64 offset,
                          void *target, u32 bytes)
{
    u8 *output = target;
    const u8 *staging = page->cpu_addr;

    if (!target || !bytes || bytes > TU_DMA_PAGE_BYTES ||
        tu_dma_transfer(ring, page->phys_addr, offset, bytes, true) != 0)
        return -1;
    for (u32 i = 0; i < bytes; ++i)
        output[i] = staging[i];
    return 0;
}

static int tu_check_vecadd(TuRing *ring, DmaBuffer *page,
                           u32 ordinal, u32 round)
{
    u32 args[3] = {0x51000U, 0x52000U, 0x53000U};
    u32 a[32], b[32], c[32];
    u64 seqno;

    for (u32 lane = 0; lane < 32U; ++lane) {
        a[lane] = ordinal * 1000U + round * 101U + lane;
        b[lane] = 17U * round + 63U + 3U * lane;
        c[lane] = 0xdeadbeefU;
    }
    if (tu_stage04_h2d(ring, page, 0x50000U, args, sizeof(args)) != 0 ||
        tu_stage04_h2d(ring, page, 0x51000U, a, sizeof(a)) != 0 ||
        tu_stage04_h2d(ring, page, 0x52000U, b, sizeof(b)) != 0 ||
        tu_stage04_h2d(ring, page, 0x53000U, c, sizeof(c)) != 0 ||
        tu_dispatch_launch(ring, 0x40000U, 0x50000U, &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0 ||
        tu_stage04_d2h(ring, page, 0x53000U, c, sizeof(c)) != 0)
        return -1;
    for (u32 lane = 0; lane < 32U; ++lane) {
        u32 expected = ordinal * 1000U + round * 101U + lane +
                       17U * round + 63U + 3U * lane;

        if (c[lane] != expected) {
            tu_puts("TU S04 DIAG vecadd card=");
            tu_print_dec(ordinal);
            tu_puts(" round=");
            tu_print_dec(round);
            tu_puts(" lane=");
            tu_print_dec(lane);
            tu_puts(" expected=");
            tu_print_dec(expected);
            tu_puts(" actual=");
            tu_print_dec(c[lane]);
            tu_puts("\n");
            return -1;
        }
    }
    return 0;
}

static int tu_check_probe(TuRing *ring, DmaBuffer *page, u32 ordinal)
{
    u32 args[1] = {0x62000U};
    u32 output[32];
    u64 seqno;

    for (u32 lane = 0; lane < 32U; ++lane)
        output[lane] = 0xdeadbeefU;
    if (tu_stage04_h2d(ring, page, 0x61000U, args, sizeof(args)) != 0 ||
        tu_stage04_h2d(ring, page, 0x62000U, output,
                       sizeof(output)) != 0 ||
        tu_dispatch_launch(ring, 0x60000U, 0x61000U, &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0 ||
        tu_stage04_d2h(ring, page, 0x62000U, output,
                       sizeof(output)) != 0)
        return -1;
    for (u32 lane = 0; lane < 32U; ++lane) {
        u32 expected = ((lane - 7U) ^ (u32)-85) + (lane & 1U);

        if (output[lane] != expected) {
            tu_puts("TU S04 DIAG probe card=");
            tu_print_dec(ordinal);
            tu_puts(" lane=");
            tu_print_dec(lane);
            tu_puts(" expected=");
            tu_print_hex(expected);
            tu_puts(" actual=");
            tu_print_hex(output[lane]);
            tu_puts("\n");
            return -1;
        }
    }
    return 0;
}

int tu_test_stage04(void)
{
    u64 vec_bytes = (u64)(tu_gpu_vec_add_end - tu_gpu_vec_add_start);
    u64 probe_bytes = (u64)(tu_gpu_probe_end - tu_gpu_probe_start);
    DmaBuffer page = {0};
    u32 ring_count = 0;
    bool cleanup_ok = true;
    int result = -1;

    if ((vec_bytes & 3U) || !vec_bytes || vec_bytes > TU_DMA_PAGE_BYTES ||
        (probe_bytes & 3U) || !probe_bytes ||
        probe_bytes > TU_DMA_PAGE_BYTES ||
        (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT) ||
        dma_alloc_pages(0, &page) != 0)
        return -1;
    for (u32 i = 0; i < tu_device_count; ++i) {
        u64 irq_before;
        volatile u32 *control;

        tu_stage04_rings[i].card = &tu_devices[i];
        ring_count = i + 1U;
        if (tu_ring_init(&tu_stage04_rings[i], &tu_devices[i],
                         TU_RING_OFFSET, TU_RING_ENTRIES) != 0) {
            tu_puts("TU S04 DIAG ring-init card=");
            tu_print_dec(i);
            tu_puts("\n");
            goto done;
        }
        if (tu_dispatch_upload(&tu_stage04_rings[i], 0x40000U,
                               tu_gpu_vec_add_start, (u32)vec_bytes) != 0 ||
            tu_dispatch_upload(&tu_stage04_rings[i], 0x60000U,
                               tu_gpu_probe_start, (u32)probe_bytes) != 0) {
            tu_puts("TU S04 DIAG code-upload card=");
            tu_print_dec(i);
            tu_puts("\n");
            goto done;
        }
        control = (volatile u32 *)tu_devices[i].bar[0].addr;
        control[GPGPU_REG_IRQ_ACK / 4U] = GPGPU_IRQ_DMA_DONE;
        control[GPGPU_REG_IRQ_ENABLE / 4U] =
            GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
        mmio_mb();
        irq_before = tu_irq_count(i);
        if (tu_check_vecadd(&tu_stage04_rings[i], &page, i, 1U) != 0 ||
            tu_check_vecadd(&tu_stage04_rings[i], &page, i, 2U) != 0 ||
            tu_check_probe(&tu_stage04_rings[i], &page, i) != 0) {
            tu_puts("TU S04 DIAG positive card=");
            tu_print_dec(i);
            tu_puts("\n");
            goto done;
        }
        for (u32 spin = 0; spin < 1000000U &&
             tu_irq_count(i) == irq_before; ++spin)
            __asm__ volatile("nop");
        if (tu_irq_count(i) == irq_before) {
            tu_puts("TU S04 DIAG kernel-irq card=");
            tu_print_dec(i);
            tu_puts("\n");
            goto done;
        }
    }
    if (tu_test_device_stage04(&tu_stage04_rings[0]) != 0) {
        tu_puts("TU S04 DIAG device-negative\n");
        goto done;
    }
    tu_puts("TU S04 CHECK cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" RV32 warp vec_add and probe via DMA\n");
    result = 0;
done:
    for (u32 i = 0; i < ring_count; ++i) {
        if (tu_ring_reset(&tu_stage04_rings[i]) != 0)
            cleanup_ok = false;
    }
    if (!cleanup_ok) {
        tu_puts("TU S04 CLEANUP FAIL: DMA page retained\n");
        return -1;
    }
    dma_free_pages(&page);
    return result;
}
