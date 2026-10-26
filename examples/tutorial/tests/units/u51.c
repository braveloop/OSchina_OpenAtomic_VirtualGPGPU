#include "tu_test_support.h"

#define U51_GEMV 0xb0000U
#define U51_SWIGLU 0xb1000U
#define U51_RESIDUAL 0xb2000U
#define U51_ARGS 0xb3000U
#define U51_X 0xb4000U
#define U51_WG 0xb5000U
#define U51_WU 0xb6000U
#define U51_WD 0xb7000U
#define U51_GATE 0xb8000U
#define U51_UP 0xb9000U
#define U51_MID 0xba000U
#define U51_DOWN 0xbb000U
#define U51_SKIP 0xbc000U
#define U51_OUT 0xbd000U
#define U51_POISON 0xdeadbeefU

extern const u8 tu_gpu_gemv_fp32_start[], tu_gpu_gemv_fp32_end[];
extern const u8 tu_gpu_swiglu_fp32_start[], tu_gpu_swiglu_fp32_end[];
extern const u8 tu_gpu_residual_add_start[], tu_gpu_residual_add_end[];

static TuRing rings[TU_CARD_COUNT];
static u32 input[7U], weight_gate[7U * 33U], weight_up[7U * 33U];
static u32 weight_down[33U * 7U];
static u32 gate[33U + 4U], up[33U + 4U], mid[33U + 4U];
static u32 down[7U + 4U], skip[7U], output[7U + 4U];

static int near_positive(u32 actual, u32 expected)
{
    if ((actual & 0x80000000U) || (actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    return actual >= expected ? actual - expected <= 512U :
                                expected - actual <= 512U;
}

static int launch(TuRing *ring, DmaBuffer *page, u32 code,
                  const u32 *args, u32 words, u32 grid)
{
    u64 seqno;
    return tu_unit_copy(ring, page, U51_ARGS, (void *)args,
                        words * 4U, false) ||
           tu_dispatch_launch_geometry(ring, code, U51_ARGS,
                                       grid, 32U, 0U, &seqno) ||
           tu_ring_wait(ring, seqno) ? -1 : 0;
}

static int one_shape(TuRing *ring, DmaBuffer *page, u32 hidden)
{
    u32 gate_args[7U] = {U51_WG, U51_X, 0U, U51_GATE,
                         7U, hidden, 0U};
    u32 up_args[7U] = {U51_WU, U51_X, 0U, U51_UP,
                       7U, hidden, 0U};
    u32 silu_args[5U] = {U51_GATE, U51_UP, U51_MID, hidden,
                         0x3f800000U};
    u32 down_args[7U] = {U51_WD, U51_MID, 0U, U51_DOWN,
                         hidden, 7U, 0U};
    u32 residual_args[4U] = {U51_DOWN, U51_SKIP, U51_OUT, 7U};

    for (u32 i = 0; i < 7U; ++i) {
        input[i] = i ? 0U : 0x3f800000U;
        skip[i] = 0x40400000U;
        down[i] = output[i] = U51_POISON;
    }
    for (u32 i = 7U; i < 11U; ++i)
        down[i] = output[i] = U51_POISON;
    for (u32 i = 0; i < hidden + 4U; ++i)
        gate[i] = up[i] = mid[i] = U51_POISON;
    for (u32 row = 0; row < 7U; ++row)
        for (u32 col = 0; col < hidden; ++col) {
            weight_gate[row * hidden + col] =
                row ? 0U : 0x3f800000U;
            weight_up[row * hidden + col] =
                row ? 0U : 0x40000000U;
        }
    for (u32 row = 0; row < hidden; ++row)
        for (u32 col = 0; col < 7U; ++col)
            weight_down[row * 7U + col] =
                row ? 0U : 0x3f800000U;
    if (tu_unit_copy(ring, page, U51_X, input, sizeof(input), false) ||
        tu_unit_copy(ring, page, U51_WG, weight_gate,
                     7U * hidden * 4U, false) ||
        tu_unit_copy(ring, page, U51_WU, weight_up,
                     7U * hidden * 4U, false) ||
        tu_unit_copy(ring, page, U51_WD, weight_down,
                     hidden * 7U * 4U, false) ||
        tu_unit_copy(ring, page, U51_GATE, gate,
                     (hidden + 4U) * 4U, false) ||
        tu_unit_copy(ring, page, U51_UP, up,
                     (hidden + 4U) * 4U, false) ||
        tu_unit_copy(ring, page, U51_MID, mid,
                     (hidden + 4U) * 4U, false) ||
        tu_unit_copy(ring, page, U51_DOWN, down,
                     sizeof(down), false) ||
        tu_unit_copy(ring, page, U51_SKIP, skip,
                     sizeof(skip), false) ||
        tu_unit_copy(ring, page, U51_OUT, output,
                     sizeof(output), false))
        return -1;
    if (launch(ring, page, U51_GEMV, gate_args, 7U,
               (hidden + 31U) / 32U) ||
        launch(ring, page, U51_GEMV, up_args, 7U,
               (hidden + 31U) / 32U) ||
        tu_unit_copy(ring, page, U51_GATE, gate,
                     (hidden + 4U) * 4U, true) ||
        tu_unit_copy(ring, page, U51_UP, up,
                     (hidden + 4U) * 4U, true))
        return -1;
    for (u32 i = 0; i < hidden + 4U; ++i)
        if (gate[i] != (i < hidden ? 0x3f800000U : U51_POISON) ||
            up[i] != (i < hidden ? 0x40000000U : U51_POISON))
            return -1;
    if (launch(ring, page, U51_SWIGLU, silu_args, 5U,
               (hidden + 31U) / 32U) ||
        tu_unit_copy(ring, page, U51_MID, mid,
                     (hidden + 4U) * 4U, true))
        return -1;
    for (u32 i = 0; i < hidden + 4U; ++i)
        if (i < hidden ? !near_positive(mid[i], 0x3fbb26a8U) :
                         mid[i] != U51_POISON)
            return -1;
    if (launch(ring, page, U51_GEMV, down_args, 7U, 1U) ||
        tu_unit_copy(ring, page, U51_DOWN, down,
                     sizeof(down), true))
        return -1;
    for (u32 i = 0; i < 11U; ++i)
        if (i < 7U ? !near_positive(down[i], 0x3fbb26a8U) :
                     down[i] != U51_POISON)
            return -1;
    if (launch(ring, page, U51_RESIDUAL, residual_args, 4U, 1U) ||
        tu_unit_copy(ring, page, U51_OUT, output,
                     sizeof(output), true))
        return -1;
    for (u32 i = 0; i < 11U; ++i)
        if (i < 7U ? !near_positive(output[i], 0x408ec9aaU) :
                     output[i] != U51_POISON)
            return -1;
    return 0;
}

int tu_test_unit51(void)
{
    DmaBuffer page = {0};
    static const struct {
        u32 address;
        const u8 *start;
        const u8 *end;
    } kernels[] = {
        {U51_GEMV, tu_gpu_gemv_fp32_start, tu_gpu_gemv_fp32_end},
        {U51_SWIGLU, tu_gpu_swiglu_fp32_start,
         tu_gpu_swiglu_fp32_end},
        {U51_RESIDUAL, tu_gpu_residual_add_start,
         tu_gpu_residual_add_end},
    };
    u32 count = 0, shape = 0;
    int result = -1;

    if (tu_run_user_unit(51U) || dma_alloc_pages(0, &page))
        goto done;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &rings[card];
        ring->card = &tu_devices[card];
        count = card + 1U;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES))
            goto done;
        for (u32 index = 0; index < sizeof(kernels) / sizeof(kernels[0]);
             ++index) {
            u64 bytes = kernels[index].end - kernels[index].start;
            if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
                tu_dispatch_upload(ring, kernels[index].address,
                                   kernels[index].start, (u32)bytes))
                goto done;
        }
        for (shape = 0; shape < 2U; ++shape)
            if (one_shape(ring, &page, shape ? 33U : 31U))
                goto done;
    }
    tu_puts("TU U51 CHECK launches=5 gate=1 up=1 swiglu=1 down=1 residual=1 tails=2\n");
    result = 0;
done:
    if (result) {
        tu_puts("TU U51 DIAG card="); tu_print_dec(count);
        tu_puts(" shape="); tu_print_dec(shape);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) ? -1 : result;
}
