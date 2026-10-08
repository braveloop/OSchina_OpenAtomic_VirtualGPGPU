#include "gpu_vm.h"
#include "tu_contract.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_tlb_probe_start[], tu_gpu_tlb_probe_end[];

#define TU_U15_OBJECTS 6U
#define TU_U15_WORDS 64U

typedef struct TuU15Fixture {
    TuTask owner;
    DmaBuffer bounce;
    u64 context;
    u64 bo[TU_U15_OBJECTS];
    u64 va[5];
    u32 card;
} TuU15Fixture;

static int tu_u15_fail(const char *phase, u32 card, u32 detail, int status)
{
    tu_puts("TU U15 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/detail/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_dec(detail);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int tu_u15_copy(TuU15Fixture *fixture, u32 object, u32 offset,
                       void *data, u32 bytes, bool from_vram)
{
    TuBoTransfer transfer = {0};
    u8 *staging = fixture->bounce.cpu_addr;
    u8 *value = data;
    int status;

    if (object >= TU_U15_OBJECTS || !data || !bytes ||
        bytes > TU_DMA_PAGE_BYTES || !staging)
        return -1;
    if (!from_vram)
        for (u32 i = 0; i < bytes; ++i)
            staging[i] = value[i];
    status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                                  fixture->bo[object], offset,
                                  fixture->bounce.phys_addr, bytes,
                                  from_vram, &transfer);
    if (status != TU_UAPI_OK)
        return tu_u15_fail("copy-begin", fixture->card, object, status);
    status = tu_bo_transfer_wait(&transfer);
    if (!transfer.quiet) {
        tu_u15_fail("copy-not-quiet", fixture->card, object, status);
        panic("tutorial U15 DMA page not quiet");
    }
    tu_bo_transfer_end(&transfer);
    if (status != TU_UAPI_OK)
        return tu_u15_fail("copy-wait", fixture->card, object, status);
    if (from_vram)
        for (u32 i = 0; i < bytes; ++i)
            value[i] = staging[i];
    return 0;
}

static int tu_u15_cleanup(TuU15Fixture *fixture)
{
    if (tu_gpu_vm_drop_owner(&fixture->owner) != TU_UAPI_OK)
        return tu_u15_fail("cleanup-vm", fixture->card, 0U, -1);
    if (tu_gpuva_drop_owner(&fixture->owner) != TU_UAPI_OK)
        return tu_u15_fail("cleanup-va", fixture->card, 0U, -1);
    if (tu_bo_drop_owner(&fixture->owner) != TU_UAPI_OK)
        return tu_u15_fail("cleanup-bo", fixture->card, 0U, -1);
    if (fixture->context &&
        tu_context_destroy(&fixture->owner, fixture->context) != TU_UAPI_OK)
        return tu_u15_fail("cleanup-context", fixture->card, 0U, -1);
    if (fixture->bounce.cpu_addr)
        dma_free_pages(&fixture->bounce);
    return 0;
}

static int tu_u15_setup(TuU15Fixture *fixture, u32 card, u32 identity)
{
    static const u64 address[5] = {
        0x10000ULL, 0x20000ULL, 0x30000ULL,
        0x40000ULL, 0x50000ULL,
    };
    static const u32 permissions[5] = {
        TU_VM_ACCESS_X, TU_VM_ACCESS_R, TU_VM_ACCESS_R,
        TU_VM_ACCESS_R, TU_VM_ACCESS_W,
    };
    int status;

    fixture->card = card;
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x1500U + identity * 16U + card;
    status = tu_context_create(&fixture->owner, card,
                                &fixture->context);
    if (status != TU_UAPI_OK)
        return tu_u15_fail("setup-context", card, identity, status);
    status = dma_alloc_pages(0, &fixture->bounce);
    if (status != 0)
        return tu_u15_fail("setup-bounce", card, identity, status);
    for (u32 i = 0; i < TU_U15_OBJECTS; ++i) {
        status = tu_bo_create(&fixture->owner, fixture->context,
                              65536ULL, &fixture->bo[i]);
        if (status != TU_UAPI_OK)
            return tu_u15_fail("setup-bo", card, i, status);
        if (i == 5U)
            continue;
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  address[i], 65536ULL, &fixture->va[i]);
        if (status != TU_UAPI_OK || fixture->va[i] != address[i])
            return tu_u15_fail("setup-va", card, i, status);
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[i], fixture->bo[i], 0,
                               65536ULL, permissions[i]);
        if (status != TU_UAPI_OK)
            return tu_u15_fail("setup-map", card, i, status);
    }
    return 0;
}

static int tu_u15_dispatch(TuU15Fixture *fixture, u32 round, u32 a_object,
                            u32 expected_misses)
{
    const u32 code_bytes = (u32)(tu_gpu_tlb_probe_end -
                                  tu_gpu_tlb_probe_start);
    u32 args[3] = {(u32)fixture->va[2], (u32)fixture->va[3],
                   (u32)fixture->va[4]};
    u32 a[TU_U15_WORDS], b[TU_U15_WORDS], c[TU_U15_WORDS];
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                                   .bar[0].addr;
    u64 irq_before, seqno;
    TuRing *ring = tu_bo_device_ring(fixture->card);
    int status;

    if (!ring || a_object >= TU_U15_OBJECTS ||
        !code_bytes || code_bytes > TU_DMA_PAGE_BYTES ||
        (code_bytes & 3U))
        return tu_u15_fail("dispatch-args", fixture->card, round, -1);
    for (u32 i = 0; i < TU_U15_WORDS; ++i) {
        a[i] = fixture->card * 10000U + round * 257U + i * 3U;
        b[i] = 71U + i * 5U;
        c[i] = 0xdeadbeefU;
    }
    if (tu_u15_copy(fixture, 0U, 0U,
                     (void *)tu_gpu_tlb_probe_start, code_bytes,
                     false) != 0 ||
        tu_u15_copy(fixture, 1U, 0U, args, sizeof(args), false) != 0 ||
        tu_u15_copy(fixture, a_object, 0U, a, sizeof(a), false) != 0 ||
        tu_u15_copy(fixture, 3U, 0U, b, sizeof(b), false) != 0 ||
        tu_u15_copy(fixture, 4U, 0U, c, sizeof(c), false) != 0)
        return tu_u15_fail("dispatch-upload", fixture->card, round, -1);
    regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] = 0;
    regs[GPGPU_REG_IRQ_ACK / sizeof(u32)] =
        GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
    mmio_mb();
    regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] =
        GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
    mmio_mb();
    irq_before = tu_irq_count(fixture->card);
    status = tu_gpu_vm_submit(&fixture->owner, fixture->context,
                              fixture->va[0], fixture->va[1],
                              2U, 32U, 0U, &seqno);
    if (status != TU_UAPI_OK)
        return tu_u15_fail("dispatch-submit", fixture->card, round,
                            status);
    if (tu_ring_wait(ring, seqno) != 0)
        return tu_u15_fail("dispatch-wait", fixture->card, round, -1);
    if (regs[TU_REG_VM_TLB_MISSES / sizeof(u32)] != expected_misses ||
        regs[TU_REG_VM_TLB_HITS / sizeof(u32)] !=
            418U - expected_misses ||
        regs[TU_REG_WORKER0_JOBS / sizeof(u32)] != 1U ||
        regs[TU_REG_WORKER1_JOBS / sizeof(u32)] != 1U ||
        regs[TU_REG_CTA_COMPLETIONS / sizeof(u32)] != 2U) {
        tu_puts("TU U15 TLB actual hits/misses/workers/done=");
        tu_print_dec(regs[TU_REG_VM_TLB_HITS / sizeof(u32)]);
        tu_puts("/");
        tu_print_dec(regs[TU_REG_VM_TLB_MISSES / sizeof(u32)]);
        tu_puts("/");
        tu_print_dec(regs[TU_REG_WORKER0_JOBS / sizeof(u32)]);
        tu_puts("/");
        tu_print_dec(regs[TU_REG_WORKER1_JOBS / sizeof(u32)]);
        tu_puts("/");
        tu_print_dec(regs[TU_REG_CTA_COMPLETIONS / sizeof(u32)]);
        tu_puts("\n");
        return tu_u15_fail("dispatch-counts", fixture->card, round, -1);
    }
    if (tu_u15_copy(fixture, 4U, 0U, c, sizeof(c), true) != 0)
        return tu_u15_fail("dispatch-readback", fixture->card, round,
                            -1);
    for (u32 i = 0; i < TU_U15_WORDS; ++i) {
        if (c[i] != a[i] + b[i]) {
            tu_puts("TU U15 VALUE index/actual/expected=");
            tu_print_dec(i);
            tu_puts("/");
            tu_print_hex(c[i]);
            tu_puts("/");
            tu_print_hex(a[i] + b[i]);
            tu_puts("\n");
            return tu_u15_fail("dispatch-value", fixture->card,
                                round, -1);
        }
    }
    for (u32 spin = 0; spin < 1000000U &&
         tu_irq_count(fixture->card) == irq_before; ++spin)
        __asm__ volatile("nop");
    if (tu_irq_count(fixture->card) <= irq_before)
        return tu_u15_fail("dispatch-irq", fixture->card, round, -1);
    return 0;
}

static u64 tu_u15_read64(volatile u32 *regs, u32 low, u32 high)
{
    u32 before, after, value;

    do {
        before = regs[high / sizeof(u32)];
        value = regs[low / sizeof(u32)];
        after = regs[high / sizeof(u32)];
    } while (before != after);
    return ((u64)after << 32) | value;
}

/* Fixed-kernel-only PTE injection: change memory, never KMD publication. */
static int tu_u15_upgrade_c_pte(TuU15Fixture *fixture, bool invalidate)
{
    u8 old_page[TU_DMA_PAGE_BYTES];
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                                   .bar[0].addr;
    TuContext *context;
    TuRing *ring = tu_bo_device_ring(fixture->card);
    u32 slot, l2, serial_before, root_lo, root_hi, generation;
    u64 root, table, entry = 0;
    u8 *at;

    if (!ring || tu_context_resolve(&fixture->owner, fixture->context,
                                     &context) != TU_UAPI_OK)
        return tu_u15_fail("pte-context", fixture->card, 0U, -1);
    slot = tu_context_slot(context);
    regs[TU_REG_VM_SELECT / sizeof(u32)] = slot;
    mmio_mb();
    if (regs[TU_REG_VM_SELECT / sizeof(u32)] != slot)
        return tu_u15_fail("pte-select", fixture->card, 0U, -1);
    root_lo = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    root_hi = regs[TU_REG_VM_ROOT_HI / sizeof(u32)];
    generation = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    root = tu_u15_read64(regs, TU_REG_VM_ROOT_LO, TU_REG_VM_ROOT_HI);
    table = root + TU_VM_TABLE_ALIGN *
                    (1U + ((u32)fixture->va[4] >> 24));
    l2 = ((u32)fixture->va[4] >> TU_VM_PAGE_SHIFT) & 0xffU;
    if (!root || !generation || (root & (TU_VM_TABLE_ALIGN - 1U)))
        return tu_u15_fail("pte-root", fixture->card, 0U, -1);
    regs[TU_REG_VM_CONTROL / sizeof(u32)] = 0;
    mmio_mb();
    if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
        tu_dma_transfer(ring, fixture->bounce.phys_addr, table,
                        TU_DMA_PAGE_BYTES, true) != 0)
        return tu_u15_fail("pte-read", fixture->card, 0U, -1);
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i)
        old_page[i] = ((u8 *)fixture->bounce.cpu_addr)[i];
    at = (u8 *)fixture->bounce.cpu_addr + l2 * sizeof(u64);
    for (u32 i = 0; i < 8U; ++i)
        entry |= (u64)at[i] << (i * 8U);
    if ((entry & (TU_VM_PTE_VALID | TU_VM_PTE_LEAF |
                  TU_VM_PTE_W | TU_VM_PTE_R)) !=
         (TU_VM_PTE_VALID | TU_VM_PTE_LEAF | TU_VM_PTE_W))
        return tu_u15_fail("pte-old", fixture->card, 0U, -1);
    entry |= TU_VM_PTE_R;
    for (u32 i = 0; i < 8U; ++i)
        at[i] = (u8)(entry >> (i * 8U));
    if (tu_dma_transfer(ring, fixture->bounce.phys_addr, table,
                        TU_DMA_PAGE_BYTES, false) != 0 ||
        tu_dma_transfer(ring, fixture->bounce.phys_addr, table,
                        TU_DMA_PAGE_BYTES, true) != 0)
        return tu_u15_fail("pte-writeback", fixture->card, 0U, -1);
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i) {
        u8 wanted = old_page[i];

        if (i == l2 * sizeof(u64))
            wanted |= (u8)TU_VM_PTE_R;
        if (((u8 *)fixture->bounce.cpu_addr)[i] != wanted)
            return tu_u15_fail("pte-byte", fixture->card, i, -1);
    }
    serial_before = regs[TU_REG_VM_INVALIDATE / sizeof(u32)];
    if (invalidate) {
        if (serial_before == ~0U)
            return tu_u15_fail("pte-serial-wrap", fixture->card, 0U, -1);
        regs[TU_REG_VM_RANGE_START_VA / sizeof(u32)] =
            (u32)fixture->va[4];
        regs[TU_REG_VM_RANGE_PAGES / sizeof(u32)] = 1U;
        mmio_mb();
        regs[TU_REG_VM_INVALIDATE / sizeof(u32)] =
            TU_VM_INVALIDATE_RANGE;
        mmio_mb();
    }
    if (regs[TU_REG_VM_INVALIDATE / sizeof(u32)] !=
            serial_before + (invalidate ? 1U : 0U) ||
        regs[TU_REG_VM_SELECT / sizeof(u32)] != slot ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_lo ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != root_hi ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
        return tu_u15_fail("pte-publication", fixture->card, 0U, -1);
    regs[TU_REG_VM_CONTROL / sizeof(u32)] = TU_VM_CONTROL_ENABLE;
    mmio_mb();
    if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != TU_VM_CONTROL_ENABLE)
        return tu_u15_fail("pte-enable", fixture->card, 0U, -1);
    return 0;
}

static int tu_u15_c_as_input(TuU15Fixture *fixture, bool expect_fault,
                             u32 warm_round)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                                   .bar[0].addr;
    TuRing *ring = tu_bo_device_ring(fixture->card);
    u32 args[3] = {(u32)fixture->va[4], (u32)fixture->va[3],
                   (u32)fixture->va[4]};
    u32 output[TU_U15_WORDS];
    u64 completed_before, seqno;

    if (!ring || tu_u15_copy(fixture, 1U, 0U, args, sizeof(args),
                             false) != 0)
        return tu_u15_fail("c-input-args", fixture->card, 0U, -1);
    completed_before = tu_u15_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                                      GPGPU_REG_COMPLETED_SEQ_HI);
    if (tu_gpu_vm_submit(&fixture->owner, fixture->context,
                          fixture->va[0], fixture->va[1],
                          expect_fault ? 1U : 2U, 32U, 0U,
                          &seqno) != TU_UAPI_OK)
        return tu_u15_fail("c-input-submit", fixture->card, 0U, -1);
    if (expect_fault) {
        if (tu_ring_wait(ring, seqno) == 0 ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
                (GPGPU_ERR_KERNEL_FAULT | GPGPU_ERR_PAGE_FAULT) ||
            tu_u15_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                           GPGPU_REG_FAULT_SEQ_HI) != seqno ||
            tu_u15_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                           GPGPU_REG_COMPLETED_SEQ_HI) != completed_before ||
            regs[TU_REG_VM_FAULT_VA / sizeof(u32)] != fixture->va[4] ||
            regs[TU_REG_VM_FAULT_ACCESS / sizeof(u32)] != TU_VM_ACCESS_R ||
            regs[TU_REG_VM_FAULT_REASON / sizeof(u32)] !=
                TU_VM_REASON_PERMISSION)
            return tu_u15_fail("c-input-fault", fixture->card, 0U, -1);
        return 0;
    }
    if (tu_ring_wait(ring, seqno) != 0 ||
        regs[TU_REG_VM_TLB_MISSES / sizeof(u32)] != 2U ||
        regs[TU_REG_VM_TLB_HITS / sizeof(u32)] != 416U ||
        regs[TU_REG_WORKER0_JOBS / sizeof(u32)] != 1U ||
        regs[TU_REG_WORKER1_JOBS / sizeof(u32)] != 1U ||
        regs[TU_REG_CTA_COMPLETIONS / sizeof(u32)] != 2U)
        return tu_u15_fail("c-input-counts", fixture->card, 0U, -1);
    if (tu_u15_copy(fixture, 4U, 0U, output, sizeof(output), true) != 0)
        return tu_u15_fail("c-input-readback", fixture->card, 0U, -1);
    for (u32 i = 0; i < TU_U15_WORDS; ++i) {
        u32 a = fixture->card * 10000U + warm_round * 257U + i * 3U;
        u32 b = 71U + i * 5U;

        if (output[i] != a + 2U * b)
            return tu_u15_fail("c-input-value", fixture->card, i, -1);
    }
    return 0;
}

static int tu_u15_permission_pair(bool invalidate)
{
    TuU15Fixture fixture = {0};
    TuContext *old_context = NULL;
    TuRing *ring;
    int result = -1;

    if (tu_u15_setup(&fixture, 0U, invalidate ? 4U : 3U) != 0 ||
        tu_u15_dispatch(&fixture, 9U, 2U, 10U) != 0 ||
        tu_u15_upgrade_c_pte(&fixture, invalidate) != 0 ||
        tu_u15_c_as_input(&fixture, !invalidate, 9U) != 0)
        goto done;
    if (!invalidate) {
        ring = tu_bo_device_ring(0U);
        if (!ring || tu_ring_init(ring, &tu_devices[0], TU_RING_OFFSET,
                                   TU_RING_ENTRIES) != 0)
            goto done;
        int generation_status = tu_context_acquire(&fixture.owner,
                                                     fixture.context,
                                                     &old_context);

        if (generation_status == TU_UAPI_OK)
            tu_context_put(old_context);
        if (generation_status != TU_UAPI_STALE) {
            tu_u15_fail("reset-context-generation", 0U, 0U,
                         generation_status);
            goto done;
        }
    }
    result = 0;
done:
    if (fixture.context && tu_u15_cleanup(&fixture) != 0)
        return -1;
    return result;
}

int tu_test_unit15(void)
{
    TuU15Fixture first = {0}, other = {0};
    int result = -1;

    for (u32 card = 0; card < tu_device_count; ++card) {
        first = (TuU15Fixture){0};
        if (tu_u15_setup(&first, card, 0U) != 0 ||
            tu_u15_dispatch(&first, 1U, 2U, 10U) != 0 ||
            tu_u15_dispatch(&first, 2U, 2U, 0U) != 0)
            goto done;
        if (tu_gpu_vm_unmap(&first.owner, first.context,
                             first.va[2], 65536ULL) != TU_UAPI_OK ||
            tu_gpu_vm_map(&first.owner, first.context, first.va[2],
                           first.bo[5], 0U, 65536ULL,
                           TU_VM_ACCESS_R) != TU_UAPI_OK ||
            tu_u15_dispatch(&first, 3U, 5U, 2U) != 0)
            goto done;
        if (card == 0U) {
            if (tu_u15_setup(&other, 0U, 1U) != 0 ||
                tu_u15_dispatch(&other, 7U, 2U, 10U) != 0)
                goto done;
            if (tu_u15_cleanup(&other) != 0)
                return -1;
            other = (TuU15Fixture){0};
        }
        if (tu_u15_cleanup(&first) != 0)
            return -1;
        first = (TuU15Fixture){0};
    }
    if (tu_u15_permission_pair(false) != 0 ||
        tu_u15_permission_pair(true) != 0)
        goto done;
    result = 0;
    tu_puts("TU U15 CHECK two-worker TLB range, context and permission\n");
done:
    if (other.context && tu_u15_cleanup(&other) != 0)
        return -1;
    if (first.context && tu_u15_cleanup(&first) != 0)
        return -1;
    return result;
}
