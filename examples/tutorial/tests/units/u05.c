#include "tu_contract.h"
#include <rvos/os.h>
#include <rvos/mmio.h>

extern const u8 tu_gpu_control_flow_start[], tu_gpu_control_flow_end[];
extern const u8 tu_gpu_branch_probe_start[], tu_gpu_branch_probe_end[];

#define TU_U05_FLOW_CODE 0x80000U
#define TU_U05_FLOW_ARGS 0x81000U
#define TU_U05_FLOW_A    0x82000U
#define TU_U05_FLOW_C    0x83000U
#define TU_U05_PROBE_CODE 0x84000U
#define TU_U05_PROBE_ARGS 0x85000U
#define TU_U05_PROBE_C    0x86000U
#define TU_U05_BAD_CODE   0x87000U

static TuRing tu_u05_rings[TU_CARD_COUNT];

static volatile u32 *tu_u05_reg(const TuRing *ring, u32 offset)
{
    return (volatile u32 *)(ring->card->bar[0].addr + offset);
}

static u64 tu_u05_read64(const TuRing *ring, u32 lo, u32 hi)
{
    u32 first, last, low;

    do {
        first = *tu_u05_reg(ring, hi);
        low = *tu_u05_reg(ring, lo);
        last = *tu_u05_reg(ring, hi);
    } while (first != last);
    return ((u64)last << 32) | low;
}

static int tu_u05_copy(TuRing *ring, DmaBuffer *page, u64 offset,
                       void *buffer, u32 bytes, bool from_vram)
{
    u8 *staging;
    u8 *target = buffer;

    if (!ring || !page || !page->cpu_addr || !buffer || !bytes ||
        bytes > TU_DMA_PAGE_BYTES)
        return -1;
    staging = page->cpu_addr;
    if (!from_vram) {
        for (u32 i = 0; i < bytes; ++i)
            staging[i] = target[i];
    }
    if (tu_dma_transfer(ring, page->phys_addr, offset, bytes,
                        from_vram) != 0)
        return -1;
    if (from_vram) {
        for (u32 i = 0; i < bytes; ++i)
            target[i] = staging[i];
    }
    return 0;
}

static int tu_u05_check_flow(TuRing *ring, DmaBuffer *page,
                             u32 ordinal, u32 round)
{
    u32 args[2] = {TU_U05_FLOW_A, TU_U05_FLOW_C};
    u32 input[32], output[32];
    u64 seqno;

    for (u32 lane = 0; lane < 32U; ++lane) {
        input[lane] = ordinal * 1000U + round * 137U + lane * 9U;
        output[lane] = 0xdeadbeefU;
    }
    if (tu_u05_copy(ring, page, TU_U05_FLOW_ARGS, args,
                    sizeof(args), false) != 0 ||
        tu_u05_copy(ring, page, TU_U05_FLOW_A, input,
                    sizeof(input), false) != 0 ||
        tu_u05_copy(ring, page, TU_U05_FLOW_C, output,
                    sizeof(output), false) != 0 ||
        tu_dispatch_launch(ring, TU_U05_FLOW_CODE,
                           TU_U05_FLOW_ARGS, &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0)
        return -1;

    mmio_acquire();
    if (!*tu_u05_reg(ring, TU_REG_SIMT_SPLITS) ||
        !*tu_u05_reg(ring, TU_REG_SIMT_FULL_MASK_AFTER_SPLIT) ||
        !*tu_u05_reg(ring, TU_REG_SIMT_ISSUES))
        return -1;
    if (tu_u05_copy(ring, page, TU_U05_FLOW_C, output,
                    sizeof(output), true) != 0)
        return -1;
    for (u32 lane = 0; lane < 32U; ++lane) {
        u32 path = lane & 1U ? 11U :
                   3U + ((lane & 3U) == 0U ? 7U : 5U);
        u32 expected = input[lane] + path +
                       2U * ((lane & 3U) + 1U) + (lane != 0U);

        if (output[lane] != expected) {
            tu_puts("TU U05 DIAG flow card=");
            tu_print_dec(ordinal);
            tu_puts(" round=");
            tu_print_dec(round);
            tu_puts(" lane=");
            tu_print_dec(lane);
            tu_puts(" expected=");
            tu_print_hex(expected);
            tu_puts(" actual=");
            tu_print_hex(output[lane]);
            tu_puts("\n");
            return -1;
        }
    }
    return 0;
}

static int tu_u05_check_probe(TuRing *ring, DmaBuffer *page,
                              u32 ordinal, u32 round)
{
    u32 bias = ordinal * 4096U + round * 101U;
    u32 args[2] = {TU_U05_PROBE_C, bias};
    u32 output[32];
    u64 seqno;

    for (u32 lane = 0; lane < 32U; ++lane)
        output[lane] = 0xdeadbeefU;
    if (tu_u05_copy(ring, page, TU_U05_PROBE_ARGS, args,
                    sizeof(args), false) != 0 ||
        tu_u05_copy(ring, page, TU_U05_PROBE_C, output,
                    sizeof(output), false) != 0 ||
        tu_dispatch_launch(ring, TU_U05_PROBE_CODE,
                           TU_U05_PROBE_ARGS, &seqno) != 0 ||
        tu_ring_wait(ring, seqno) != 0)
        return -1;
    mmio_acquire();
    if (!*tu_u05_reg(ring, TU_REG_SIMT_SPLITS) ||
        !*tu_u05_reg(ring, TU_REG_SIMT_ISSUES) ||
        tu_u05_copy(ring, page, TU_U05_PROBE_C, output,
                    sizeof(output), true) != 0)
        return -1;
    for (u32 lane = 0; lane < 32U; ++lane) {
        u32 flags = lane == 0U ? 37U : lane < 16U ? 38U : 26U;
        u32 expected = bias + flags;

        if (output[lane] != expected) {
            tu_puts("TU U05 DIAG branches card=");
            tu_print_dec(ordinal);
            tu_puts(" round=");
            tu_print_dec(round);
            tu_puts(" lane=");
            tu_print_dec(lane);
            tu_puts(" expected=");
            tu_print_hex(expected);
            tu_puts(" actual=");
            tu_print_hex(output[lane]);
            tu_puts("\n");
            return -1;
        }
    }
    return 0;
}

static int tu_u05_expect_fault(TuRing *ring, u32 encoding, u32 which)
{
    u8 code[4] = {(u8)encoding, (u8)(encoding >> 8),
                  (u8)(encoding >> 16), (u8)(encoding >> 24)};
    u64 completed, seqno, fault;
    u32 error;

    if (tu_dispatch_upload(ring, TU_U05_BAD_CODE,
                           code, sizeof(code)) != 0)
        return -1;
    completed = tu_u05_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                             GPGPU_REG_COMPLETED_SEQ_HI);
    if (tu_dispatch_launch(ring, TU_U05_BAD_CODE,
                           TU_U05_FLOW_ARGS, &seqno) != 0 ||
        tu_ring_wait(ring, seqno) == 0)
        return -1;
    mmio_acquire();
    error = *tu_u05_reg(ring, GPGPU_REG_ERROR_STATUS);
    fault = tu_u05_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                         GPGPU_REG_FAULT_SEQ_HI);
    if (!(error & GPGPU_ERR_KERNEL_FAULT) || fault != seqno ||
        tu_u05_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                     GPGPU_REG_COMPLETED_SEQ_HI) != completed) {
        tu_puts("TU U05 DIAG fault case=");
        tu_print_dec(which);
        tu_puts(" error=");
        tu_print_hex(error);
        tu_puts(" fault=");
        tu_print_hex(fault);
        tu_puts("\n");
        return -1;
    }
    if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                     TU_RING_ENTRIES) != 0 ||
        *tu_u05_reg(ring, TU_REG_SIMT_SPLITS) ||
        *tu_u05_reg(ring, TU_REG_SIMT_FULL_MASK_AFTER_SPLIT) ||
        *tu_u05_reg(ring, TU_REG_SIMT_ISSUES))
        return -1;
    return 0;
}

int tu_test_unit05(void)
{
    static const u32 bad_code[] = {
        0x00002063U, /* branch funct3=2 */
        0x00003063U, /* branch funct3=3 */
        0x00000163U, /* beq x0,x0,+2: taken misaligned target */
        0x0000006fU, /* jal x0,0: finite 4096-issue budget */
    };
    u64 flow_bytes = (u64)(tu_gpu_control_flow_end -
                           tu_gpu_control_flow_start);
    u64 probe_bytes = (u64)(tu_gpu_branch_probe_end -
                            tu_gpu_branch_probe_start);
    DmaBuffer page = {0};
    u32 ring_count = 0;
    bool cleanup_ok = true;
    int result = -1;

    if (!flow_bytes || (flow_bytes & 3U) ||
        flow_bytes > TU_DMA_PAGE_BYTES ||
        !probe_bytes || (probe_bytes & 3U) ||
        probe_bytes > TU_DMA_PAGE_BYTES ||
        (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT) ||
        dma_alloc_pages(0, &page) != 0)
        return -1;

    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &tu_u05_rings[card];
        u64 irq_before;

        ring->card = &tu_devices[card];
        ring_count = card + 1U;
        if (tu_ring_init(ring, ring->card,
                         TU_RING_OFFSET, TU_RING_ENTRIES) != 0 ||
            tu_dispatch_upload(ring, TU_U05_FLOW_CODE,
                tu_gpu_control_flow_start, (u32)flow_bytes) != 0 ||
            tu_dispatch_upload(ring, TU_U05_PROBE_CODE,
                tu_gpu_branch_probe_start, (u32)probe_bytes) != 0) {
            tu_puts("TU U05 DIAG setup card=");
            tu_print_dec(card);
            tu_puts("\n");
            goto done;
        }
        *tu_u05_reg(ring, GPGPU_REG_IRQ_ACK) = GPGPU_IRQ_DMA_DONE;
        *tu_u05_reg(ring, GPGPU_REG_IRQ_ENABLE) =
            GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
        mmio_mb();
        irq_before = tu_irq_count(card);
        for (u32 round = 1U; round <= 2U; ++round) {
            if (tu_u05_check_flow(ring, &page, card, round) != 0 ||
                tu_u05_check_probe(ring, &page, card, round) != 0) {
                tu_puts("TU U05 DIAG positive card=");
                tu_print_dec(card);
                tu_puts(" round=");
                tu_print_dec(round);
                tu_puts("\n");
                goto done;
            }
        }
        for (u32 spin = 0; spin < 1000000U &&
             tu_irq_count(card) == irq_before; ++spin)
            __asm__ volatile("nop");
        if (tu_irq_count(card) == irq_before) {
            tu_puts("TU U05 DIAG kernel-irq card=");
            tu_print_dec(card);
            tu_puts("\n");
            goto done;
        }
    }
    for (u32 i = 0; i < sizeof(bad_code) / sizeof(bad_code[0]); ++i) {
        if (tu_u05_expect_fault(&tu_u05_rings[0], bad_code[i], i) != 0)
            goto done;
    }
    tu_puts("TU U05 CHECK cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" divergent RV32 branches, joins, loops, IRQ and faults\n");
    result = 0;
done:
    for (u32 i = 0; i < ring_count; ++i) {
        if (tu_ring_reset(&tu_u05_rings[i]) != 0)
            cleanup_ok = false;
    }
    if (!cleanup_ok) {
        tu_puts("TU U05 CLEANUP FAIL: DMA page retained\n");
        return -1;
    }
    dma_free_pages(&page);
    return result;
}
