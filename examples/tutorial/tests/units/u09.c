#include "tu_test_support.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_worker_dispatch_start[], tu_gpu_worker_dispatch_end[];
extern const u8 tu_gpu_worker_cancel_start[], tu_gpu_worker_cancel_end[];
extern const u8 tu_gpu_worker_fault_start[], tu_gpu_worker_fault_end[];

#define TU_U09_CODE       0xc0000U
#define TU_U09_CANCEL     0xc1000U
#define TU_U09_FAULT      0xc2000U
#define TU_U09_ARGS       0xc3000U
#define TU_U09_INPUT      0xc4000U
#define TU_U09_OUTPUT     0xc8000U
#define TU_U09_MAX_BLOCK  128U
#define TU_U09_MAX_GRID   16U
#define TU_U09_SENTINEL   0xdeadbeefU

static TuRing tu_u09_rings[TU_CARD_COUNT];

static void tu_u09_diag(const char *what, u32 card, u32 grid,
                        u32 block, u32 cta, u32 tid,
                        u32 expected, u32 actual)
{
    tu_puts("TU U09 DIAG ");
    tu_puts(what);
    tu_puts(" card="); tu_print_dec(card);
    tu_puts(" grid="); tu_print_dec(grid);
    tu_puts(" block="); tu_print_dec(block);
    tu_puts(" cta="); tu_print_dec(cta);
    tu_puts(" tid="); tu_print_dec(tid);
    tu_puts(" expected="); tu_print_hex(expected);
    tu_puts(" actual="); tu_print_hex(actual);
    tu_puts("\n");
}

static u32 tu_u09_input_value(u32 card, u32 round, u32 linear)
{
    return card * 10000U + round * 257U + linear * 3U;
}

static u32 tu_u09_expected(u32 card, u32 round, u32 cta,
                           u32 block, u32 tid, bool long_program)
{
    u32 base = cta * block;
    u32 previous = tid >= 32U ? tid - 32U : tid + block - 32U;
    u32 next = tid + 32U < block ? tid + 32U : tid + 32U - block;
    u32 own = tu_u09_input_value(card, round, base + tid);
    u32 value = own + own +
        tu_u09_input_value(card, round, base + previous) +
        tu_u09_input_value(card, round, base + next) +
        2U * (cta + round);

    if (long_program)
        value += 64U * (tid + cta + round + 1U);
    return value;
}

/* The staging page and stack buffers never need to hold a full grid16 array. */
static int tu_u09_prepare(TuRing *ring, DmaBuffer *page, u32 card,
                          u32 grid, u32 block, u32 round)
{
    u32 args[4] = {TU_U09_INPUT, TU_U09_OUTPUT, round, block};
    u32 input[TU_U09_MAX_BLOCK], output[TU_U09_MAX_BLOCK];

    if (tu_unit_copy(ring, page, TU_U09_ARGS, args,
                     sizeof(args), false) != 0)
        return -1;
    for (u32 cta = 0; cta < grid; ++cta) {
        u64 at = (u64)cta * block * sizeof(u32);

        for (u32 tid = 0; tid < block; ++tid) {
            input[tid] = tu_u09_input_value(card, round, cta * block + tid);
            output[tid] = TU_U09_SENTINEL;
        }
        if (tu_unit_copy(ring, page, TU_U09_INPUT + at, input,
                         block * sizeof(u32), false) != 0 ||
            tu_unit_copy(ring, page, TU_U09_OUTPUT + at, output,
                         block * sizeof(u32), false) != 0)
            return -1;
    }
    return 0;
}

static int tu_u09_check_output(TuRing *ring, DmaBuffer *page,
                               u32 card, u32 grid, u32 block,
                               u32 round, bool long_program)
{
    u32 output[TU_U09_MAX_BLOCK];

    for (u32 cta = 0; cta < grid; ++cta) {
        u64 at = (u64)cta * block * sizeof(u32);

        if (tu_unit_copy(ring, page, TU_U09_OUTPUT + at, output,
                         block * sizeof(u32), true) != 0)
            return -1;
        for (u32 tid = 0; tid < block; ++tid) {
            u32 expected = tu_u09_expected(card, round, cta, block,
                                           tid, long_program);

            if (output[tid] == expected)
                continue;
            tu_u09_diag("value", card, grid, block, cta, tid,
                         expected, output[tid]);
            return -1;
        }
    }
    return 0;
}

static int tu_u09_positive(TuRing *ring, DmaBuffer *page, u32 card,
                            u32 grid, u32 block, u32 round,
                            bool long_program)
{
    u32 aborted_before, worker0, worker1, completed;
    u64 irq_before, seqno;
    u64 code = long_program ? TU_U09_CANCEL : TU_U09_CODE;

    mmio_acquire();
    aborted_before = *tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES);
    if (tu_u09_prepare(ring, page, card, grid, block, round) != 0)
        return -1;
    *tu_unit_reg(ring, GPGPU_REG_IRQ_ENABLE) = 0U;
    *tu_unit_reg(ring, GPGPU_REG_IRQ_ACK) =
        GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
    mmio_mb();
    *tu_unit_reg(ring, GPGPU_REG_IRQ_ENABLE) =
        GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
    mmio_mb();
    irq_before = tu_irq_count(card);
    if (tu_dispatch_launch_geometry(ring, code, TU_U09_ARGS,
                                    grid, block, 2U * block * 4U + 4U,
                                    &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0)
        return -1;
    mmio_acquire();
    worker0 = *tu_unit_reg(ring, TU_REG_WORKER0_JOBS);
    worker1 = *tu_unit_reg(ring, TU_REG_WORKER1_JOBS);
    completed = *tu_unit_reg(ring, TU_REG_CTA_COMPLETIONS);
    if (worker0 != (grid + 1U) / 2U || worker1 != grid / 2U ||
        completed != grid ||
        *tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES) !=
            aborted_before) {
        tu_u09_diag("workers", card, grid, block, 0U, 0U,
                     grid, completed);
        return -1;
    }
    for (u32 spin = 0; spin < 1000000U &&
         tu_irq_count(card) == irq_before; ++spin)
        __asm__ volatile("nop");
    if (tu_irq_count(card) == irq_before) {
        tu_u09_diag("irq", card, grid, block, 0U, 0U,
                     1U, 0U);
        return -1;
    }
    return tu_u09_check_output(ring, page, card, grid, block,
                               round, long_program);
}

/* Reset has acknowledged the old workers before this bounded observation. */
static int tu_u09_check_quiet_output(TuRing *ring, DmaBuffer *page)
{
    u32 output[TU_U09_MAX_BLOCK];

    for (u32 cta = 0; cta < TU_U09_MAX_GRID; ++cta) {
        u64 at = (u64)cta * TU_U09_MAX_BLOCK * sizeof(u32);

        for (u32 tid = 0; tid < TU_U09_MAX_BLOCK; ++tid)
            output[tid] = TU_U09_SENTINEL;
        if (tu_unit_copy(ring, page, TU_U09_OUTPUT + at, output,
                         sizeof(output), false) != 0)
            return -1;
    }
    for (u32 pass = 0; pass < 2U; ++pass) {
        for (u32 cta = 0; cta < TU_U09_MAX_GRID; ++cta) {
            u64 at = (u64)cta * TU_U09_MAX_BLOCK * sizeof(u32);

            if (tu_unit_copy(ring, page, TU_U09_OUTPUT + at, output,
                             sizeof(output), true) != 0)
                return -1;
            for (u32 tid = 0; tid < TU_U09_MAX_BLOCK; ++tid) {
                if (output[tid] == TU_U09_SENTINEL)
                    continue;
                tu_u09_diag("late write", 0U, TU_U09_MAX_GRID,
                             TU_U09_MAX_BLOCK, cta, tid,
                             TU_U09_SENTINEL, output[tid]);
                return -1;
            }
        }
    }
    return 0;
}

static int tu_u09_fault(TuRing *ring, DmaBuffer *page)
{
    u64 old_completed, seqno;

    if (tu_u09_prepare(ring, page, 0U, 2U, 128U, 33U) != 0)
        return -1;
    old_completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                                   GPGPU_REG_COMPLETED_SEQ_HI);
    if (tu_dispatch_launch_geometry(ring, TU_U09_FAULT, TU_U09_ARGS,
                                    2U, 128U, 1028U, &seqno) != 0 ||
        tu_unit_expect_fault(ring, seqno, old_completed,
                             GPGPU_ERR_KERNEL_FAULT) != 0)
        return -1;
    return tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
}

static int tu_u09_cancel(TuRing *ring, DmaBuffer *page)
{
    u32 observed = 0;

    for (u32 attempt = 0; attempt < 16U; ++attempt) {
        u32 before, after;
        u64 seqno;

        if (tu_u09_prepare(ring, page, 0U, 16U, 128U,
                           100U + attempt) != 0)
            return -1;
        mmio_acquire();
        before = *tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES);
        if (tu_dispatch_launch_geometry(ring, TU_U09_CANCEL, TU_U09_ARGS,
                                        16U, 128U, 1028U, &seqno) != 0)
            return -1;
        for (u32 spin = 0; spin < 1000000U &&
             !(*tu_unit_reg(ring, GPGPU_REG_GLOBAL_STATUS) &
               GPGPU_STATUS_BUSY); ++spin)
            __asm__ volatile("nop");
        if (tu_ring_reset(ring) != 0)
            return -1;
        mmio_acquire();
        after = *tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES);
        if ((after != before && after != before + 1U) ||
            tu_ring_wait(ring, seqno) == 0)
            return -1;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0)
            return -1;
        mmio_acquire();
        if (*tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES) != after)
            return -1;
        if (after == before + 1U) {
            if (tu_u09_check_quiet_output(ring, page) != 0)
                return -1;
            mmio_acquire();
            if (*tu_unit_reg(ring, TU_REG_RESET_ABORTED_DISPATCHES) !=
                after)
                return -1;
            observed = 1U;
            break;
        }
    }
    if (!observed) {
        tu_puts("TU U09 DIAG cancellation not observed in 16 attempts\n");
        return -1;
    }
    return tu_u09_positive(ring, page, 0U, 16U, 128U, 500U, true);
}

int tu_test_unit09(void)
{
    static const u32 grids[] = {1U, 2U, 7U, 16U};
    static const u32 blocks[] = {32U, 64U, 128U};
    u64 code_bytes = (u64)(tu_gpu_worker_dispatch_end -
                           tu_gpu_worker_dispatch_start);
    u64 cancel_bytes = (u64)(tu_gpu_worker_cancel_end -
                             tu_gpu_worker_cancel_start);
    u64 fault_bytes = (u64)(tu_gpu_worker_fault_end -
                            tu_gpu_worker_fault_start);
    DmaBuffer page = {0};
    u32 count = 0;
    int result = -1;

    if (!code_bytes || code_bytes > TU_DMA_PAGE_BYTES ||
        (code_bytes & 3U) || !cancel_bytes ||
        cancel_bytes > TU_DMA_PAGE_BYTES || (cancel_bytes & 3U) ||
        !fault_bytes || fault_bytes > TU_DMA_PAGE_BYTES ||
        (fault_bytes & 3U) ||
        (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT) ||
        dma_alloc_pages(0, &page) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &tu_u09_rings[card];

        ring->card = &tu_devices[card];
        count = card + 1U;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0 ||
            tu_dispatch_upload(ring, TU_U09_CODE,
                               tu_gpu_worker_dispatch_start,
                               (u32)code_bytes) != 0 ||
            tu_dispatch_upload(ring, TU_U09_CANCEL,
                               tu_gpu_worker_cancel_start,
                               (u32)cancel_bytes) != 0 ||
            tu_dispatch_upload(ring, TU_U09_FAULT,
                               tu_gpu_worker_fault_start,
                               (u32)fault_bytes) != 0)
            goto done;
        *tu_unit_reg(ring, GPGPU_REG_IRQ_ACK) = GPGPU_IRQ_DMA_DONE;
        *tu_unit_reg(ring, GPGPU_REG_IRQ_ENABLE) =
            GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
        mmio_mb();
        for (u32 g = 0; g < sizeof(grids) / sizeof(grids[0]); ++g) {
            for (u32 b = 0; b < sizeof(blocks) / sizeof(blocks[0]); ++b) {
                for (u32 round = 1U; round <= 2U; ++round) {
                    if (tu_u09_positive(ring, &page, card, grids[g],
                                        blocks[b], round, false) != 0)
                        goto done;
                }
            }
        }
    }
    if (tu_u09_fault(&tu_u09_rings[0], &page) != 0 ||
        tu_u09_cancel(&tu_u09_rings[0], &page) != 0)
        goto done;
    tu_puts("TU U09 CHECK cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" dual workers, CTA-private shared, reset abort and recovery\n");
    result = 0;
done:
    if (tu_unit_reset_all(tu_u09_rings, count, &page) != 0)
        result = -1;
    return result;
}
