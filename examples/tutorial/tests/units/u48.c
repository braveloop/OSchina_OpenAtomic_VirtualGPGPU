#include "tu_test_support.h"

#define U48_APPEND_CODE 0xb0000U
#define U48_QK_CODE 0xb1000U
#define U48_SOFT_CODE 0xb2000U
#define U48_PV_CODE 0xb3000U
#define U48_ARGS 0xb4000U
#define U48_Q 0xb5000U
#define U48_NEW_K 0xb6000U
#define U48_NEW_V 0xb7000U
#define U48_K_CACHE 0xb8000U
#define U48_V_CACHE 0xb9000U
#define U48_SCORES 0xba000U
#define U48_PROBS 0xbb000U
#define U48_MIDDLE 0xbc000U
#define U48_OUTPUT 0xbd000U
#define U48_POISON 0xdeadbeefU
#define U48_MAX_D 33U
#define U48_POSITIONS 3U

extern const u8 tu_gpu_attn_append_start[], tu_gpu_attn_append_end[];
extern const u8 tu_gpu_attn_qk_start[], tu_gpu_attn_qk_end[];
extern const u8 tu_gpu_attn_softmax_start[], tu_gpu_attn_softmax_end[];
extern const u8 tu_gpu_attn_pv_start[], tu_gpu_attn_pv_end[];

static TuRing rings[TU_CARD_COUNT];
static u32 query[2U * U48_MAX_D], new_key[U48_MAX_D];
static u32 new_value[U48_MAX_D];
static u32 key_cache[U48_POSITIONS * U48_MAX_D + 4U];
static u32 value_cache[U48_POSITIONS * U48_MAX_D + 4U];
static u32 scores[4U], probs[4U], middle[3U];
static u32 output[U48_MAX_D + 4U];

static const u32 probability_bits[3U][3U] = {
    {0x3f800000U, 0U, 0U},
    {0x3e89b2b1U, 0x3f3b26a8U, 0U},
    {0x3db861f3U, 0x3e7a9a1aU, 0x3f2a4d3bU},
};
static const u32 denom_bits[3U] = {
    0x3f800000U, 0x3faf16acU, 0x3fc06957U};
static const u32 output_bits[3U] = {
    0x3f800000U, 0x401d9354U, 0x4084d03fU};

static u32 integer_bits(u32 number)
{
    u32 top = 0;
    if (!number)
        return 0U;
    while ((number >> (top + 1U)) != 0U)
        ++top;
    return ((top + 127U) << 23) |
           ((number << (23U - top)) & 0x7fffffU);
}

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
    return tu_unit_copy(ring, page, U48_ARGS, (void *)args,
                        words * 4U, false) ||
           tu_dispatch_launch_geometry(ring, code, U48_ARGS,
                                       grid, 32U, 0U, &seqno) ||
           tu_ring_wait(ring, seqno) ? -1 : 0;
}

static int one_shape(TuRing *ring, DmaBuffer *page, u32 dim)
{
    const u32 cache_bytes = (U48_POSITIONS * dim + 4U) * 4U;
    for (u32 head = 0; head < 2U; ++head)
        for (u32 i = 0; i < dim; ++i)
            query[head * dim + i] = i ? 0U : 0x3f800000U;
    for (u32 i = 0; i < U48_POSITIONS * dim + 4U; ++i)
        key_cache[i] = value_cache[i] = U48_POISON;
    if (tu_unit_copy(ring, page, U48_Q, query, 2U * dim * 4U, false) ||
        tu_unit_copy(ring, page, U48_K_CACHE, key_cache,
                     cache_bytes, false) ||
        tu_unit_copy(ring, page, U48_V_CACHE, value_cache,
                     cache_bytes, false))
        return -1;
    for (u32 position = 0; position < U48_POSITIONS; ++position) {
        u32 append_args[5U] = {U48_NEW_K, U48_NEW_V,
            U48_K_CACHE + position * dim * 4U,
            U48_V_CACHE + position * dim * 4U, dim};
        for (u32 i = 0; i < dim; ++i) {
            new_key[i] = i ? 0U : integer_bits(2U * position);
            new_value[i] = integer_bits(2U * position + 1U);
        }
        if (tu_unit_copy(ring, page, U48_NEW_K, new_key,
                         dim * 4U, false) ||
            tu_unit_copy(ring, page, U48_NEW_V, new_value,
                         dim * 4U, false) ||
            launch(ring, page, U48_APPEND_CODE, append_args, 5U,
                   (dim + 31U) / 32U) ||
            tu_unit_copy(ring, page, U48_K_CACHE, key_cache,
                         cache_bytes, true) ||
            tu_unit_copy(ring, page, U48_V_CACHE, value_cache,
                         cache_bytes, true))
            return -1;
        for (u32 slot = 0; slot < U48_POSITIONS * dim + 4U; ++slot) {
            u32 pos = slot / dim;
            u32 component = slot % dim;
            u32 expected_k = pos <= position && pos < U48_POSITIONS ?
                (component ? 0U : integer_bits(2U * pos)) : U48_POISON;
            u32 expected_v = pos <= position && pos < U48_POSITIONS ?
                integer_bits(2U * pos + 1U) : U48_POISON;
            if (key_cache[slot] != expected_k ||
                value_cache[slot] != expected_v)
                return -1;
        }
        for (u32 head = 0; head < 2U; ++head) {
            u32 qk_args[6U] = {U48_Q + head * dim * 4U, U48_K_CACHE,
                               U48_SCORES, dim, position + 1U,
                               0x3f000000U};
            u32 soft_args[4U] = {U48_SCORES, U48_PROBS,
                                 U48_MIDDLE, position + 1U};
            u32 pv_args[5U] = {U48_PROBS, U48_V_CACHE,
                               U48_OUTPUT, dim, position + 1U};
            for (u32 i = 0; i < 4U; ++i)
                scores[i] = probs[i] = U48_POISON;
            for (u32 i = 0; i < 3U; ++i)
                middle[i] = U48_POISON;
            for (u32 i = 0; i < dim + 4U; ++i)
                output[i] = U48_POISON;
            if (tu_unit_copy(ring, page, U48_SCORES, scores,
                             sizeof(scores), false) ||
                tu_unit_copy(ring, page, U48_PROBS, probs,
                             sizeof(probs), false) ||
                tu_unit_copy(ring, page, U48_MIDDLE, middle,
                             sizeof(middle), false) ||
                tu_unit_copy(ring, page, U48_OUTPUT, output,
                             (dim + 4U) * 4U, false) ||
                launch(ring, page, U48_QK_CODE, qk_args, 6U, 1U) ||
                tu_unit_copy(ring, page, U48_SCORES, scores,
                             sizeof(scores), true))
                return -1;
            for (u32 i = 0; i < 4U; ++i)
                if (scores[i] != (i <= position ? integer_bits(i) :
                                  U48_POISON))
                    return -1;
            if (launch(ring, page, U48_SOFT_CODE, soft_args, 4U, 1U) ||
                tu_unit_copy(ring, page, U48_PROBS, probs,
                             sizeof(probs), true) ||
                tu_unit_copy(ring, page, U48_MIDDLE, middle,
                             sizeof(middle), true))
                return -1;
            if (middle[0] != integer_bits(position) ||
                !near_positive(middle[1], denom_bits[position]) ||
                middle[2] != U48_POISON)
                return -1;
            for (u32 i = 0; i < 4U; ++i)
                if (i <= position ?
                    !near_positive(probs[i], probability_bits[position][i]) :
                    probs[i] != U48_POISON)
                    return -1;
            if (launch(ring, page, U48_PV_CODE, pv_args, 5U,
                       (dim + 31U) / 32U) ||
                tu_unit_copy(ring, page, U48_OUTPUT, output,
                             (dim + 4U) * 4U, true))
                return -1;
            for (u32 i = 0; i < dim + 4U; ++i)
                if (i < dim ?
                    !near_positive(output[i], output_bits[position]) :
                    output[i] != U48_POISON)
                    return -1;
        }
    }
    return 0;
}

int tu_test_unit48(void)
{
    DmaBuffer page = {0};
    static const struct {
        u32 address;
        const u8 *start;
        const u8 *end;
    } kernels[] = {
        {U48_APPEND_CODE, tu_gpu_attn_append_start, tu_gpu_attn_append_end},
        {U48_QK_CODE, tu_gpu_attn_qk_start, tu_gpu_attn_qk_end},
        {U48_SOFT_CODE, tu_gpu_attn_softmax_start,
         tu_gpu_attn_softmax_end},
        {U48_PV_CODE, tu_gpu_attn_pv_start, tu_gpu_attn_pv_end},
    };
    u32 count = 0, shape = 0;
    int result = -1;

    if (tu_run_user_unit(48U) || dma_alloc_pages(0, &page))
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
            if (one_shape(ring, &page, shape ? 33U : 7U))
                goto done;
    }
    tu_puts("TU U48 CHECK append=1 qk=1 softmax=1 pv=1 gqa=2:1 positions=3 tails=2\n");
    result = 0;
done:
    if (result) {
        tu_puts("TU U48 DIAG card="); tu_print_dec(count);
        tu_puts(" shape="); tu_print_dec(shape);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) ? -1 : result;
}
