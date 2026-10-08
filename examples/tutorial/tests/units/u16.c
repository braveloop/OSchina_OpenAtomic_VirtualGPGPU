#include "gpu_vm.h"
#include "uapi.h"
#include "tu_contract.h"
#include <rvos/mmio.h>

extern const u8 tu_gpu_tlb_probe_start[], tu_gpu_tlb_probe_end[];

#define TU_U16_OBJECTS 5U
#define TU_U16_WORDS 64U

typedef struct TuU16Fixture {
    TuTask owner;
    DmaBuffer bounce;
    u64 context;
    u64 bo[TU_U16_OBJECTS];
    u64 va[TU_U16_OBJECTS];
    u32 card;
} TuU16Fixture;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U16 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int copy(TuU16Fixture *fixture, u32 object, void *data,
                u32 bytes, bool readback)
{
    TuBoTransfer transfer = {0};
    u8 *page = fixture->bounce.cpu_addr;
    u8 *value = data;
    int status;

    if (object >= TU_U16_OBJECTS || !page || !bytes ||
        bytes > TU_DMA_PAGE_BYTES)
        return fail("copy-args", fixture->card, -1);
    if (!readback)
        for (u32 i = 0; i < bytes; ++i)
            page[i] = value[i];
    status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                                  fixture->bo[object], 0,
                                  fixture->bounce.phys_addr, bytes,
                                  readback, &transfer);
    if (status != TU_UAPI_OK)
        return fail("copy-begin", fixture->card, status);
    status = tu_bo_transfer_wait(&transfer);
    if (!transfer.quiet)
        panic("tutorial U16 DMA page not quiet");
    tu_bo_transfer_end(&transfer);
    if (status != TU_UAPI_OK)
        return fail("copy-wait", fixture->card, status);
    if (readback)
        for (u32 i = 0; i < bytes; ++i)
            value[i] = page[i];
    return 0;
}

static int cleanup(TuU16Fixture *fixture)
{
    if (tu_gpu_vm_drop_owner(&fixture->owner) != TU_UAPI_OK ||
        tu_gpuva_drop_owner(&fixture->owner) != TU_UAPI_OK ||
        tu_bo_drop_owner(&fixture->owner) != TU_UAPI_OK)
        return fail("cleanup-objects", fixture->card, -1);
    if (fixture->context &&
        tu_context_destroy(&fixture->owner, fixture->context) != TU_UAPI_OK)
        return fail("cleanup-context", fixture->card, -1);
    if (fixture->bounce.cpu_addr)
        dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    return 0;
}

static int readonly_bind(TuU16Fixture *fixture)
{
    u64 root, request_page, operation_page;
    TuVmBind *request;
    TuVmBindOp *ops;
    u8 before[sizeof(TuVmBind)];
    u8 tail[24];
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                                   .bar[0].addr;
    u32 root_before, gen_before, control_before;

    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE, &root) != 0)
        return fail("readonly-root", fixture->card, -1);
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                               &request_page) != 0 ||
        tu_task_map_page(&fixture->owner, 0x500000ULL, request_page,
                         PTE_U | PTE_R) != 0 ||
        tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                               &operation_page) != 0 ||
        tu_task_map_page(&fixture->owner, 0x502000ULL, operation_page,
                         PTE_U | PTE_R) != 0)
        return fail("readonly-map", fixture->card, -1);
    memset((void *)request_page, 0, PAGE_SIZE);
    memset((void *)operation_page, 0, PAGE_SIZE);
    request = (TuVmBind *)request_page;
    ops = (TuVmBindOp *)operation_page;
    request->header.version = TU_UAPI_VERSION;
    request->header.size = sizeof(*request);
    request->context = fixture->context;
    request->operations = 0x502000ULL;
    request->count = 2U;
    for (u32 i = 0; i < 2U; ++i) {
        ops[i].operation = TU_VM_BIND_PROTECT;
        ops[i].permissions = TU_VM_ACCESS_R;
        ops[i].address = fixture->va[i + 2U];
        ops[i].bytes = 65536ULL;
    }
    for (u32 i = 0; i < sizeof(before); ++i)
        before[i] = ((u8 *)request)[i];
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_VM_BIND,
                          0x500000ULL, sizeof(*request)) != TU_UAPI_OK)
        return fail("readonly-valid", fixture->card, -1);
    for (u32 i = 0; i < sizeof(before); ++i)
        if (((u8 *)request)[i] != before[i])
            return fail("readonly-changed", fixture->card, i);
    root_before = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    gen_before = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    control_before = regs[TU_REG_VM_CONTROL / sizeof(u32)];
    for (u32 i = 0; i < sizeof(tail); ++i) {
        tail[i] = (u8)(0xa0U + i);
        ((u8 *)request_page)[PAGE_SIZE - sizeof(tail) + i] = tail[i];
    }
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_VM_BIND,
                          0x500000ULL + PAGE_SIZE - sizeof(tail),
                          sizeof(*request)) != TU_UAPI_FAULT ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != gen_before)
        return fail("cross-page-fault", fixture->card, -1);
    for (u32 i = 0; i < sizeof(tail); ++i)
        if (((u8 *)request_page)[PAGE_SIZE - sizeof(tail) + i] != tail[i])
            return fail("cross-page-prefix", fixture->card, i);
    request->operations = 0x502000ULL + PAGE_SIZE - sizeof(tail);
    request->count = 1U;
    for (u32 i = 0; i < sizeof(before); ++i)
        before[i] = ((u8 *)request)[i];
    for (u32 i = 0; i < sizeof(tail); ++i) {
        tail[i] = (u8)(0x60U + i);
        ((u8 *)operation_page)[PAGE_SIZE - sizeof(tail) + i] = tail[i];
    }
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_VM_BIND,
                          0x500000ULL, sizeof(*request)) != TU_UAPI_FAULT ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != gen_before ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != control_before)
        return fail("nested-cross-page", fixture->card, -1);
    for (u32 i = 0; i < sizeof(before); ++i)
        if (((u8 *)request)[i] != before[i])
            return fail("nested-request-changed", fixture->card, i);
    for (u32 i = 0; i < sizeof(tail); ++i)
        if (((u8 *)operation_page)[PAGE_SIZE - sizeof(tail) + i] != tail[i])
            return fail("nested-prefix-changed", fixture->card, i);
    return 0;
}

static int setup(TuU16Fixture *fixture, u32 card)
{
    int status;

    fixture->card = card;
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x1600U + card;
    status = tu_context_create(&fixture->owner, card,
                                &fixture->context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    if (dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("bounce", card, -1);
    for (u32 i = 0; i < TU_U16_OBJECTS; ++i) {
        status = tu_bo_create(&fixture->owner, fixture->context,
                              65536ULL, &fixture->bo[i]);
        if (status != TU_UAPI_OK)
            return fail("bo", card, status);
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  (u64)(i + 1U) << 16, 65536ULL,
                                  &fixture->va[i]);
        if (status != TU_UAPI_OK ||
            fixture->va[i] != ((u64)(i + 1U) << 16))
            return fail("va", card, status);
        if (i == 2U || i == 3U)
            continue;
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[i], fixture->bo[i], 0,
                               65536ULL, i == 0U ? TU_VM_ACCESS_X :
                               (i == 4U ? TU_VM_ACCESS_W :
                                TU_VM_ACCESS_R));
        if (status != TU_UAPI_OK)
            return fail("initial-map", card, status);
    }
    return 0;
}

static int dispatch(TuU16Fixture *fixture, u32 round)
{
    u32 code_bytes = (u32)(tu_gpu_tlb_probe_end -
                            tu_gpu_tlb_probe_start);
    u32 args[3] = {(u32)fixture->va[2], (u32)fixture->va[3],
                   (u32)fixture->va[4]};
    u32 a[TU_U16_WORDS], b[TU_U16_WORDS], c[TU_U16_WORDS];
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                                   .bar[0].addr;
    TuRing *ring = tu_bo_device_ring(fixture->card);
    u64 seqno, irq_before;
    int status;

    if (!ring || !code_bytes || code_bytes > TU_DMA_PAGE_BYTES ||
        (code_bytes & 3U))
        return fail("blob", fixture->card, -1);
    for (u32 i = 0; i < TU_U16_WORDS; ++i) {
        a[i] = fixture->card * 10000U + round * 257U + i * 3U;
        b[i] = 17U + i * 5U;
        c[i] = 0xdeadbeefU;
    }
    if (copy(fixture, 0U, (void *)tu_gpu_tlb_probe_start,
              code_bytes, false) != 0 ||
        copy(fixture, 1U, args, sizeof(args), false) != 0 ||
        copy(fixture, 2U, a, sizeof(a), false) != 0 ||
        copy(fixture, 3U, b, sizeof(b), false) != 0 ||
        copy(fixture, 4U, c, sizeof(c), false) != 0)
        return fail("upload", fixture->card, -1);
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
    if (status != TU_UAPI_OK || tu_ring_wait(ring, seqno) != 0)
        return fail("dispatch", fixture->card, status);
    if (copy(fixture, 4U, c, sizeof(c), true) != 0)
        return fail("readback", fixture->card, -1);
    for (u32 i = 0; i < TU_U16_WORDS; ++i)
        if (c[i] != a[i] + b[i])
            return fail("value", fixture->card, i);
    for (u32 spin = 0; spin < 1000000U &&
         tu_irq_count(fixture->card) == irq_before; ++spin)
        __asm__ volatile("nop");
    if (tu_irq_count(fixture->card) <= irq_before)
        return fail("irq", fixture->card, -1);
    return 0;
}

static int ordered_errors(TuU16Fixture *fixture)
{
    TuVmBindOp ops[2] = {{0}};
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card]
                                                   .bar[0].addr;
    u32 root = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    u32 generation = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    int status;

    ops[0].operation = TU_VM_BIND_MAP;
    ops[0].permissions = TU_VM_ACCESS_R;
    ops[0].address = fixture->va[2];
    ops[0].bytes = 65536ULL;
    ops[0].bo_handle = ~0ULL;
    ops[1].operation = TU_VM_BIND_UNMAP;
    ops[1].address = 0x90000ULL;
    ops[1].bytes = 65536ULL;
    status = tu_gpu_vm_bind(&fixture->owner, fixture->context, ops, 2U);
    if (status != TU_UAPI_STALE)
        return fail("first-object-error", fixture->card, status);
    ops[0] = (TuVmBindOp){TU_VM_BIND_UNMAP, 0, 0x90000ULL,
                           65536ULL, 0, 0, 0};
    ops[1] = (TuVmBindOp){TU_VM_BIND_MAP, TU_VM_ACCESS_R,
                           fixture->va[2], 65536ULL, ~0ULL, 0, 0};
    status = tu_gpu_vm_bind(&fixture->owner, fixture->context, ops, 2U);
    if (status != TU_UAPI_INVALID ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation)
        return fail("ordered-no-commit", fixture->card, status);
    return 0;
}

static u64 read64(volatile u32 *regs, u32 low, u32 high)
{
    u32 hi, lo, again;

    do {
        hi = regs[high / sizeof(u32)];
        lo = regs[low / sizeof(u32)];
        again = regs[high / sizeof(u32)];
    } while (hi != again);
    return ((u64)hi << 32) | lo;
}

static int permission_fault(void)
{
    TuU16Fixture fixture = {0};
    TuVmBindOp ops[2] = {{0}};
    volatile u32 *regs = (volatile u32 *)tu_devices[0].bar[0].addr;
    TuRing *ring = tu_bo_device_ring(0U);
    TuContext *old_context = NULL;
    u64 before, seqno;
    int generation_status, result = -1;

    if (!ring || setup(&fixture, 0U) != 0)
        goto done;
    for (u32 i = 0; i < 2U; ++i) {
        ops[i].operation = TU_VM_BIND_MAP;
        ops[i].permissions = TU_VM_ACCESS_R;
        ops[i].address = fixture.va[i + 2U];
        ops[i].bytes = 65536ULL;
        ops[i].bo_handle = fixture.bo[i + 2U];
    }
    if (tu_gpu_vm_bind(&fixture.owner, fixture.context, ops,
                        2U) != TU_UAPI_OK ||
        dispatch(&fixture, 7U) != 0)
        goto done;
    ops[0].operation = TU_VM_BIND_PROTECT;
    ops[0].permissions = TU_VM_ACCESS_W;
    ops[0].bo_handle = 0;
    ops[1].operation = TU_VM_BIND_PROTECT;
    ops[1].bo_handle = 0;
    if (tu_gpu_vm_bind(&fixture.owner, fixture.context, ops,
                        2U) != TU_UAPI_OK)
        goto done;
    before = read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
                     GPGPU_REG_COMPLETED_SEQ_HI);
    if (tu_gpu_vm_submit(&fixture.owner, fixture.context,
                          fixture.va[0], fixture.va[1],
                          1U, 32U, 0U, &seqno) != TU_UAPI_OK ||
        tu_ring_wait(ring, seqno) == 0 ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
            (GPGPU_ERR_KERNEL_FAULT | GPGPU_ERR_PAGE_FAULT) ||
        read64(regs, GPGPU_REG_FAULT_SEQ_LO,
               GPGPU_REG_FAULT_SEQ_HI) != seqno ||
        read64(regs, GPGPU_REG_COMPLETED_SEQ_LO,
               GPGPU_REG_COMPLETED_SEQ_HI) != before ||
        regs[TU_REG_VM_FAULT_VA / sizeof(u32)] != fixture.va[2] ||
        regs[TU_REG_VM_FAULT_ACCESS / sizeof(u32)] != TU_VM_ACCESS_R ||
        regs[TU_REG_VM_FAULT_REASON / sizeof(u32)] !=
            TU_VM_REASON_PERMISSION) {
        fail("protect-read-permission", 0U, -1);
        goto done;
    }
    if (tu_ring_init(ring, &tu_devices[0], TU_RING_OFFSET,
                      TU_RING_ENTRIES) != 0)
        goto done;
    generation_status = tu_context_acquire(&fixture.owner,
                                            fixture.context,
                                            &old_context);
    if (generation_status == TU_UAPI_OK)
        tu_context_put(old_context);
    if (generation_status != TU_UAPI_STALE) {
        fail("old-context-after-reset", 0U, generation_status);
        goto done;
    }
    result = 0;
done:
    if (cleanup(&fixture) != 0)
        panic("tutorial U16 fault cleanup not quiet");
    return result;
}

static int eight_operations(void)
{
    TuTask owner = {0};
    TuVmBindOp ops[TU_VM_BIND_MAX_OPS] = {{0}};
    u64 context = 0, bo = 0, va[TU_VM_BIND_MAX_OPS] = {0};
    volatile u32 *regs = (volatile u32 *)tu_devices[0].bar[0].addr;
    u32 root, generation;
    int result = -1;

    owner.slot = 0U;
    owner.generation = 0x1688U;
    if (tu_context_create(&owner, 0U, &context) != TU_UAPI_OK ||
        tu_bo_create(&owner, context, 65536ULL, &bo) != TU_UAPI_OK)
        goto done;
    for (u32 i = 0; i < TU_VM_BIND_MAX_OPS; ++i) {
        u64 address = 0x100000ULL + (u64)i * 65536ULL;

        if (tu_gpuva_reserve(&owner, context, address, 65536ULL,
                             &va[i]) != TU_UAPI_OK || va[i] != address)
            goto done;
        ops[i].operation = TU_VM_BIND_MAP;
        ops[i].permissions = TU_VM_ACCESS_R;
        ops[i].address = address;
        ops[i].bytes = 65536ULL;
        ops[i].bo_handle = bo;
    }
    if (tu_gpu_vm_bind(&owner, context, ops,
                        TU_VM_BIND_MAX_OPS) != TU_UAPI_OK)
        goto done;
    root = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    generation = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    ops[0].operation = TU_VM_BIND_PROTECT;
    ops[0].bo_handle = 0;
    ops[1] = ops[0];
    if (tu_gpu_vm_bind(&owner, context, ops, 2U) != TU_UAPI_INVALID ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation)
        goto done;
    for (u32 i = 0; i < TU_VM_BIND_MAX_OPS; ++i) {
        ops[i].operation = TU_VM_BIND_UNMAP;
        ops[i].permissions = 0;
        ops[i].bo_handle = 0;
        ops[i].address = va[i];
    }
    if (tu_gpu_vm_bind(&owner, context, ops,
                        TU_VM_BIND_MAX_OPS) != TU_UAPI_OK)
        goto done;
    for (u32 i = 0; i < TU_VM_BIND_MAX_OPS; ++i)
        if (tu_gpuva_release(&owner, context, va[i],
                              65536ULL) != TU_UAPI_OK)
            goto done;
    if (tu_bo_destroy(&owner, context, bo) != TU_UAPI_OK ||
        tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    context = 0;
    result = 0;
done:
    if (tu_gpu_vm_drop_owner(&owner) != TU_UAPI_OK ||
        tu_gpuva_drop_owner(&owner) != TU_UAPI_OK ||
        tu_bo_drop_owner(&owner) != TU_UAPI_OK)
        panic("tutorial U16 eight-op cleanup not quiet");
    if (context && tu_context_destroy(&owner, context) != TU_UAPI_OK)
        panic("tutorial U16 eight-op context still referenced");
    return result == 0 ? 0 : fail("eight-operations", 0U, -1);
}

int tu_test_unit16(void)
{
    if (eight_operations() != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuU16Fixture fixture = {0};
        TuVmBindOp ops[2] = {{0}};
        volatile u32 *regs;
        u32 root_before, gen_before;
        int status;

        if (setup(&fixture, card) != 0)
            goto failed;
        regs = (volatile u32 *)tu_devices[card].bar[0].addr;
        for (u32 i = 0; i < 2U; ++i) {
            ops[i].operation = TU_VM_BIND_MAP;
            ops[i].permissions = TU_VM_ACCESS_R;
            ops[i].address = fixture.va[i + 2U];
            ops[i].bytes = 65536ULL;
            ops[i].bo_handle = fixture.bo[i + 2U];
        }
        status = tu_gpu_vm_bind(&fixture.owner, fixture.context, ops, 2U);
        if (status != TU_UAPI_OK) {
            fail("bind-map", card, status);
            goto failed;
        }
        if (dispatch(&fixture, 1U) != 0)
            goto failed;
        root_before = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
        gen_before = regs[TU_REG_VM_GENERATION / sizeof(u32)];
        ops[0].operation = TU_VM_BIND_PROTECT;
        ops[0].permissions = TU_VM_ACCESS_W;
        ops[0].bo_handle = 0;
        ops[1].operation = TU_VM_BIND_UNMAP;
        ops[1].permissions = 0;
        ops[1].bo_handle = 0;
        ops[1].reserved = 1;
        status = tu_gpu_vm_bind(&fixture.owner, fixture.context, ops, 2U);
        if (status != TU_UAPI_INVALID ||
            regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
            regs[TU_REG_VM_GENERATION / sizeof(u32)] != gen_before) {
            fail("invalid-last-keeps-root", card, status);
            goto failed;
        }
        if (dispatch(&fixture, 2U) != 0)
            goto failed;
        ops[0].permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
        ops[1].operation = TU_VM_BIND_PROTECT;
        ops[1].permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_X;
        ops[1].reserved = 0;
        status = tu_gpu_vm_bind(&fixture.owner, fixture.context, ops, 2U);
        if (status != TU_UAPI_OK ||
            regs[TU_REG_VM_ROOT_LO / sizeof(u32)] == root_before ||
            regs[TU_REG_VM_GENERATION / sizeof(u32)] == gen_before) {
            fail("bind-protect", card, status);
            goto failed;
        }
        if (dispatch(&fixture, 3U) != 0)
            goto failed;
        if (card == 0U) {
            u64 extra;
            u32 created = 0;

            if (ordered_errors(&fixture) != 0)
                goto failed;
            if (readonly_bind(&fixture) != 0)
                goto failed;
            for (; created < TU_BO_CAPACITY; ++created) {
                status = tu_bo_create(&fixture.owner, fixture.context,
                                      65536ULL, &extra);
                if (status == TU_UAPI_NO_MEMORY)
                    break;
                if (status != TU_UAPI_OK) {
                    fail("fill-bo-capacity", card, status);
                    goto failed;
                }
            }
            if (created == TU_BO_CAPACITY) {
                fail("no-capacity-limit", card, created);
                goto failed;
            }
            root_before = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
            gen_before = regs[TU_REG_VM_GENERATION / sizeof(u32)];
            status = tu_gpu_vm_bind(&fixture.owner, fixture.context,
                                    ops, 2U);
            if (status != TU_UAPI_NO_MEMORY ||
                regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
                regs[TU_REG_VM_GENERATION / sizeof(u32)] != gen_before) {
                fail("shadow-nomem-preserves-old", card, status);
                goto failed;
            }
            if (dispatch(&fixture, 4U) != 0)
                goto failed;
        }
        if (cleanup(&fixture) != 0)
            return -1;
        continue;
failed:
        if (cleanup(&fixture) != 0)
            panic("tutorial U16 cleanup not quiet");
        return -1;
    }
    if (permission_fault() != 0)
        return -1;
    if (tu_run_user_unit(16U) != 0)
        return fail("user-bind", 0U, -1);
    tu_puts("TU U16 CHECK batch maps, roots, values, IRQ and UAPI\n");
    return 0;
}
