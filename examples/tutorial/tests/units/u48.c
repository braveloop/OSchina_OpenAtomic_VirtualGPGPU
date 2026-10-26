#include "tu_test_support.h"

#define U48_CODE 0xb0000U
#define U48_ARGS 0xb1000U
#define U48_W 0xb2000U
#define U48_X 0xb5000U
#define U48_B 0xb6000U
#define U48_Y 0xb7000U
#define U48_MAX_N 65U
#define U48_MAX_K 33U
#define U48_POISON 0xdeadbeefU

extern const u8 tu_gpu_gemv_fp32_start[], tu_gpu_gemv_fp32_end[];

static TuRing rings[TU_CARD_COUNT];
static u32 weights[U48_MAX_K * U48_MAX_N];
static u32 input[U48_MAX_K];
static u32 bias[U48_MAX_N];
static u32 output[U48_MAX_N + 4U];

static int copy_span(TuRing *ring, DmaBuffer *page, u32 addr,
                     void *data, u32 bytes, bool from_vram)
{
    u8 *cursor = data;
    for (u32 at = 0; at < bytes;) {
        u32 part = bytes - at;
        if (part > TU_DMA_PAGE_BYTES)
            part = TU_DMA_PAGE_BYTES;
        if (tu_unit_copy(ring, page, addr + at, cursor + at,
                         part, from_vram) != 0)
            return -1;
        at += part;
    }
    return 0;
}

/* q denotes exact integer quarters; the fixture never needs CPU floating point. */
static u32 quarter_bits(u32 q)
{
    u32 top = 0, mantissa;
    if (!q)
        return 0;
    while ((q >> (top + 1U)) != 0U)
        ++top;
    mantissa = (q << (23U - top)) & 0x7fffffU;
    return ((top + 125U) << 23) | mantissa;
}

static int one_shape(TuRing *ring, DmaBuffer *page, u32 k, u32 n,
                     u32 with_bias, u32 card)
{
    u32 args[7] = {U48_W, U48_X, U48_B, U48_Y, k, n, with_bias};
    u64 seqno;
    for (u32 row = 0; row < k; ++row) {
        input[row] = row % 3U == 0U ? 0x3f800000U :
                     row % 3U == 1U ? 0x40000000U : 0x40400000U;
        for (u32 col = 0; col < n; ++col)
            weights[row * n + col] =
                quarter_bits((col + card) % 5U + 1U);
    }
    for (u32 col = 0; col < n; ++col)
        bias[col] = quarter_bits(2U * (col % 3U));
    for (u32 col = 0; col < n + 4U; ++col)
        output[col] = U48_POISON;
    if (tu_unit_copy(ring, page, U48_ARGS, args, sizeof(args), false) ||
        copy_span(ring, page, U48_W, weights, k * n * 4U, false) ||
        tu_unit_copy(ring, page, U48_X, input, k * 4U, false) ||
        tu_unit_copy(ring, page, U48_B, bias, n * 4U, false) ||
        tu_unit_copy(ring, page, U48_Y, output, (n + 4U) * 4U, false) ||
        tu_dispatch_launch_geometry(ring, U48_CODE, U48_ARGS,
                                    (n + 31U) / 32U, 32U, 0U, &seqno) ||
        tu_ring_wait(ring, seqno) ||
        tu_unit_copy(ring, page, U48_Y, output, (n + 4U) * 4U, true))
        return -1;
    for (u32 col = 0; col < n; ++col) {
        u32 q = with_bias ? 2U * (col % 3U) : 0U;
        for (u32 row = 0; row < k; ++row)
            q += ((col + card) % 5U + 1U) * (row % 3U + 1U);
        if (output[col] != quarter_bits(q)) {
            tu_puts("TU U48 NUMERIC FAIL col="); tu_print_dec(col);
            tu_puts(" actual="); tu_print_hex(output[col]);
            tu_puts(" expected="); tu_print_hex(quarter_bits(q));
            tu_puts("\n");
            return -1;
        }
    }
    for (u32 col = n; col < n + 4U; ++col)
        if (output[col] != U48_POISON)
            return -1;
    return 0;
}

int tu_test_unit48(void)
{
    DmaBuffer page = {0};
    static const u32 shapes[][2] = {{1U, 1U}, {7U, 31U},
                                     {7U, 33U}, {33U, 65U}};
    u32 count = 0;
    int result = -1;
    u64 bytes = tu_gpu_gemv_fp32_end - tu_gpu_gemv_fp32_start;

    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        tu_run_user_unit(48U) || dma_alloc_pages(0, &page))
        goto done;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &rings[card];
        ring->card = &tu_devices[card];
        count = card + 1U;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) ||
            tu_dispatch_upload(ring, U48_CODE,
                               tu_gpu_gemv_fp32_start, (u32)bytes))
            goto done;
        for (u32 shape = 0; shape < sizeof(shapes) / sizeof(shapes[0]);
             ++shape)
            for (u32 enabled = 0; enabled < 2U; ++enabled)
                if (one_shape(ring, &page, shapes[shape][0],
                              shapes[shape][1], enabled, card))
                    goto done;
    }
    tu_puts("TU U48 CHECK gemv=1 shapes=4 bias=2 guards=1\n");
    result = 0;
done:
    if (result) {
        tu_puts("TU U48 DIAG card="); tu_print_dec(count);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) ? -1 : result;
}
