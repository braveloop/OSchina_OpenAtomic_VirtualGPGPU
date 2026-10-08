#include "tu_test_support.h"
#include <rvos/mmio.h>

#define U47_CODE 0xb0000U
#define U47_ARGS 0xb1000U
#define U47_X 0xb2000U
#define U47_G 0xb3000U
#define U47_Y 0xb4000U
#define U47_M 0xb5000U
#define U47_MAX 896U
#define U47_POISON 0xdeadbeefU

extern const u8 tu_gpu_rmsnorm_fp32_start[], tu_gpu_rmsnorm_fp32_end[];
static TuRing rings[TU_CARD_COUNT];
static u32 input[U47_MAX], gamma[U47_MAX], output[U47_MAX + 4U];
static u32 middle[4U];

static u32 integer_float_bits(u32 value)
{
    u32 top = 0;
    while ((value >> (top + 1U)) != 0U)
        ++top;
    return ((top + 127U) << 23) |
           ((value << (23U - top)) & 0x7fffffU);
}

static int one_length(TuRing *ring, DmaBuffer *page, u32 length,
                      u32 epsilon)
{
    u32 args[8] = {U47_X, U47_G, U47_Y, U47_M, length,
                   epsilon ? 0x40400000U : 0U,
                   integer_float_bits(length), 0x3f800000U};
    u64 seqno;
    for (u32 i = 0; i < length; ++i) {
        input[i] = 0x3f800000U;
        gamma[i] = (i & 1U) ? 0x40000000U : 0x3f800000U;
    }
    for (u32 i = 0; i < length + 4U; ++i)
        output[i] = U47_POISON;
    for (u32 i = 0; i < 4U; ++i)
        middle[i] = U47_POISON;
    if (tu_unit_copy(ring, page, U47_ARGS, args, sizeof(args), false) ||
        tu_unit_copy(ring, page, U47_X, input, length * 4U, false) ||
        tu_unit_copy(ring, page, U47_G, gamma, length * 4U, false) ||
        tu_unit_copy(ring, page, U47_Y, output,
                     (length + 4U) * 4U, false) ||
        tu_unit_copy(ring, page, U47_M, middle, sizeof(middle), false) ||
        tu_dispatch_launch_geometry(ring, U47_CODE, U47_ARGS,
                                    1U, 128U, 512U, &seqno) ||
        tu_ring_wait(ring, seqno) ||
        tu_unit_copy(ring, page, U47_Y, output,
                     (length + 4U) * 4U, true) ||
        tu_unit_copy(ring, page, U47_M, middle, sizeof(middle), true))
        return -1;
    for (u32 i = 0; i < length; ++i) {
        u32 expected = epsilon ?
            ((i & 1U) ? 0x3f800000U : 0x3f000000U) : gamma[i];
        if (output[i] != expected)
            return -1;
    }
    for (u32 i = length; i < length + 4U; ++i)
        if (output[i] != U47_POISON)
            return -1;
    if (middle[0] != 0x3f800000U ||
        middle[1] != (epsilon ? 0x40000000U : 0x3f800000U) ||
        middle[2] != (epsilon ? 0x3f000000U : 0x3f800000U) ||
        middle[3] != U47_POISON)
        return -1;
    mmio_acquire();
    return *tu_unit_reg(ring, TU_REG_FP_FLAGS) == 0U ? 0 : -1;
}

int tu_test_unit47(void)
{
    DmaBuffer page = {0};
    static const u32 lengths[] = {1U, 7U, 31U, 32U, 33U,
                                  65U, 129U, 896U};
    u32 count = 0, length_index = 0, epsilon = 0;
    int result = -1;
    u64 bytes = tu_gpu_rmsnorm_fp32_end - tu_gpu_rmsnorm_fp32_start;

    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        tu_run_user_unit(47U) || dma_alloc_pages(0, &page))
        goto done;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &rings[card];
        ring->card = &tu_devices[card];
        count = card + 1U;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) ||
            tu_dispatch_upload(ring, U47_CODE,
                               tu_gpu_rmsnorm_fp32_start, (u32)bytes))
            goto done;
        for (length_index = 0;
             length_index < sizeof(lengths) / sizeof(lengths[0]);
             ++length_index)
            for (epsilon = 0; epsilon < 2U; ++epsilon)
                if (one_length(ring, &page, lengths[length_index],
                               epsilon)) {
                    tu_puts("TU U47 VALUES mid0="); tu_print_hex(middle[0]);
                    tu_puts(" mid1="); tu_print_hex(middle[1]);
                    tu_puts(" mid2="); tu_print_hex(middle[2]);
                    tu_puts(" y0="); tu_print_hex(output[0]);
                    tu_puts(" error=");
                    tu_print_hex(*tu_unit_reg(ring, GPGPU_REG_ERROR_STATUS));
                    tu_puts(" flags=");
                    tu_print_hex(*tu_unit_reg(ring, TU_REG_FP_FLAGS));
                    tu_puts("\n");
                    goto done;
                }
    }
    tu_puts("TU U47 CHECK shared=1 barrier=1 lengths=8 epsilon=2 flags=0\n");
    result = 0;
done:
    if (result) {
        tu_puts("TU U47 DIAG card="); tu_print_dec(count);
        tu_puts(" length-index="); tu_print_dec(length_index);
        tu_puts(" epsilon="); tu_print_dec(epsilon);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) ? -1 : result;
}
