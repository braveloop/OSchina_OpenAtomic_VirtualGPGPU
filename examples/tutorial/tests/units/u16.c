#include "gpu_vm.h"
#include "tu_contract.h"
#include "uapi.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_vec_add_start[], tu_gpu_vec_add_end[];
extern const u8 tu_gpu_worker_cancel_start[],
                tu_gpu_worker_cancel_end[];

#define TU_U14_OBJECTS 5U
#define TU_U14_CROSS_OFFSET (65536U - 16U)

typedef struct TuU14Fixture {
    TuTask owner;
    DmaBuffer bounce;
    u64 context;
    u64 bo[TU_U14_OBJECTS];
    u64 va[TU_U14_OBJECTS];
    u64 bytes[TU_U14_OBJECTS];
    u32 card;
} TuU14Fixture;

static int tu_u14_cleanup(TuU14Fixture *fixture);
static u64 tu_u14_read64(volatile u32 *regs, u32 low, u32 high);

static int tu_u14_fail(const char *phase, u32 card, u32 kind, int status)
{
    tu_puts("TU U16 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card=");
    tu_print_dec(card);
    tu_puts(" kind=");
    tu_print_dec(kind);
    tu_puts(" status=");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

#if TU_HAS_UNIT_36
static void tu_u14_finish_diag(TuU14Fixture *fixture, const char *phase,
                               const char *reason, u32 before_error,
                               u64 before_fault, u64 before_completed,
                               u32 before_generation, u32 before_head,
                               u32 before_tail, u32 before_window,
                               int reset_status)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                               .bar[0].addr;

    tu_puts("TU U16 FINISH FAIL phase=");
    tu_puts(phase);
    tu_puts(" reason=");
    tu_puts(reason);
    tu_puts(" reset_status=");
    tu_print_hex((u64)(u32)reset_status);
    tu_puts(" error_before/after=");
    tu_print_hex(before_error);
    tu_puts("/");
    tu_print_hex(regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)]);
    tu_puts(" fault_before/after=");
    tu_print_hex(before_fault);
    tu_puts("/");
    tu_print_hex(tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                               GPGPU_REG_FAULT_SEQ_HI));
    tu_puts(" completed_before/after=");
    tu_print_hex(before_completed);
    tu_puts("/");
    tu_print_hex(tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                               GPGPU_REG_COMPLETED_SEQ_HI));
    tu_puts(" generation_before/after=");
    tu_print_hex(before_generation);
    tu_puts("/");
    tu_print_hex(regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)]);
    tu_puts(" head_before/after=");
    tu_print_hex(before_head);
    tu_puts("/");
    tu_print_hex(regs[GPGPU_REG_RING_HEAD / sizeof(u32)]);
    tu_puts(" tail_before/after=");
    tu_print_hex(before_tail);
    tu_puts("/");
    tu_print_hex(regs[GPGPU_REG_RING_TAIL / sizeof(u32)]);
    tu_puts(" window_before/after=");
    tu_print_hex(before_window);
    tu_puts("/");
    tu_print_hex(regs[TU_REG_ENGINE_WINDOW_USED / sizeof(u32)]);
    tu_puts(" global/engine_busy=");
    tu_print_hex(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)]);
    tu_puts("/");
    tu_print_hex(regs[TU_REG_ENGINE_BUSY / sizeof(u32)]);
    tu_puts("\n");
}

static int tu_u14_finish_expected_fault(TuU14Fixture *fixture,
                                         const char *phase)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                               .bar[0].addr;
    TuRing *ring = tu_bo_device_ring(fixture->card);
    u32 before_error = regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)];
    u64 before_fault = tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                                     GPGPU_REG_FAULT_SEQ_HI);
    u64 before_completed = tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                                         GPGPU_REG_COMPLETED_SEQ_HI);
    u32 before_generation =
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    u32 before_head = regs[GPGPU_REG_RING_HEAD / sizeof(u32)];
    u32 before_tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    u32 before_window = regs[TU_REG_ENGINE_WINDOW_USED / sizeof(u32)];
    int reset_status;

    if (!ring) {
        tu_u14_finish_diag(fixture, phase, "missing-ring", before_error,
                           before_fault, before_completed, before_generation,
                           before_head, before_tail, before_window, -1);
        panic("tutorial U16 expected-fault ring missing");
    }
    for (u32 spin = 0; spin < 20000000U; ++spin) {
        if (!(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
              GPGPU_STATUS_BUSY) &&
            regs[TU_REG_ENGINE_BUSY / sizeof(u32)] == 0U)
            break;
    }
    if ((regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
         GPGPU_STATUS_BUSY) ||
        regs[TU_REG_ENGINE_BUSY / sizeof(u32)] != 0U ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] != before_error ||
        tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                       GPGPU_REG_FAULT_SEQ_HI) != before_fault ||
        tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                       GPGPU_REG_COMPLETED_SEQ_HI) != before_completed ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            before_generation) {
        tu_u14_finish_diag(fixture, phase, "not-quiet-or-changed",
                           before_error, before_fault, before_completed,
                           before_generation, before_head, before_tail,
                           before_window, -1);
        panic("tutorial U16 expected fault not quiet");
    }
    reset_status = tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                                TU_RING_ENTRIES);
    if (reset_status != 0 ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            before_generation + 1U ||
        ring->generation != before_generation + 1U ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] != 0U ||
        (regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
         (GPGPU_STATUS_BUSY | GPGPU_STATUS_ERROR)) != 0U ||
        regs[TU_REG_ENGINE_BUSY / sizeof(u32)] != 0U ||
        regs[TU_REG_ENGINE_WINDOW_USED / sizeof(u32)] != 0U ||
        regs[GPGPU_REG_RING_HEAD / sizeof(u32)] !=
            regs[GPGPU_REG_RING_TAIL / sizeof(u32)] ||
        ring->tail != regs[GPGPU_REG_RING_TAIL / sizeof(u32)]) {
        tu_u14_finish_diag(fixture, phase, "reset-ack", before_error,
                           before_fault, before_completed, before_generation,
                           before_head, before_tail, before_window,
                           reset_status);
        panic("tutorial U16 expected-fault reset not acknowledged");
    }
    return 0;
}
#else
#define tu_u14_finish_expected_fault(fixture, phase) 0
#endif

static int tu_u14_copy(TuU14Fixture *fixture, u32 object, u64 offset,
                       void *data, u32 bytes, bool from_vram)
{
    TuBoTransfer transfer = {0};
    u8 *staging = fixture->bounce.cpu_addr;
    u8 *value = data;
    int status;

    if (!data || !bytes || bytes > TU_DMA_PAGE_BYTES)
        return tu_u14_fail("copy-args", fixture->card, object, -1);
    if (!from_vram)
        for (u32 i = 0; i < bytes; ++i)
            staging[i] = value[i];
    status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                                  fixture->bo[object], offset,
                                  fixture->bounce.phys_addr, bytes,
                                  from_vram, &transfer);
    if (status != TU_UAPI_OK)
        return tu_u14_fail("copy-begin", fixture->card, object, status);
    status = tu_bo_transfer_wait(&transfer);
    if (!transfer.quiet) {
        tu_u14_fail("copy-not-quiet", fixture->card, object, status);
        panic("tutorial U16 DMA page not quiet");
    }
    tu_bo_transfer_end(&transfer);
    if (status != TU_UAPI_OK)
        return tu_u14_fail("copy-wait", fixture->card, object, status);
    if (from_vram)
        for (u32 i = 0; i < bytes; ++i)
            value[i] = staging[i];
    return 0;
}

static int tu_u14_cross(TuU14Fixture *fixture, u32 object,
                        u32 words[32], bool from_vram)
{
    if (tu_u14_copy(fixture, object, TU_U14_CROSS_OFFSET, words,
                     16U, from_vram) != 0 ||
        tu_u14_copy(fixture, object, 65536U,
                     ((u8 *)words) + 16U,
                     sizeof(u32) * 32U - 16U, from_vram) != 0)
        return -1;
    return 0;
}

static int tu_u14_setup(TuU14Fixture *fixture, u32 card)
{
    static const u64 address[TU_U14_OBJECTS] = {
        0x40000ULL, 0x60000ULL, 0x100000ULL,
        0x130000ULL, 0x160000ULL,
    };
    static const u32 permissions[TU_U14_OBJECTS] = {
        TU_VM_ACCESS_X, TU_VM_ACCESS_R, TU_VM_ACCESS_R,
        TU_VM_ACCESS_R, TU_VM_ACCESS_W,
    };
    int status;

    fixture->card = card;
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x1400U + card;
    status = tu_context_create(&fixture->owner, card,
                                &fixture->context);
    if (status != TU_UAPI_OK)
        return tu_u14_fail("setup-context", card, 0, status);
    status = dma_alloc_pages(0, &fixture->bounce);
    if (status != 0)
        return tu_u14_fail("setup-dma-page", card, 0, status);
    for (u32 i = 0; i < TU_U14_OBJECTS; ++i) {
        fixture->bytes[i] = i < 2U ? 65536ULL : 131072ULL;
        status = tu_bo_create(&fixture->owner, fixture->context,
                               fixture->bytes[i], &fixture->bo[i]);
        if (status != TU_UAPI_OK)
            return tu_u14_fail("setup-bo", card, i, status);
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  address[i], fixture->bytes[i],
                                  &fixture->va[i]);
        if (status != TU_UAPI_OK)
            return tu_u14_fail("setup-va", card, i, status);
        if (fixture->va[i] != address[i])
            return tu_u14_fail("setup-va-address", card, i, -1);
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[i], fixture->bo[i], 0,
                               fixture->bytes[i], permissions[i]);
        if (status != TU_UAPI_OK)
            return tu_u14_fail("setup-map", card, i, status);
    }
    return 0;
}

static u64 tu_u14_read64(volatile u32 *regs, u32 low, u32 high)
{
    u32 before, after, value;

    do {
        before = regs[high / sizeof(u32)];
        value = regs[low / sizeof(u32)];
        after = regs[high / sizeof(u32)];
    } while (before != after);
    return ((u64)after << 32) | value;
}

static int tu_u14_compute_fail(TuU14Fixture *fixture, const char *step,
                               int status, u64 seqno, u64 completed_before,
                               u32 reason, u32 access, u32 va,
                               u64 irq_before)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                               .bar[0].addr;

    tu_u14_fail(step, fixture->card, 0, status);
    tu_puts("TU U16 STATE seq=");
    tu_print_hex(seqno);
    tu_puts(" completed_before=");
    tu_print_hex(completed_before);
    tu_puts(" completed=");
    tu_print_hex(tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                               GPGPU_REG_COMPLETED_SEQ_HI));
    tu_puts(" fault_seq=");
    tu_print_hex(tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                               GPGPU_REG_FAULT_SEQ_HI));
    tu_puts(" error=");
    tu_print_hex(regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)]);
    tu_puts(" global=");
    tu_print_hex(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)]);
    tu_puts(" irq_enable=");
    tu_print_hex(regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)]);
    tu_puts(" irq_status=");
    tu_print_hex(regs[GPGPU_REG_IRQ_STATUS / sizeof(u32)]);
    tu_puts("\nTU U16 VM expected reason/access/va=");
    tu_print_hex(reason);
    tu_puts("/");
    tu_print_hex(access);
    tu_puts("/");
    tu_print_hex(va);
    tu_puts(" actual=");
    tu_print_hex(regs[TU_REG_VM_FAULT_REASON / sizeof(u32)]);
    tu_puts("/");
    tu_print_hex(regs[TU_REG_VM_FAULT_ACCESS / sizeof(u32)]);
    tu_puts("/");
    tu_print_hex(regs[TU_REG_VM_FAULT_VA / sizeof(u32)]);
    tu_puts(" context=");
    tu_print_hex(regs[TU_REG_VM_FAULT_CONTEXT / sizeof(u32)]);
    tu_puts(" select=");
    tu_print_hex(regs[TU_REG_VM_SELECT / sizeof(u32)]);
    tu_puts(" root=");
    tu_print_hex(tu_u14_read64(regs, TU_REG_VM_ROOT_LO,
                               TU_REG_VM_ROOT_HI));
    tu_puts(" generation=");
    tu_print_hex(regs[TU_REG_VM_GENERATION / sizeof(u32)]);
    tu_puts(" control=");
    tu_print_hex(regs[TU_REG_VM_CONTROL / sizeof(u32)]);
    tu_puts(" irq_count_before/after=");
    tu_print_dec(irq_before);
    tu_puts("/");
    tu_print_dec(tu_irq_count(fixture->card));
    tu_puts("\n");
    return -1;
}

static int tu_u14_compute(TuU14Fixture *fixture, u32 round,
                           u32 fault_reason, u32 fault_access,
                           u32 fault_va)
{
    const u32 code_bytes = (u32)(tu_gpu_vec_add_end -
                                  tu_gpu_vec_add_start);
    u32 args[3] = {
        (u32)(fixture->va[2] + TU_U14_CROSS_OFFSET),
        (u32)(fixture->va[3] + TU_U14_CROSS_OFFSET),
        (u32)(fixture->va[4] + TU_U14_CROSS_OFFSET),
    };
    u32 a[32], b[32], c[32];
    u64 seqno = 0;
    u64 irq_before = 0;
    u64 completed_before = 0;
    TuContext *context;
    u32 context_slot = 0;
    int status;
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                               .bar[0].addr;

    status = tu_context_resolve(&fixture->owner, fixture->context, &context);
    if (status != TU_UAPI_OK)
        return tu_u14_compute_fail(fixture, "compute-context", status,
                                   seqno, completed_before, fault_reason,
                                   fault_access, fault_va, irq_before);
    context_slot = tu_context_slot(context);
    if (!code_bytes || code_bytes > TU_DMA_PAGE_BYTES ||
        (code_bytes & 3U))
        return tu_u14_compute_fail(fixture, "compute-code-size", -1,
                                   seqno, completed_before, fault_reason,
                                   fault_access, fault_va, irq_before);
    for (u32 lane = 0; lane < 32U; ++lane) {
        a[lane] = fixture->card * 1000U + round * 101U + lane;
        b[lane] = 71U + round * 13U + 3U * lane;
        c[lane] = 0xdeadbeefU;
    }
    if (tu_u14_copy(fixture, 0, 0, (void *)tu_gpu_vec_add_start,
                     code_bytes, false) != 0 ||
        tu_u14_copy(fixture, 1, 0, args, sizeof(args), false) != 0 ||
        tu_u14_cross(fixture, 2, a, false) != 0 ||
        tu_u14_cross(fixture, 3, b, false) != 0 ||
        tu_u14_cross(fixture, 4, c, false) != 0)
        return tu_u14_compute_fail(fixture, "compute-upload", -1,
                                   seqno, completed_before, fault_reason,
                                   fault_access, fault_va, irq_before);
    regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] = 0;
    regs[GPGPU_REG_IRQ_ACK / sizeof(u32)] =
        GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
    mmio_mb();
    regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] =
        GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
    mmio_mb();
    irq_before = tu_irq_count(fixture->card);
    completed_before = tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                                     GPGPU_REG_COMPLETED_SEQ_HI);
    status = tu_gpu_vm_submit(&fixture->owner, fixture->context,
                              fixture->va[0], fixture->va[1],
                              1U, 32U, 0U, &seqno);
    if (status != TU_UAPI_OK)
        return tu_u14_compute_fail(fixture, "compute-submit", status,
                                   seqno, completed_before, fault_reason,
                                   fault_access, fault_va, irq_before);
    if (fault_reason) {
        status = tu_ring_wait(tu_bo_device_ring(fixture->card), seqno);
        if (status == 0 ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
                (GPGPU_ERR_KERNEL_FAULT | GPGPU_ERR_PAGE_FAULT) ||
            tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                          GPGPU_REG_FAULT_SEQ_HI) != seqno ||
            tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                          GPGPU_REG_COMPLETED_SEQ_HI) != completed_before ||
            regs[TU_REG_VM_FAULT_VA / sizeof(u32)] != fault_va ||
            regs[TU_REG_VM_FAULT_CONTEXT / sizeof(u32)] !=
                context_slot ||
            regs[TU_REG_VM_FAULT_ACCESS / sizeof(u32)] != fault_access ||
            regs[TU_REG_VM_FAULT_REASON / sizeof(u32)] != fault_reason)
            return tu_u14_compute_fail(fixture, "compute-expected-fault",
                                       status, seqno, completed_before,
                                       fault_reason, fault_access, fault_va,
                                       irq_before);
        {
            u32 first_error = regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)];
            u32 first_va = regs[TU_REG_VM_FAULT_VA / sizeof(u32)];
            u32 first_context = regs[TU_REG_VM_FAULT_CONTEXT / sizeof(u32)];
            u32 first_access = regs[TU_REG_VM_FAULT_ACCESS / sizeof(u32)];
            u32 first_reason = regs[TU_REG_VM_FAULT_REASON / sizeof(u32)];
            u32 first_select = regs[TU_REG_VM_SELECT / sizeof(u32)];

            /* An invalid later MMIO write cannot replace the first fault. */
            regs[TU_REG_VM_SELECT / sizeof(u32)] = TU_VM_MAX_CONTEXTS;
            mmio_mb();
            if (regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] != first_error ||
                tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                              GPGPU_REG_FAULT_SEQ_HI) != seqno ||
                tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                              GPGPU_REG_COMPLETED_SEQ_HI) !=
                    completed_before ||
                regs[TU_REG_VM_FAULT_VA / sizeof(u32)] != first_va ||
                regs[TU_REG_VM_FAULT_CONTEXT / sizeof(u32)] != first_context ||
                regs[TU_REG_VM_FAULT_ACCESS / sizeof(u32)] != first_access ||
                regs[TU_REG_VM_FAULT_REASON / sizeof(u32)] != first_reason ||
                regs[TU_REG_VM_SELECT / sizeof(u32)] != first_select)
                return tu_u14_compute_fail(fixture, "compute-first-fault",
                                           status, seqno, completed_before,
                                           fault_reason, fault_access,
                                           fault_va, irq_before);
        }
        (void)tu_u14_finish_expected_fault(fixture, "compute-fault");
        return 0;
    }
    status = tu_ring_wait(tu_bo_device_ring(fixture->card), seqno);
    if (status != 0)
        return tu_u14_compute_fail(fixture, "compute-wait", status,
                                   seqno, completed_before, fault_reason,
                                   fault_access, fault_va, irq_before);
    if (tu_u14_cross(fixture, 4, c, true) != 0)
        return tu_u14_compute_fail(fixture, "compute-readback", -1,
                                   seqno, completed_before, fault_reason,
                                   fault_access, fault_va, irq_before);
    for (u32 lane = 0; lane < 32U; ++lane)
        if (c[lane] != a[lane] + b[lane]) {
            tu_puts("TU U16 VALUE lane/actual/expected=");
            tu_print_dec(lane);
            tu_puts("/");
            tu_print_hex(c[lane]);
            tu_puts("/");
            tu_print_hex(a[lane] + b[lane]);
            tu_puts("\n");
            return tu_u14_compute_fail(fixture, "compute-value", -1,
                                       seqno, completed_before, fault_reason,
                                       fault_access, fault_va, irq_before);
        }
    for (u32 spin = 0; spin < 1000000U &&
         tu_irq_count(fixture->card) == irq_before; ++spin)
        __asm__ volatile("nop");
    if (tu_irq_count(fixture->card) <= irq_before)
        return tu_u14_compute_fail(fixture, "compute-irq", -1,
                                   seqno, completed_before, fault_reason,
                                   fault_access, fault_va, irq_before);
    return 0;
}

static int tu_u14_patch_pte(TuU14Fixture *fixture, u32 va,
                            bool malformed)
{
    TuContext *context;
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                               .bar[0].addr;
    u64 root, table;
    u32 slot, l1, l2;
    u8 *entry;

    if (tu_context_resolve(&fixture->owner, fixture->context,
                            &context) != TU_UAPI_OK)
        return -1;
    slot = tu_context_slot(context);
    l1 = va >> 24;
    l2 = (va >> TU_VM_PAGE_SHIFT) & 0xffU;
    regs[TU_REG_VM_SELECT / sizeof(u32)] = slot;
    mmio_mb();
    if (regs[TU_REG_VM_SELECT / sizeof(u32)] != slot)
        return -1;
    root = tu_u14_read64(regs, TU_REG_VM_ROOT_LO, TU_REG_VM_ROOT_HI);
    if (!root || (root & (TU_VM_TABLE_ALIGN - 1U)))
        return -1;
    table = root + TU_VM_TABLE_ALIGN * (1U + l1);
    regs[TU_REG_VM_CONTROL / sizeof(u32)] = 0;
    mmio_mb();
    if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
        tu_dma_transfer(tu_bo_device_ring(fixture->card),
                         fixture->bounce.phys_addr, table,
                         TU_DMA_PAGE_BYTES, true) != 0)
        return -1;
    entry = (u8 *)fixture->bounce.cpu_addr + l2 * sizeof(u64);
    for (u32 i = 0; i < 8U; ++i)
        entry[i] = 0;
    if (malformed) {
        entry[0] = 1U;
        entry[7] = 0x80U; /* Reserved PTE bit, not a missing entry. */
    }
    if (tu_dma_transfer(tu_bo_device_ring(fixture->card),
                         fixture->bounce.phys_addr, table,
                         TU_DMA_PAGE_BYTES, false) != 0)
        return -1;
    regs[TU_REG_VM_CONTROL / sizeof(u32)] = TU_VM_CONTROL_ENABLE;
    mmio_mb();
    return regs[TU_REG_VM_CONTROL / sizeof(u32)] ==
           TU_VM_CONTROL_ENABLE ? 0 : -1;
}

static int tu_u14_permission_fault(u32 target, u32 permission)
{
    TuU14Fixture fixture = {0};
    int result = -1;

    if (tu_u14_setup(&fixture, 0U) != 0)
        goto done;
    if (tu_gpu_vm_unmap(&fixture.owner, fixture.context,
                         fixture.va[target], fixture.bytes[target]) !=
            TU_UAPI_OK ||
        tu_gpu_vm_map(&fixture.owner, fixture.context,
                       fixture.va[target], fixture.bo[target], 0,
                       fixture.bytes[target], permission) != TU_UAPI_OK ||
        tu_u14_compute(&fixture, 3U + target,
                        TU_VM_REASON_PERMISSION,
                        target == 0U ? TU_VM_ACCESS_X :
                        target == 4U ? TU_VM_ACCESS_W : TU_VM_ACCESS_R,
                        (u32)fixture.va[target] +
                        (target == 0U ? 0U : TU_U14_CROSS_OFFSET)) != 0)
        goto done;
    result = 0;
done:
    if (fixture.context && tu_u14_cleanup(&fixture) != 0)
        return -1;
    return result;
}

static int tu_u14_table_fault(bool malformed)
{
    TuU14Fixture fixture = {0};
    int result = -1;

    if (tu_u14_setup(&fixture, 0U) != 0 ||
        tu_u14_patch_pte(&fixture,
                         (u32)(fixture.va[2] + 65536U),
                         malformed) != 0 ||
        tu_u14_compute(&fixture, malformed ? 8U : 7U,
                        malformed ? TU_VM_REASON_BAD_PTE :
                                    TU_VM_REASON_MISSING,
                        TU_VM_ACCESS_R,
                        (u32)(fixture.va[2] + 65536U)) != 0)
        goto done;
    result = 0;
done:
    if (fixture.context && tu_u14_cleanup(&fixture) != 0)
        return -1;
    return result;
}

/* kind 0: low VM VA, 1: raw physical OOB, 2: unknown VM flag. */
static int tu_u14_direct_fault(u32 kind)
{
    TuU14Fixture fixture = {0};
    TuContext *context;
    TuRing *ring;
    volatile u32 *regs;
    volatile GPGPUCommand *slot;
    GPGPUCommand command = {0};
    u64 completed_before;
    int result = -1;

    if (tu_u14_setup(&fixture, 0U) != 0 ||
        tu_context_resolve(&fixture.owner, fixture.context,
                            &context) != TU_UAPI_OK)
        goto done;
    ring = tu_bo_device_ring(0U);
    regs = (volatile u32 *)tu_devices[0].bar[0].addr;
    if (!ring || regs[GPGPU_REG_RING_HEAD / sizeof(u32)] != ring->tail)
        goto done;
    completed_before = tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                                     GPGPU_REG_COMPLETED_SEQ_HI);
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.seqno = ring->next_seq++;
    command.flags = kind == 1U ? 0U :
                    GPGPU_CMD_FLAG_VM | tu_context_slot(context);
    if (kind == 2U)
        command.flags |= 0x10000U;
    command.kernel_addr = kind == 0U ? 0x1000ULL :
                          kind == 1U ? TU_VRAM_SIZE : fixture.va[0];
    command.kernel_args = kind == 1U ? 0U : fixture.va[1];
    command.grid_dim[0] = 1U;
    command.grid_dim[1] = command.grid_dim[2] = 1U;
    command.block_dim[0] = 32U;
    command.block_dim[1] = command.block_dim[2] = 1U;
    slot = (volatile GPGPUCommand *)(ring->card->bar[2].addr +
        ring->offset + (ring->tail & (ring->entries - 1U)) *
        GPGPU_CMD_SIZE);
    *slot = command;
    mmio_release();
    regs[GPGPU_REG_RING_TAIL / sizeof(u32)] = ++ring->tail;
    regs[GPGPU_REG_RING_CTRL / sizeof(u32)] = GPGPU_RING_ENABLE;
    mmio_mb();
    *(volatile u32 *)ring->card->bar[4].addr = 1U;
    if (tu_ring_wait(ring, command.seqno) == 0 ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
            (kind == 2U ? GPGPU_ERR_INVALID_CMD :
             kind == 0U ? GPGPU_ERR_KERNEL_FAULT |
                          GPGPU_ERR_PAGE_FAULT : GPGPU_ERR_KERNEL_FAULT) ||
        tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                      GPGPU_REG_FAULT_SEQ_HI) != command.seqno ||
        tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                      GPGPU_REG_COMPLETED_SEQ_HI) != completed_before ||
        regs[TU_REG_VM_FAULT_VA / sizeof(u32)] !=
            (kind == 0U ? 0x1000U : 0U) ||
        regs[TU_REG_VM_FAULT_REASON / sizeof(u32)] !=
            (kind == 0U ? TU_VM_REASON_RANGE : 0U))
        goto done;
    (void)tu_u14_finish_expected_fault(&fixture, "direct-fault");
    result = 0;
done:
    if (fixture.context && tu_u14_cleanup(&fixture) != 0)
        return -1;
    return result;
}

/* Invalid raw configuration writes preserve the selected VM state. */
static int tu_u14_config_fault(u32 kind)
{
    TuU14Fixture fixture = {0};
    volatile u32 *regs = NULL;
    u32 select_before = 0, root_lo_before = 0, root_hi_before = 0;
    u32 generation_before = 0, control_before = 0;
    u64 irq_before = 0;
    u64 completed_before = 0;
    bool baseline_ready = false;
    const char *phase = "setup";
    int result = -1;

    if (tu_u14_setup(&fixture, 0U) != 0)
        goto done;
    regs = (volatile u32 *)tu_devices[0].bar[0].addr;
    phase = "mask-clear";
    regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] = 0;
    mmio_mb();
    regs[GPGPU_REG_IRQ_ACK / sizeof(u32)] =
        GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
    mmio_mb();
    if (regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] != 0 ||
        regs[GPGPU_REG_IRQ_STATUS / sizeof(u32)] != 0)
        goto done;
    irq_before = tu_irq_count(0U);
    phase = "config-prepare";
    if (kind == 1U) {
        regs[TU_REG_VM_CONTROL / sizeof(u32)] = 0;
        mmio_mb();
        if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0)
            goto done;
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] |= 1U;
        mmio_mb();
        if (!(regs[TU_REG_VM_ROOT_LO / sizeof(u32)] & 1U))
            goto done;
    }
    select_before = regs[TU_REG_VM_SELECT / sizeof(u32)];
    root_lo_before = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    root_hi_before = regs[TU_REG_VM_ROOT_HI / sizeof(u32)];
    generation_before = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    control_before = regs[TU_REG_VM_CONTROL / sizeof(u32)];
    completed_before = tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                                     GPGPU_REG_COMPLETED_SEQ_HI);
    baseline_ready = true;
    phase = "masked-latch";
    if (kind == 0U)
        regs[TU_REG_VM_SELECT / sizeof(u32)] = TU_VM_MAX_CONTEXTS;
    else if (kind == 1U)
        regs[TU_REG_VM_CONTROL / sizeof(u32)] = TU_VM_CONTROL_ENABLE;
    else
        regs[TU_REG_VM_CONTROL / sizeof(u32)] = 2U;
    mmio_mb();
    if (regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
            GPGPU_ERR_INVALID_CMD ||
        !(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
          GPGPU_STATUS_ERROR) ||
        regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] != 0 ||
        regs[GPGPU_REG_IRQ_STATUS / sizeof(u32)] != GPGPU_IRQ_ERROR ||
        tu_irq_count(0U) != irq_before ||
        tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                      GPGPU_REG_FAULT_SEQ_HI) != 0 ||
        tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                      GPGPU_REG_COMPLETED_SEQ_HI) != completed_before ||
        regs[TU_REG_VM_SELECT / sizeof(u32)] != select_before ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_lo_before ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != root_hi_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation_before ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != control_before)
        goto done;
    phase = "unmask-delivery";
    regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] = GPGPU_IRQ_ERROR;
    mmio_mb();
    for (u32 spin = 0; spin < 1000000U &&
         tu_irq_count(0U) == irq_before; ++spin)
        __asm__ volatile("nop");
    mmio_acquire();
    if (tu_irq_count(0U) != irq_before + 1U ||
        regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] != GPGPU_IRQ_ERROR ||
        (regs[GPGPU_REG_IRQ_STATUS / sizeof(u32)] & GPGPU_IRQ_ERROR) != 0 ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
            GPGPU_ERR_INVALID_CMD ||
        !(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
          GPGPU_STATUS_ERROR) ||
        tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                      GPGPU_REG_FAULT_SEQ_HI) != 0 ||
        tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                      GPGPU_REG_COMPLETED_SEQ_HI) != completed_before ||
        regs[TU_REG_VM_SELECT / sizeof(u32)] != select_before ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_lo_before ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != root_hi_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation_before ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != control_before)
        goto done;
    (void)tu_u14_finish_expected_fault(&fixture, "config-fault");
    result = 0;
done:
    if (result != 0 && regs) {
        tu_puts("TU U16 CONFIG FAIL phase=");
        tu_puts(phase);
        tu_puts(" kind=");
        tu_print_dec(kind);
        tu_puts(" error/global/irq_enable/irq_status/count=");
        tu_print_hex(regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)]);
        tu_puts("/");
        tu_print_hex(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)]);
        tu_puts("/");
        tu_print_hex(regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)]);
        tu_puts("/");
        tu_print_hex(regs[GPGPU_REG_IRQ_STATUS / sizeof(u32)]);
        tu_puts("/");
        tu_print_dec(tu_irq_count(0U));
        tu_puts(" irq_before=");
        tu_print_dec(irq_before);
        tu_puts(" fault_seq/completed=");
        tu_print_hex(tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                                   GPGPU_REG_FAULT_SEQ_HI));
        tu_puts("/");
        tu_print_hex(tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                                   GPGPU_REG_COMPLETED_SEQ_HI));
        tu_puts("\nTU U16 CONFIG actual select/root_lo/root_hi/gen/control=");
        tu_print_hex(regs[TU_REG_VM_SELECT / sizeof(u32)]);
        tu_puts("/");
        tu_print_hex(regs[TU_REG_VM_ROOT_LO / sizeof(u32)]);
        tu_puts("/");
        tu_print_hex(regs[TU_REG_VM_ROOT_HI / sizeof(u32)]);
        tu_puts("/");
        tu_print_hex(regs[TU_REG_VM_GENERATION / sizeof(u32)]);
        tu_puts("/");
        tu_print_hex(regs[TU_REG_VM_CONTROL / sizeof(u32)]);
        if (baseline_ready) {
            tu_puts(" before=");
            tu_print_hex(select_before);
            tu_puts("/");
            tu_print_hex(root_lo_before);
            tu_puts("/");
            tu_print_hex(root_hi_before);
            tu_puts("/");
            tu_print_hex(generation_before);
            tu_puts("/");
            tu_print_hex(control_before);
            tu_puts(" completed_before=");
            tu_print_hex(completed_before);
        }
        tu_puts("\n");
    }
    if (fixture.context && tu_u14_cleanup(&fixture) != 0)
        return -1;
    return result;
}

/* Only an observed in-flight worker makes CONTROL=0 an invalid write. */
static int tu_u14_active_reject(void)
{
    TuU14Fixture fixture = {0};
    volatile u32 *regs;
    TuRing *ring;
    u32 values[1024];
    u32 args[4];
    u32 code_bytes = (u32)(tu_gpu_worker_cancel_end -
                            tu_gpu_worker_cancel_start);
    int result = -1;

    if (tu_u14_setup(&fixture, 0U) != 0 ||
        !code_bytes || code_bytes > TU_DMA_PAGE_BYTES ||
        tu_u14_copy(&fixture, 0U, 0U,
                     (void *)tu_gpu_worker_cancel_start,
                     code_bytes, false) != 0)
        goto done;
    regs = (volatile u32 *)tu_devices[0].bar[0].addr;
    ring = tu_bo_device_ring(0U);
    if (!ring)
        goto done;
    for (u32 attempt = 0; attempt < 16U; ++attempt) {
        u32 round = attempt + 1U;
        u64 completed_before, seqno;
        bool observed_busy = false;
        bool raced_to_idle = false;

        for (u32 chunk = 0; chunk < 2U; ++chunk) {
            for (u32 at = 0; at < 1024U; ++at)
                values[at] = round * 257U +
                             (chunk * 1024U + at) * 3U;
            if (tu_u14_copy(&fixture, 2U,
                             TU_U14_CROSS_OFFSET + chunk * 4096U,
                             values, 4096U, false) != 0)
                goto done;
            for (u32 at = 0; at < 1024U; ++at)
                values[at] = 0xdeadbeefU;
            if (tu_u14_copy(&fixture, 4U,
                             TU_U14_CROSS_OFFSET + chunk * 4096U,
                             values, 4096U, false) != 0)
                goto done;
        }
        args[0] = (u32)(fixture.va[2] + TU_U14_CROSS_OFFSET);
        args[1] = (u32)(fixture.va[4] + TU_U14_CROSS_OFFSET);
        args[2] = round;
        args[3] = 128U;
        if (tu_u14_copy(&fixture, 1U, 0U, args,
                         sizeof(args), false) != 0)
            goto done;
        regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] = 0;
        regs[GPGPU_REG_IRQ_ACK / sizeof(u32)] =
            GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
        mmio_mb();
        regs[GPGPU_REG_IRQ_ENABLE / sizeof(u32)] =
            GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR;
        mmio_mb();
        completed_before = tu_u14_read64(regs,
                              GPGPU_REG_COMPLETED_SEQ_LO,
                              GPGPU_REG_COMPLETED_SEQ_HI);
        if (tu_gpu_vm_submit(&fixture.owner, fixture.context,
                              fixture.va[0], fixture.va[1],
                              16U, 128U, 2U * 128U * 4U + 4U,
                              &seqno) != TU_UAPI_OK)
            goto done;
        for (u32 spin = 0; spin < 1000000U; ++spin) {
            if (regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
                GPGPU_STATUS_BUSY) {
                observed_busy = true;
                break;
            }
            if (tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                              GPGPU_REG_COMPLETED_SEQ_HI) >= seqno)
                break;
        }
        if (observed_busy) {
            regs[TU_REG_VM_CONTROL / sizeof(u32)] = 0;
            mmio_mb();
            if (regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] == 0 &&
                regs[TU_REG_VM_CONTROL / sizeof(u32)] == 0) {
                /* Completion won the race; this was a legal idle disable. */
                raced_to_idle = true;
            } else if (regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
                           GPGPU_ERR_INVALID_CMD ||
                       regs[TU_REG_VM_CONTROL / sizeof(u32)] !=
                           TU_VM_CONTROL_ENABLE)
                goto done;
            if (!raced_to_idle) {
                if (tu_u14_read64(regs, GPGPU_REG_FAULT_SEQ_LO,
                                  GPGPU_REG_FAULT_SEQ_HI) != 0)
                    goto done;
                for (u32 spin = 0; spin < 20000000U; ++spin) {
                    if (!(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
                          GPGPU_STATUS_BUSY))
                        break;
                }
                if (regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
                        GPGPU_STATUS_BUSY ||
                    tu_u14_read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                                  GPGPU_REG_COMPLETED_SEQ_HI) !=
                        completed_before ||
                    (regs[GPGPU_REG_IRQ_STATUS / sizeof(u32)] &
                     GPGPU_IRQ_KERNEL_DONE))
                    goto done;
                (void)tu_u14_finish_expected_fault(&fixture,
                                                    "active-reject");
                result = 0;
                break;
            }
        }
        if (tu_ring_wait(ring, seqno) != 0)
            goto done;
        for (u32 chunk = 0; chunk < 2U; ++chunk) {
            if (tu_u14_copy(&fixture, 4U,
                             TU_U14_CROSS_OFFSET + chunk * 4096U,
                             values, 4096U, true) != 0)
                goto done;
            for (u32 at = 0; at < 1024U; ++at) {
                u32 linear = chunk * 1024U + at;
                u32 cta = linear >> 7U;
                u32 tid = linear & 127U;
                u32 prior = cta * 128U + ((tid + 96U) & 127U);
                u32 next = cta * 128U + ((tid + 32U) & 127U);
                u32 current_value = round * 257U + linear * 3U;
                u32 expected = 2U * current_value +
                    (round * 257U + prior * 3U) +
                    (round * 257U + next * 3U) +
                    2U * (cta + round) +
                    64U * (tid + cta + round + 1U);

                if (values[at] != expected)
                    goto done;
            }
        }
        if (raced_to_idle) {
            regs[TU_REG_VM_CONTROL / sizeof(u32)] = TU_VM_CONTROL_ENABLE;
            mmio_mb();
            if (regs[TU_REG_VM_CONTROL / sizeof(u32)] !=
                    TU_VM_CONTROL_ENABLE ||
                regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
                goto done;
        }
    }
done:
    if (fixture.context && tu_u14_cleanup(&fixture) != 0)
        return -1;
    return result;
}

static int tu_u14_cleanup(TuU14Fixture *fixture)
{
    int status = 0;
    int operation_status;

    operation_status = tu_gpu_vm_drop_owner(&fixture->owner);
    if (operation_status != TU_UAPI_OK) {
        tu_u14_fail("cleanup-vm", fixture->card, 0, operation_status);
        status = -1;
    }
    operation_status = tu_gpuva_drop_owner(&fixture->owner);
    if (operation_status != TU_UAPI_OK) {
        tu_u14_fail("cleanup-va", fixture->card, 0, operation_status);
        status = -1;
    }
    operation_status = tu_bo_drop_owner(&fixture->owner);
    if (operation_status != TU_UAPI_OK) {
        tu_u14_fail("cleanup-bo", fixture->card, 0, operation_status);
        status = -1;
    }
    if (fixture->context) {
        operation_status = tu_context_destroy(&fixture->owner,
                                               fixture->context);
        if (operation_status != TU_UAPI_OK) {
            tu_u14_fail("cleanup-context", fixture->card, 0,
                         operation_status);
            status = -1;
        }
    }
    if (status == 0 && fixture->bounce.cpu_addr)
        dma_free_pages(&fixture->bounce);
    return status;
}

/* A real read-only U page exercises the dispatcher/copyin primitive. */
static int tu_u14_readonly_request(void)
{
    TuU14Fixture fixture = {0};
    u64 root = 0, readonly = 0;
    u8 snapshot[sizeof(TuVmMap)];
    TuVmMap *map;
    TuVmUnmap *unmap;
    int result = -1;

    fixture.owner.slot = 0U;
    fixture.owner.generation = 0x1414U;
    fixture.card = 0U;
    fixture.bytes[0] = 65536ULL;
    if (tu_context_create(&fixture.owner, 0U,
                           &fixture.context) != TU_UAPI_OK ||
        tu_bo_create(&fixture.owner, fixture.context,
                      fixture.bytes[0], &fixture.bo[0]) != TU_UAPI_OK ||
        tu_gpuva_reserve(&fixture.owner, fixture.context,
                         0x200000ULL, fixture.bytes[0],
                         &fixture.va[0]) != TU_UAPI_OK ||
        tu_task_allocate_page(&fixture.owner, TU_PAGE_TABLE, &root) != 0)
        goto done;
    fixture.owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&fixture.owner, TU_PAGE_USER,
                              &readonly) != 0 ||
        tu_task_map_page(&fixture.owner, 0x500000ULL, readonly,
                         PTE_U | PTE_R) != 0)
        goto done;
    memset((void *)readonly, 0, PAGE_SIZE);
    map = (TuVmMap *)readonly;
    map->header.version = TU_UAPI_VERSION;
    map->header.size = sizeof(*map);
    map->context = fixture.context;
    map->address = fixture.va[0];
    map->bo_handle = fixture.bo[0];
    map->bytes = fixture.bytes[0];
    map->permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    for (u32 i = 0; i < sizeof(*map); ++i)
        snapshot[i] = ((u8 *)map)[i];
    if (tu_uapi_dispatch(&fixture.owner, TU_UAPI_VM_MAP,
                          0x500000ULL, sizeof(*map)) != TU_UAPI_OK)
        goto done;
    for (u32 i = 0; i < sizeof(*map); ++i)
        if (((u8 *)map)[i] != snapshot[i])
            goto done;
    memset((void *)readonly, 0, PAGE_SIZE);
    unmap = (TuVmUnmap *)readonly;
    unmap->header.version = TU_UAPI_VERSION;
    unmap->header.size = sizeof(*unmap);
    unmap->context = fixture.context;
    unmap->address = fixture.va[0];
    unmap->bytes = fixture.bytes[0];
    for (u32 i = 0; i < sizeof(*unmap); ++i)
        snapshot[i] = ((u8 *)unmap)[i];
    if (tu_uapi_dispatch(&fixture.owner, TU_UAPI_VM_UNMAP,
                          0x500000ULL, sizeof(*unmap)) != TU_UAPI_OK)
        goto done;
    for (u32 i = 0; i < sizeof(*unmap); ++i)
        if (((u8 *)unmap)[i] != snapshot[i])
            goto done;
    if (tu_gpuva_release(&fixture.owner, fixture.context,
                          fixture.va[0], fixture.bytes[0]) != TU_UAPI_OK ||
        tu_bo_destroy(&fixture.owner, fixture.context,
                       fixture.bo[0]) != TU_UAPI_OK)
        goto done;
    result = 0;
done:
    if (fixture.context && tu_u14_cleanup(&fixture) != 0)
        return -1;
    tu_task_release(&fixture.owner);
    return result;
}

int tu_test_unit16(void)
{
    TuU14Fixture fixture = {0};
    int result = -1;

    if (tu_run_user_unit(16U) != 0)
        return tu_u14_fail("user", 0, 0, -1);
    if (tu_u14_readonly_request() != 0)
        return tu_u14_fail("ro-request", 0, 0, -1);
    for (u32 card = 0; card < tu_device_count; ++card) {
        fixture = (TuU14Fixture){0};
        if (tu_u14_setup(&fixture, card) != 0) {
            tu_u14_fail("setup", card, 0, -1);
            goto done;
        }
        if (tu_u14_compute(&fixture, 1U, 0, 0, 0) != 0) {
            tu_u14_fail("compute-round1", card, 0, -1);
            goto done;
        }
        if (tu_u14_compute(&fixture, 2U, 0, 0, 0) != 0) {
            tu_u14_fail("compute-round2", card, 0, -1);
            goto done;
        }
        if (tu_u14_cleanup(&fixture) != 0)
            return -1;
        fixture = (TuU14Fixture){0};
    }
    if (tu_u14_permission_fault(0U, TU_VM_ACCESS_R) != 0)
        return tu_u14_fail("perm-X", 0, 0, -1);
    if (tu_u14_permission_fault(2U, TU_VM_ACCESS_W) != 0)
        return tu_u14_fail("perm-R", 0, 2, -1);
    if (tu_u14_permission_fault(4U, TU_VM_ACCESS_R) != 0)
        return tu_u14_fail("perm-W", 0, 4, -1);
    if (tu_u14_table_fault(false) != 0)
        return tu_u14_fail("table-missing", 0, 0, -1);
    if (tu_u14_table_fault(true) != 0)
        return tu_u14_fail("table-bad", 0, 1, -1);
    if (tu_u14_direct_fault(0U) != 0)
        return tu_u14_fail("direct", 0, 0, -1);
    if (tu_u14_direct_fault(1U) != 0)
        return tu_u14_fail("direct", 0, 1, -1);
    if (tu_u14_direct_fault(2U) != 0)
        return tu_u14_fail("direct", 0, 2, -1);
    if (tu_u14_config_fault(0U) != 0)
        return tu_u14_fail("config", 0, 0, -1);
    if (tu_u14_config_fault(1U) != 0)
        return tu_u14_fail("config", 0, 1, -1);
    if (tu_u14_config_fault(2U) != 0)
        return tu_u14_fail("config", 0, 2, -1);
    if (tu_u14_active_reject() != 0)
        return tu_u14_fail("active", 0, 0, -1);
    tu_puts("TU U16 CHECK nonidentity, permissions and PTE faults\n");
    result = 0;
done:
    if (fixture.context && tu_u14_cleanup(&fixture) != 0)
        return -1;
    return result;
}
