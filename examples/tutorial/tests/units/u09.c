#include "tu_test_support.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_scoreboard_dependency_start[];
extern const u8 tu_gpu_scoreboard_dependency_end[];
extern const u8 tu_gpu_scoreboard_progress_start[];
extern const u8 tu_gpu_scoreboard_progress_end[];

#define TU_U07_DEP_CODE    0xa0000U
#define TU_U07_PROGRESS_CODE 0xa1000U
#define TU_U07_ARGS        0xa2000U
#define TU_U07_INPUT       0xa3000U
#define TU_U07_OUTPUT      0xa4000U
#define TU_U07_BAD_CODE    0xa5000U
#define TU_U07_MAX_THREADS 128U

static TuRing tu_u07_rings[TU_CARD_COUNT];

static void tu_u07_diag(const char *reason, u32 card, u32 block,
                        u32 round, u32 lane, u32 expected, u32 actual)
{
    tu_puts("TU U09 DIAG ");
    tu_puts(reason);
    tu_puts(" card=");
    tu_print_dec(card);
    tu_puts(" block=");
    tu_print_dec(block);
    tu_puts(" round=");
    tu_print_dec(round);
    tu_puts(" lane=");
    tu_print_dec(lane);
    tu_puts(" expected=");
    tu_print_hex(expected);
    tu_puts(" actual=");
    tu_print_hex(actual);
    tu_puts("\n");
}

static int tu_u07_check_stats(TuRing *ring, u32 block, bool dependency,
                              u32 card, u32 round)
{
    u32 loads, waits, other, cycles, issues;
    u32 expected = block * (dependency ? 8U : 3U);

    mmio_acquire();
    loads = *tu_unit_reg(ring, TU_REG_LOAD_COMPLETIONS);
    waits = *tu_unit_reg(ring, TU_REG_SCOREBOARD_WAITS);
    other = *tu_unit_reg(ring, TU_REG_OTHER_WARP_PROGRESS);
    cycles = *tu_unit_reg(ring, TU_REG_MODEL_CYCLES);
    issues = *tu_unit_reg(ring, TU_REG_SIMT_ISSUES);
    if (loads != expected || !waits || !issues || cycles < issues ||
        cycles > 1000000U ||
        (!dependency && ((block == 32U && other) ||
                         (block > 32U && !other))) ||
        (dependency && block == 32U && other)) {
        tu_puts("TU U09 DIAG stats card=");
        tu_print_dec(card);
        tu_puts(" block=");
        tu_print_dec(block);
        tu_puts(" round=");
        tu_print_dec(round);
        tu_puts(" kind=");
        tu_print_dec(dependency ? 1U : 2U);
        tu_puts(" loads/waits/other/cycles/issues=");
        tu_print_hex(loads);
        tu_puts("/");
        tu_print_hex(waits);
        tu_puts("/");
        tu_print_hex(other);
        tu_puts("/");
        tu_print_hex(cycles);
        tu_puts("/");
        tu_print_hex(issues);
        tu_puts("\n");
        return -1;
    }
    return 0;
}

static int tu_u07_positive(TuRing *ring, DmaBuffer *page, u32 card,
                           u32 block, u32 round, bool dependency)
{
    u32 args[2] = {TU_U07_INPUT, TU_U07_OUTPUT};
    u32 input[TU_U07_MAX_THREADS], output[TU_U07_MAX_THREADS];
    u64 seqno;

    for (u32 tid = 0; tid < block; ++tid) {
        input[tid] = card * 10000U + round * 111U + tid * 3U;
        output[tid] = 0xdeadbeefU;
    }
    if (tu_unit_copy(ring, page, TU_U07_ARGS, args,
                     sizeof(args), false) != 0 ||
        tu_unit_copy(ring, page, TU_U07_INPUT, input,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U07_OUTPUT, output,
                     block * sizeof(u32), false) != 0 ||
        tu_dispatch_launch_geometry(ring,
            dependency ? TU_U07_DEP_CODE : TU_U07_PROGRESS_CODE,
            TU_U07_ARGS, 1U, block, 0U, &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0 ||
        tu_u07_check_stats(ring, block, dependency, card, round) != 0 ||
        tu_unit_copy(ring, page, TU_U07_OUTPUT, output,
                     block * sizeof(u32), true) != 0)
        return -1;
    for (u32 tid = 0; tid < block; ++tid) {
        u32 expected = dependency ? 2U * input[tid] + tid + 19U :
                                    input[tid] + tid + 3U;

        if (output[tid] != expected) {
            tu_u07_diag(dependency ? "dependency" : "progress",
                        card, block, round, tid, expected, output[tid]);
            return -1;
        }
    }
    return 0;
}

static int tu_u07_fault(TuRing *ring, u32 item, const u32 *words,
                        u32 word_count)
{
    u64 completed, seqno;

    if (tu_dispatch_upload(ring, TU_U07_BAD_CODE, (const u8 *)words,
                           word_count * sizeof(u32)) != 0)
        return -1;
    completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                              GPGPU_REG_COMPLETED_SEQ_HI);
    if (tu_dispatch_launch_geometry(ring, TU_U07_BAD_CODE,
                                    TU_U07_ARGS, 1U, 32U, 0U,
                                    &seqno) != 0 ||
        tu_unit_expect_fault(ring, seqno, completed,
                             GPGPU_ERR_KERNEL_FAULT) != 0) {
        tu_puts("TU U09 DIAG fault item=");
        tu_print_dec(item);
        tu_puts("\n");
        return -1;
    }
    mmio_acquire();
    if (item == 3U && *tu_unit_reg(ring, TU_REG_LOAD_COMPLETIONS)) {
        tu_puts("TU U09 DIAG pending-fault completed before reset\n");
        return -1;
    }
    if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                     TU_RING_ENTRIES) != 0 ||
        *tu_unit_reg(ring, TU_REG_LOAD_COMPLETIONS) ||
        *tu_unit_reg(ring, TU_REG_SCOREBOARD_WAITS) ||
        *tu_unit_reg(ring, TU_REG_OTHER_WARP_PROGRESS) ||
        *tu_unit_reg(ring, TU_REG_MODEL_CYCLES)) {
        tu_puts("TU U09 DIAG reset-stats item=");
        tu_print_dec(item);
        tu_puts("\n");
        return -1;
    }
    return 0;
}

static int tu_u07_negatives(TuRing *ring, DmaBuffer *page)
{
    static const u32 bad[][2] = {
        {0x00200293U, 0x0002a303U}, /* LW from misaligned offset 2 */
        {0xfff00293U, 0x0002a303U}, /* 0xffffffff: tail and alignment */
        {0x00003303U},              /* RV64 LD funct3=3, invalid RV32 */
        {0x00052283U, 0xffffffffU}, /* valid LW before illegal encoding */
    };

    for (u32 item = 0; item < sizeof(bad) / sizeof(bad[0]); ++item) {
        if (tu_u07_fault(ring, item, bad[item], item == 2U ? 1U : 2U))
            return -1;
    }
    return tu_u07_positive(ring, page, 0U, 32U, 3U, true);
}

int tu_test_unit09(void)
{
    u64 dep_bytes = (u64)(tu_gpu_scoreboard_dependency_end -
                          tu_gpu_scoreboard_dependency_start);
    u64 progress_bytes = (u64)(tu_gpu_scoreboard_progress_end -
                               tu_gpu_scoreboard_progress_start);
    DmaBuffer page = {0};
    u32 count = 0;
    int result = -1;

    if (!dep_bytes || dep_bytes > TU_DMA_PAGE_BYTES || (dep_bytes & 3U) ||
        !progress_bytes || progress_bytes > TU_DMA_PAGE_BYTES ||
        (progress_bytes & 3U) ||
        (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT) ||
        dma_alloc_pages(0, &page) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &tu_u07_rings[card];
        u64 irq_before;

        ring->card = &tu_devices[card];
        count = card + 1U;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0 ||
            tu_dispatch_upload(ring, TU_U07_DEP_CODE,
                tu_gpu_scoreboard_dependency_start, (u32)dep_bytes) != 0 ||
            tu_dispatch_upload(ring, TU_U07_PROGRESS_CODE,
                tu_gpu_scoreboard_progress_start,
                (u32)progress_bytes) != 0) {
            tu_puts("TU U09 DIAG setup card=");
            tu_print_dec(card);
            tu_puts("\n");
            goto done;
        }
        *tu_unit_reg(ring, GPGPU_REG_IRQ_ACK) = GPGPU_IRQ_DMA_DONE;
        *tu_unit_reg(ring, GPGPU_REG_IRQ_ENABLE) =
            GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
        mmio_mb();
        irq_before = tu_irq_count(card);
        for (u32 block = 32U; block <= TU_U07_MAX_THREADS;
             block *= 2U) {
            for (u32 round = 1U; round <= 2U; ++round) {
                if (tu_u07_positive(ring, &page, card, block,
                                    round, true) != 0 ||
                    tu_u07_positive(ring, &page, card, block,
                                    round, false) != 0) {
                    tu_puts("TU U09 DIAG positive card=");
                    tu_print_dec(card);
                    tu_puts(" block=");
                    tu_print_dec(block);
                    tu_puts(" round=");
                    tu_print_dec(round);
                    tu_puts("\n");
                    goto done;
                }
            }
        }
        for (u32 spin = 0; spin < 1000000U &&
             tu_irq_count(card) == irq_before; ++spin)
            __asm__ volatile("nop");
        if (tu_irq_count(card) == irq_before) {
            tu_puts("TU U09 DIAG kernel-irq card=");
            tu_print_dec(card);
            tu_puts("\n");
            goto done;
        }
    }
    if (tu_u07_negatives(&tu_u07_rings[0], &page) != 0)
        goto done;
    tu_puts("TU U09 CHECK cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" pending LW, register dependencies and warp progress\n");
    result = 0;
done:
    return tu_unit_reset_all(tu_u07_rings, count, &page) == 0 ?
           result : -1;
}
