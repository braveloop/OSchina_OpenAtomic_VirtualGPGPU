#include "tu_test_support.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_fp_arith_start[], tu_gpu_fp_arith_end[];
extern const u8 tu_gpu_fp_probe_start[], tu_gpu_fp_probe_end[];

#define TU_U08_ARITH_CODE  0xb0000U
#define TU_U08_PROBE_CODE  0xb1000U
#define TU_U08_ARGS        0xb2000U
#define TU_U08_INPUT_A     0xb3000U
#define TU_U08_INPUT_B     0xb4000U
#define TU_U08_ADD_OUT     0xb5000U
#define TU_U08_SUB_OUT     0xb6000U
#define TU_U08_MUL_OUT     0xb7000U
#define TU_U08_RAW_OUT     0xb8000U
#define TU_U08_INT_OUT     0xb9000U
#define TU_U08_BAD_CODE    0xba000U
#define TU_U08_MAX_THREADS 128U

/* All four pairs are binary-exact: host-side checking needs only raw u32. */
static const u32 tu_u08_normal[][4] = {
    {0x3fc00000U, 0x40700000U, 0xbf400000U, 0x40580000U},
    {0x40000000U, 0x40880000U, 0xbe800000U, 0x40900000U},
    {0x40200000U, 0x40980000U, 0x3e800000U, 0x40b40000U},
    {0x40400000U, 0x40a80000U, 0x3f400000U, 0x40d80000U},
};

typedef struct {
    u32 a, b, result, flags, multiply;
} TuFpCase;

static const TuFpCase tu_u08_cases[] = {
    {0x3f800000U, 0x33800000U, 0x3f800000U, 1U, 0U},
    {0x00800000U, 0x3f000000U, 0x00400000U, 0U, 1U},
    {0x00000001U, 0x3f000000U, 0x00000000U, 3U, 1U},
    {0x7f7fffffU, 0x40000000U, 0x7f800000U, 5U, 1U},
    {0x7f800000U, 0xff800000U, 0x7fc00000U, 16U, 0U},
    {0x7f800001U, 0x3f800000U, 0x7fc00000U, 16U, 0U},
    {0x7fc12345U, 0x3f800000U, 0x7fc00000U, 0U, 0U},
    {0x80000000U, 0x40000000U, 0x80000000U, 0U, 1U},
};

static TuRing tu_u08_rings[TU_CARD_COUNT];

static void tu_u08_diag(const char *what, u32 card, u32 block,
                        u32 round, u32 lane, u32 expected, u32 actual)
{
    tu_puts("TU U08 DIAG ");
    tu_puts(what);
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

static int tu_u08_check_regs(TuRing *ring, u32 flags, u32 loads,
                             u32 card, u32 block, u32 round)
{
    u32 actual_flags, actual_loads;

    mmio_acquire();
    actual_flags = *tu_unit_reg(ring, TU_REG_FP_FLAGS);
    actual_loads = *tu_unit_reg(ring, TU_REG_LOAD_COMPLETIONS);
    if (actual_flags == flags && actual_loads == loads &&
        !(actual_flags & 8U))
        return 0;
    tu_u08_diag("flags", card, block, round, 0U, flags,
                actual_flags);
    tu_u08_diag("integer-loads", card, block, round, 0U, loads,
                actual_loads);
    return -1;
}

static int tu_u08_arithmetic(TuRing *ring, DmaBuffer *page, u32 card,
                             u32 block, u32 round)
{
    u32 args[5] = {TU_U08_INPUT_A, TU_U08_INPUT_B, TU_U08_ADD_OUT,
                   TU_U08_SUB_OUT, TU_U08_MUL_OUT};
    u32 a[TU_U08_MAX_THREADS], b[TU_U08_MAX_THREADS];
    u32 add[TU_U08_MAX_THREADS], sub[TU_U08_MAX_THREADS];
    u32 mul[TU_U08_MAX_THREADS];
    u64 seqno;

    for (u32 lane = 0; lane < block; ++lane) {
        u32 row = (card + round + lane) & 3U;

        a[lane] = tu_u08_normal[row][0];
        b[lane] = 0x40100000U;
        add[lane] = sub[lane] = mul[lane] = 0xdeadbeefU;
    }
    if (tu_unit_copy(ring, page, TU_U08_ARGS, args,
                     sizeof(args), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_INPUT_A, a,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_INPUT_B, b,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_ADD_OUT, add,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_SUB_OUT, sub,
                     block * sizeof(u32), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_MUL_OUT, mul,
                     block * sizeof(u32), false) != 0 ||
        tu_dispatch_launch_geometry(ring, TU_U08_ARITH_CODE,
                                    TU_U08_ARGS, 1U, block, 0U,
                                    &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0 ||
        tu_u08_check_regs(ring, 0U, 5U * block,
                          card, block, round) != 0 ||
        tu_unit_copy(ring, page, TU_U08_ADD_OUT, add,
                     block * sizeof(u32), true) != 0 ||
        tu_unit_copy(ring, page, TU_U08_SUB_OUT, sub,
                     block * sizeof(u32), true) != 0 ||
        tu_unit_copy(ring, page, TU_U08_MUL_OUT, mul,
                     block * sizeof(u32), true) != 0)
        return -1;
    for (u32 lane = 0; lane < block; ++lane) {
        u32 row = (card + round + lane) & 3U;
        const u32 *expected = tu_u08_normal[row];

        if (add[lane] != expected[1] || sub[lane] != expected[2] ||
            mul[lane] != expected[3]) {
            tu_u08_diag("add", card, block, round, lane,
                        expected[1], add[lane]);
            tu_u08_diag("sub", card, block, round, lane,
                        expected[2], sub[lane]);
            tu_u08_diag("mul", card, block, round, lane,
                        expected[3], mul[lane]);
            return -1;
        }
    }
    return 0;
}

static int tu_u08_probe(TuRing *ring, DmaBuffer *page, u32 case_no)
{
    const TuFpCase *case_data = &tu_u08_cases[case_no];
    u32 args[6] = {TU_U08_INPUT_A, TU_U08_INPUT_B, TU_U08_ADD_OUT,
                   TU_U08_RAW_OUT, TU_U08_INT_OUT, case_data->multiply};
    u32 a[32], b[32], result[32], raw[32], integer[32];
    u64 seqno;

    for (u32 lane = 0; lane < 32U; ++lane) {
        a[lane] = case_data->a;
        b[lane] = case_data->b;
        result[lane] = raw[lane] = integer[lane] = 0xdeadbeefU;
    }
    if (tu_unit_copy(ring, page, TU_U08_ARGS, args,
                     sizeof(args), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_INPUT_A, a,
                     sizeof(a), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_INPUT_B, b,
                     sizeof(b), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_ADD_OUT, result,
                     sizeof(result), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_RAW_OUT, raw,
                     sizeof(raw), false) != 0 ||
        tu_unit_copy(ring, page, TU_U08_INT_OUT, integer,
                     sizeof(integer), false) != 0 ||
        tu_dispatch_launch_geometry(ring, TU_U08_PROBE_CODE,
                                    TU_U08_ARGS, 1U, 32U, 0U,
                                    &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0 ||
        tu_u08_check_regs(ring, case_data->flags, 8U * 32U,
                          0U, 32U, case_no) != 0 ||
        tu_unit_copy(ring, page, TU_U08_ADD_OUT, result,
                     sizeof(result), true) != 0 ||
        tu_unit_copy(ring, page, TU_U08_RAW_OUT, raw,
                     sizeof(raw), true) != 0 ||
        tu_unit_copy(ring, page, TU_U08_INT_OUT, integer,
                     sizeof(integer), true) != 0)
        return -1;
    for (u32 lane = 0; lane < 32U; ++lane) {
        if (result[lane] != case_data->result ||
            raw[lane] != case_data->a ||
            integer[lane] != case_data->a) {
            tu_u08_diag("arith", 0U, 32U, case_no, lane,
                        case_data->result, result[lane]);
            tu_u08_diag("raw-fsw", 0U, 32U, case_no, lane,
                        case_data->a, raw[lane]);
            tu_u08_diag("raw-integer", 0U, 32U, case_no, lane,
                        case_data->a, integer[lane]);
            return -1;
        }
    }
    return 0;
}

static int tu_u08_bad(TuRing *ring, u32 item, const u32 *words,
                      u32 word_count)
{
    u64 old_completed, seqno;

    if (tu_dispatch_upload(ring, TU_U08_BAD_CODE, (const u8 *)words,
                           word_count * sizeof(u32)) != 0)
        return -1;
    old_completed = tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                                   GPGPU_REG_COMPLETED_SEQ_HI);
    if (tu_dispatch_launch_geometry(ring, TU_U08_BAD_CODE,
                                    TU_U08_ARGS, 1U, 32U, 0U,
                                    &seqno) != 0 ||
        tu_unit_expect_fault(ring, seqno, old_completed,
                             GPGPU_ERR_KERNEL_FAULT) != 0) {
        tu_puts("TU U08 DIAG fault item=");
        tu_print_dec(item);
        tu_puts("\n");
        return -1;
    }
    if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                     TU_RING_ENTRIES) != 0 ||
        *tu_unit_reg(ring, TU_REG_FP_FLAGS) != 0U) {
        tu_puts("TU U08 DIAG reset-flags item=");
        tu_print_dec(item);
        tu_puts("\n");
        return -1;
    }
    return 0;
}

static int tu_u08_negatives(TuRing *ring, DmaBuffer *page)
{
    static const u32 bad[][2] = {
        {0x00200293U, 0x0002a087U}, /* FLW f1,0(t0), t0=2 */
        {0x00200293U, 0x0012a027U}, /* FSW f1,0(t0), t0=2 */
        {0x00001053U},              /* FADD.S rm=001 not in RNE subset */
        {0x00005053U},              /* FADD.S reserved rm=101 */
        {0x18000053U},              /* FDIV.S unsupported */
        {0xf0100053U},              /* FMV.W.X with rs2=1 */
    };

    for (u32 item = 0; item < sizeof(bad) / sizeof(bad[0]); ++item) {
        if (tu_u08_bad(ring, item, bad[item], item < 2U ? 2U : 1U))
            return -1;
    }
    return tu_u08_probe(ring, page, 0U);
}

int tu_test_unit08(void)
{
    u64 arith_bytes = (u64)(tu_gpu_fp_arith_end - tu_gpu_fp_arith_start);
    u64 probe_bytes = (u64)(tu_gpu_fp_probe_end - tu_gpu_fp_probe_start);
    DmaBuffer page = {0};
    u32 count = 0;
    int result = -1;

    if (!arith_bytes || arith_bytes > TU_DMA_PAGE_BYTES ||
        (arith_bytes & 3U) || !probe_bytes ||
        probe_bytes > TU_DMA_PAGE_BYTES || (probe_bytes & 3U) ||
        (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT) ||
        dma_alloc_pages(0, &page) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &tu_u08_rings[card];
        u64 irq_before;

        ring->card = &tu_devices[card];
        count = card + 1U;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0 ||
            tu_dispatch_upload(ring, TU_U08_ARITH_CODE,
                               tu_gpu_fp_arith_start,
                               (u32)arith_bytes) != 0 ||
            tu_dispatch_upload(ring, TU_U08_PROBE_CODE,
                               tu_gpu_fp_probe_start,
                               (u32)probe_bytes) != 0) {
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
        for (u32 block = 32U; block <= TU_U08_MAX_THREADS;
             block *= 2U) {
            for (u32 round = 1U; round <= 2U; ++round) {
                if (tu_u08_arithmetic(ring, &page, card,
                                      block, round) != 0) {
                    tu_puts("TU U08 DIAG arithmetic card=");
                    tu_print_dec(card);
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
    for (u32 item = 0; item < sizeof(tu_u08_cases) /
                        sizeof(tu_u08_cases[0]); ++item) {
        if (tu_u08_probe(&tu_u08_rings[0], &page, item) != 0)
            goto done;
    }
    if (tu_u08_negatives(&tu_u08_rings[0], &page) != 0)
        goto done;
    tu_puts("TU U08 CHECK cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" FP32 exact bits, IEEE flags and integer scoreboard bridge\n");
    result = 0;
done:
    return tu_unit_reset_all(tu_u08_rings, count, &page) == 0 ?
           result : -1;
}
