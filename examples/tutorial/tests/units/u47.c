#include "tu_test_support.h"

#ifndef TU_TRACE
#define TU_TRACE 0
#endif

#define TU_U45_CODE 0xb0000U
#define TU_U45_ARGS 0xb1000U
#define TU_U45_INPUT 0xb2000U
#define TU_U45_OUTPUT 0xb3000U

extern const u8 tu_gpu_cycle_probe_start[];
extern const u8 tu_gpu_cycle_probe_end[];

static TuRing rings[TU_CARD_COUNT];
static u32 input[32], output[32];

#define TU_U45_STEP(number, expression) do { \
    phase = (number); \
    if ((expression) != 0) \
        goto done; \
} while (0)

int tu_test_unit47(void)
{
    DmaBuffer page = {0};
    u32 args[2] = {TU_U45_INPUT, TU_U45_OUTPUT};
    u64 bytes = tu_gpu_cycle_probe_end - tu_gpu_cycle_probe_start;
    u32 count = 0, phase = 0, failed_lane = 0;
    int result = -1;

    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT))
        return -1;
    phase = 1;
    if (tu_run_user_unit(47U) != 0)
        goto done;
    phase = 2;
    if (dma_alloc_pages(0, &page) != 0)
        goto done;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &rings[card];
        u64 seqno;

        ring->card = &tu_devices[card];
        count = card + 1U;
        for (u32 lane = 0; lane < 32U; ++lane) {
            input[lane] = 45U + card * 100U + lane * 3U;
            output[lane] = 0xdeadbeefU;
        }
        TU_U45_STEP(3, tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                                   TU_RING_ENTRIES));
        TU_U45_STEP(4, tu_dispatch_upload(ring, TU_U45_CODE,
                     tu_gpu_cycle_probe_start, (u32)bytes));
        TU_U45_STEP(5, tu_unit_copy(ring, &page, TU_U45_ARGS, args,
                                    sizeof(args), false));
        TU_U45_STEP(6, tu_unit_copy(ring, &page, TU_U45_INPUT, input,
                                    sizeof(input), false));
        TU_U45_STEP(7, tu_unit_copy(ring, &page, TU_U45_OUTPUT, output,
                                    sizeof(output), false));
        TU_U45_STEP(8, tu_dispatch_launch_geometry(ring, TU_U45_CODE,
                     TU_U45_ARGS, 1U, 32U, 0U, &seqno));
        TU_U45_STEP(9, tu_ring_wait(ring, seqno));
        TU_U45_STEP(10, tu_unit_copy(ring, &page, TU_U45_OUTPUT, output,
                                     sizeof(output), true));
        for (u32 lane = 0; lane < 32U; ++lane)
            if (output[lane] != 2U * input[lane] + lane + 7U) {
                phase = 11;
                failed_lane = lane;
                goto done;
            }
    }
#if TU_TRACE
    tu_puts("TU U47 CYCLE ON version=2 cards=");
#else
    tu_puts("TU U47 CYCLE OFF version=2 cards=");
#endif
    tu_print_dec(tu_device_count);
    tu_puts("\nTU U47 CHECK single-cta=1 lanes=32 numeric=1\n");
    result = 0;
done:
    if (result != 0) {
        tu_puts("TU U47 DIAG phase="); tu_print_dec(phase);
        tu_puts(" card="); tu_print_dec(count ? count - 1U : 0U);
        tu_puts(" lane="); tu_print_dec(failed_lane);
        tu_puts(" actual="); tu_print_hex(output[failed_lane]);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) == 0 ? result : -1;
}
