#include "tu_test_support.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_shared_barrier_start[], tu_gpu_shared_barrier_end[];
extern const u8 tu_gpu_barrier_probe_start[], tu_gpu_barrier_probe_end[];

#define TU_U06_SHARED_CODE 0x90000U
#define TU_U06_SHARED_ARGS 0x91000U
#define TU_U06_INPUT       0x92000U
#define TU_U06_OUTPUT      0x93000U
#define TU_U06_PROBE_CODE  0x94000U
#define TU_U06_PROBE_ARGS  0x95000U
#define TU_U06_PROBE_OUT   0x96000U
#define TU_U06_BAD_CODE    0x97000U
#define TU_U06_MAX_THREADS 128U

static TuRing tu_u06_rings[TU_CARD_COUNT];

static void tu_u06_diag(u32 card, u32 block, u32 round, u32 item,
                        u32 expected, u32 actual)
{
    tu_puts("TU U08 DIAG card=");
    tu_print_dec(card);
    tu_puts(" block=");
    tu_print_dec(block);
    tu_puts(" round=");
    tu_print_dec(round);
    tu_puts(" item=");
    tu_print_dec(item);
    tu_puts(" expected=");
    tu_print_hex(expected);
    tu_puts(" actual=");
    tu_print_hex(actual);
    tu_puts("\n");
}

static int tu_u06_shared(TuRing *ring, DmaBuffer *page, u32 card,
                         u32 block, u32 round)
{
    u32 args[3] = {TU_U06_INPUT, TU_U06_OUTPUT, block / 32U};
    u32 input[TU_U06_MAX_THREADS], output[TU_U06_MAX_THREADS];
    u32 warps = block / 32U;
    u64 seqno;

    for (u32 tid = 0; tid < block; ++tid) {
        input[tid] = card * 10000U + round * 317U +
                     (tid / 32U) * 97U + (tid & 31U) * 3U;
        output[tid] = 0xdeadbeefU;
    }
    if (tu_unit_copy(ring, page, TU_U06_SHARED_ARGS, args,
                     sizeof(args), false) != 0 ||
        tu_unit_copy(ring, page, TU_U06_INPUT, input,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U06_OUTPUT, output,
                     block * sizeof(u32), false) != 0 ||
        tu_dispatch_launch_geometry(ring, TU_U06_SHARED_CODE,
                     TU_U06_SHARED_ARGS, 1U, block,
                     2U * block * sizeof(u32), &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0 ||
        tu_unit_copy(ring, page, TU_U06_OUTPUT, output,
                     block * sizeof(u32), true) != 0)
        return -1;
    for (u32 tid = 0; tid < block; ++tid) {
        u32 warp = tid / 32U, lane = tid & 31U;
        u32 next = (warp + 1U) % warps;
        u32 expected = input[next * 32U + lane] + input[tid];

        if (output[tid] != expected) {
            tu_u06_diag(card, block, round, tid, expected, output[tid]);
            return -1;
        }
    }
    return 0;
}

static int tu_u06_probe(TuRing *ring, DmaBuffer *page, u32 card,
                        u32 block, u32 round)
{
    u32 bias = card * 1000U + round * 71U + block;
    u32 args[3] = {TU_U06_PROBE_OUT, bias, block / 32U};
    u32 output[TU_U06_MAX_THREADS];
    u32 warps = block / 32U;
    u64 seqno;

    for (u32 tid = 0; tid < block; ++tid)
        output[tid] = 0xdeadbeefU;
    if (tu_unit_copy(ring, page, TU_U06_PROBE_ARGS, args,
                     sizeof(args), false) != 0 ||
        tu_unit_copy(ring, page, TU_U06_PROBE_OUT, output,
                     block * sizeof(u32), false) != 0 ||
        tu_dispatch_launch_geometry(ring, TU_U06_PROBE_CODE,
                     TU_U06_PROBE_ARGS, 1U, block,
                     block * sizeof(u32) + sizeof(u32), &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0 ||
        tu_unit_copy(ring, page, TU_U06_PROBE_OUT, output,
                     block * sizeof(u32), true) != 0)
        return -1;
    for (u32 tid = 0; tid < block; ++tid) {
        u32 warp = tid / 32U, lane = tid & 31U;
        u32 prior = (warp + warps - 1U) % warps;
        u32 expected = bias + prior * 256U + lane + 1U;

        if (output[tid] != expected) {
            tu_u06_diag(card, block, round, tid, expected, output[tid]);
            return -1;
        }
    }
    return 0;
}

static int tu_u06_bad(TuRing *ring, u32 item, const u32 *words,
                      u32 count, u32 shared)
{
    u64 completed, seqno;

    if (tu_dispatch_upload(ring, TU_U06_BAD_CODE, (const u8 *)words,
                           count * sizeof(u32)) != 0)
        return -1;
    completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                              GPGPU_REG_COMPLETED_SEQ_HI);
    if (tu_dispatch_launch_geometry(ring, TU_U06_BAD_CODE,
                                    TU_U06_SHARED_ARGS, 1U, 32U,
                                    shared, &seqno) != 0 ||
        tu_unit_expect_fault(ring, seqno, completed,
                             GPGPU_ERR_KERNEL_FAULT) != 0) {
        tu_puts("TU U08 DIAG invalid-program item=");
        tu_print_dec(item);
        tu_puts("\n");
        return -1;
    }
    return tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                        TU_RING_ENTRIES);
}

static int tu_u06_negatives(TuRing *ring)
{
    static const u32 invalid[][6] = {
        {0x0000302bU}, /* custom-1 funct3=3 */
        {0x000000abU}, /* BAR rd=x1 */
        {0x0000802bU}, /* BAR rs1=x1 */
        {0x0010002bU}, /* BAR rs2=x1 */
        {0x0200002bU}, /* BAR funct7=1 */
        {0x00200e93U, 0x000e9f2bU}, /* LDS.W shared+2 */
        {0x08000e93U, 0x000e9f2bU}, /* LDS.W beyond 128 bytes */
        {0x00200e93U, 0x01fea02bU}, /* STS.W shared+2 */
        {0x08000e93U, 0x01fea02bU}, /* STS.W beyond 128 bytes */
        {0x0000202bU}, /* STS.W with shared size zero */
        {0xf14022f3U, 0x0012f313U, 0x00030463U,
         0x00100073U, 0x0000002bU, 0x00100073U},
         /* odd lanes EBREAK; even lanes can never finish BAR */
        {0xf14022f3U, 0x0012f313U, 0x00030463U,
         0x0000002bU, 0x0000002bU, 0x00100073U},
         /* two paths arrive at distinct BAR sites in one generation */
    };

    for (u32 item = 0; item < sizeof(invalid) / sizeof(invalid[0]);
         ++item) {
        u32 count = item >= 5U && item <= 8U ? 2U :
                    item >= 10U ? 6U : 1U;
        u32 shared = item == 9U ? 0U : 128U;

        if (tu_u06_bad(ring, item, invalid[item], count, shared) != 0)
            return -1;
    }
    return 0;
}

int tu_test_unit08(void)
{
    u64 shared_bytes = (u64)(tu_gpu_shared_barrier_end -
                             tu_gpu_shared_barrier_start);
    u64 probe_bytes = (u64)(tu_gpu_barrier_probe_end -
                            tu_gpu_barrier_probe_start);
    DmaBuffer page = {0};
    u32 count = 0;
    int result = -1;

    if (!shared_bytes || shared_bytes > TU_DMA_PAGE_BYTES ||
        (shared_bytes & 3U) || !probe_bytes ||
        probe_bytes > TU_DMA_PAGE_BYTES || (probe_bytes & 3U) ||
        (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT) ||
        dma_alloc_pages(0, &page) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &tu_u06_rings[card];
        u64 irq_before;

        ring->card = &tu_devices[card];
        count = card + 1U;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0 ||
            tu_dispatch_upload(ring, TU_U06_SHARED_CODE,
                tu_gpu_shared_barrier_start, (u32)shared_bytes) != 0 ||
            tu_dispatch_upload(ring, TU_U06_PROBE_CODE,
                tu_gpu_barrier_probe_start, (u32)probe_bytes) != 0) {
            tu_puts("TU U08 DIAG setup card=");
            tu_print_dec(card);
            tu_puts("\n");
            goto done;
        }
        *tu_unit_reg(ring, GPGPU_REG_IRQ_ACK) = GPGPU_IRQ_DMA_DONE;
        *tu_unit_reg(ring, GPGPU_REG_IRQ_ENABLE) =
            GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
        mmio_mb();
        irq_before = tu_irq_count(card);
        for (u32 block = 32U; block <= TU_U06_MAX_THREADS; block += 32U) {
            for (u32 round = 1U; round <= 2U; ++round) {
                if (tu_u06_shared(ring, &page, card, block, round) != 0) {
                    tu_puts("TU U08 DIAG positive card=");
                    tu_print_dec(card);
                    tu_puts(" block=");
                    tu_print_dec(block);
                    tu_puts(" round=");
                    tu_print_dec(round);
                    tu_puts("\n");
                    goto done;
                }
            }
            /* Probe twice with no other dispatch/reset between the two. */
            for (u32 round = 1U; round <= 2U; ++round) {
                if (tu_u06_probe(ring, &page, card, block, round) != 0) {
                    tu_puts("TU U08 DIAG zero-probe card=");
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
            tu_puts("TU U08 DIAG kernel-irq card=");
            tu_print_dec(card);
            tu_puts("\n");
            goto done;
        }
    }
    if (tu_u06_negatives(&tu_u06_rings[0]) != 0)
        goto done;
    tu_puts("TU U08 CHECK cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" CTA shared, two barriers, geometry and faults\n");
    result = 0;
done:
    return tu_unit_reset_all(tu_u06_rings, count, &page) == 0 ?
           result : -1;
}
