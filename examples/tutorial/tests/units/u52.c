#include "tu_test_support.h"
#include "u52_fixture_generated.h"

#define U52_CODE 0xb0000U
#define U52_ARGS 0xb1000U
#define U52_WEIGHT 0xb2000U
#define U52_INPUT 0xb3000U
#define U52_BIAS 0xb4000U
#define U52_OUTPUT 0xb5000U
#define U52_POISON 0xdeadbeefU

extern const u8 tu_gpu_gemv_fp32_start[], tu_gpu_gemv_fp32_end[];
static TuRing rings[TU_CARD_COUNT];
static u32 input[3U] = {0x3f800000U, 0x3f800000U, 0x3f800000U};
static u32 output[6U];

int tu_test_unit52(void)
{
    DmaBuffer page = {0};
    u32 args[7U] = {U52_WEIGHT, U52_INPUT, U52_BIAS,
                    U52_OUTPUT, 3U, 2U, 1U};
    u64 bytes = tu_gpu_gemv_fp32_end - tu_gpu_gemv_fp32_start;
    u32 count = 0;
    int result = -1;

    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        tu_run_user_unit(52U) || dma_alloc_pages(0, &page))
        goto done;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &rings[card];
        u64 seqno;
        ring->card = &tu_devices[card];
        count = card + 1U;
        for (u32 i = 0; i < 6U; ++i)
            output[i] = U52_POISON;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) ||
            tu_dispatch_upload(ring, U52_CODE,
                               tu_gpu_gemv_fp32_start, (u32)bytes) ||
            tu_unit_copy(ring, &page, U52_ARGS, args,
                         sizeof(args), false) ||
            tu_unit_copy(ring, &page, U52_WEIGHT,
                         (void *)tu_u50_weight,
                         sizeof(tu_u50_weight), false) ||
            tu_unit_copy(ring, &page, U52_INPUT, input,
                         sizeof(input), false) ||
            tu_unit_copy(ring, &page, U52_BIAS,
                         (void *)tu_u50_bias,
                         sizeof(tu_u50_bias), false) ||
            tu_unit_copy(ring, &page, U52_OUTPUT, output,
                         sizeof(output), false) ||
            tu_dispatch_launch_geometry(ring, U52_CODE, U52_ARGS,
                                        1U, 32U, 0U, &seqno) ||
            tu_ring_wait(ring, seqno) ||
            tu_unit_copy(ring, &page, U52_OUTPUT, output,
                         sizeof(output), true))
            goto done;
        if (output[0] != 0x40c00000U ||
            output[1] != 0x41700000U)
            goto done;
        for (u32 i = 2U; i < 6U; ++i)
            if (output[i] != U52_POISON)
                goto done;
    }
    tu_puts("TU U52 CHECK parser=offline fixture=bf16-transpose upload=1 gemv=1 guards=1\n");
    result = 0;
done:
    if (result) {
        tu_puts("TU U52 DIAG card="); tu_print_dec(count);
        tu_puts(" y0="); tu_print_hex(output[0]);
        tu_puts(" y1="); tu_print_hex(output[1]);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) ? -1 : result;
}
