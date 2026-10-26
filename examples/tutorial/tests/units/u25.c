#include "gpu_vm.h"
#include "managed.h"
#include "pool.h"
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
    tu_puts("TU U25 FAIL phase=");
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
        panic("tutorial U25 DMA page not quiet");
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
        panic("tutorial U25 fault cleanup not quiet");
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
        panic("tutorial U25 eight-op cleanup not quiet");
    if (context && tu_context_destroy(&owner, context) != TU_UAPI_OK)
        panic("tutorial U25 eight-op context still referenced");
    return result == 0 ? 0 : fail("eight-operations", 0U, -1);
}

/* A private BO handle probe is not a public Managed handle contract: its
 * identity is checked against the real Managed backing before alias tests. */
static int managed_bind_coexist(u32 card)
{
    TuTask owner = {0};
    TuContext *selected = NULL;
    TuManagedInfo a_info = {0}, b_info = {0};
    TuBo *held = NULL;
    TuBoTransfer transfer = {0};
    DmaBuffer bounce = {0};
    TuVmBindOp ops[2] = {{0}};
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    u64 root = 0, context = 0, probe = 0;
    u64 a = 0, a_va = 0, b = 0, b_va = 0;
    u64 pool = 0, block = 0, pool_bo = 0, pool_offset = 0, pool_va = 0;
    u64 normal_bo = 0, normal_va = 0, cpu_physical = 0;
    u64 candidate, physical = 0, normal_physical = 0, free_before;
    u64 root_address, normal_leaf_offset;
    u32 root_before, root_hi_before, generation_before;
    bool contiguous = false, gpu_valid = false, managed_invalid = false;
    int status, result = -1;

    owner.slot = 0U;
    owner.generation = 0x25a0U + card;
    if (tu_task_allocate_page(&owner, TU_PAGE_TABLE, &root) != 0)
        goto done;
    owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_context_create(&owner, card, &context) != TU_UAPI_OK ||
        dma_alloc_pages(0, &bounce) != 0)
        goto done;
    if (tu_bo_create(&owner, context, TU_MANAGED_BLOCK_BYTES,
                      &probe) != TU_UAPI_OK ||
        (u32)(probe >> 32) == ~0U ||
        tu_bo_destroy(&owner, context, probe) != TU_UAPI_OK)
        goto done;
    candidate = (((probe >> 32) + 1U) << 32) | (u32)probe;
    if (tu_managed_alloc(&owner, context, 4096U, &a, &a_va) != TU_UAPI_OK ||
        tu_managed_query(&owner, a, &a_info) != TU_UAPI_OK)
        goto done;
    status = tu_bo_map_acquire(&owner, context, candidate, 0,
                                a_info.bytes, &held, &physical);
    if (status != TU_UAPI_OK || !held ||
        physical != a_info.vram_physical) {
        fail("managed-bo-identity", card, status);
        goto done;
    }
    tu_bo_map_release(held);
    held = NULL;
    if (tu_gpuva_reserve(&owner, context, 0x500000ULL,
                          TU_MANAGED_BLOCK_BYTES, &normal_va) != TU_UAPI_OK)
        goto done;
    ops[0] = (TuVmBindOp){TU_VM_BIND_MAP, TU_VM_ACCESS_R,
                           normal_va, TU_MANAGED_BLOCK_BYTES,
                           candidate, 0, 0};
    root_before = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    generation_before = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    if (tu_gpu_vm_bind(&owner, context, ops, 1U) != TU_UAPI_BUSY ||
        tu_gpu_vm_map(&owner, context, normal_va, candidate, 0,
                       TU_MANAGED_BLOCK_BYTES, TU_VM_ACCESS_R) !=
            TU_UAPI_BUSY ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation_before)
        goto done;
    if (tu_bo_create(&owner, context, TU_MANAGED_BLOCK_BYTES,
                      &normal_bo) != TU_UAPI_OK)
        goto done;
    ops[0].bo_handle = normal_bo;
    if (tu_gpu_vm_bind(&owner, context, ops, 1U) != TU_UAPI_OK ||
        tu_managed_alloc(&owner, context, 4096U, &b, &b_va) != TU_UAPI_OK ||
        tu_managed_query(&owner, b, &b_info) != TU_UAPI_OK ||
        PageTable_user_range(&owner.user_table, b_va,
                              TU_MANAGED_BLOCK_BYTES, PTE_R | PTE_W,
                              &cpu_physical, &contiguous) != 0 ||
        !contiguous || cpu_physical != b_info.ram_physical)
        goto done;
    ((volatile u32 *)cpu_physical)[0] = 0x25b00000U | card;
    ((volatile u32 *)(cpu_physical + TU_MANAGED_BLOCK_BYTES -
                       sizeof(u32)))[0] = 0x25bff000U | card;
    if (tu_managed_publish_gpu(&owner, b) != TU_UAPI_OK)
        goto done;
    if (tu_pool_create(&owner, context, TU_POOL_BLOCK_BYTES,
                       &pool) != TU_UAPI_OK ||
        tu_pool_alloc(&owner, pool, TU_POOL_BLOCK_BYTES, &block,
                      &pool_bo, &pool_offset, &pool_va) != TU_UAPI_OK)
        goto done;
    ((u32 *)bounce.cpu_addr)[0] = 0x25c00000U | card;
    status = tu_bo_transfer_begin(&owner, context, pool_bo, pool_offset,
                                   bounce.phys_addr, sizeof(u32), false,
                                   &transfer);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_bo_transfer_wait(&transfer);
    if (!transfer.quiet)
        panic("tutorial U25 pool sentinel DMA not quiet");
    tu_bo_transfer_end(&transfer);
    transfer = (TuBoTransfer){0};
    if (status != TU_UAPI_OK)
        goto done;
    ops[0] = (TuVmBindOp){TU_VM_BIND_PROTECT,
                           TU_VM_ACCESS_R | TU_VM_ACCESS_W,
                           normal_va, TU_MANAGED_BLOCK_BYTES, 0, 0, 0};
    if (tu_gpu_vm_bind(&owner, context, ops, 1U) != TU_UAPI_OK)
        goto done;
    ops[0] = (TuVmBindOp){TU_VM_BIND_UNMAP, 0, normal_va,
                           TU_MANAGED_BLOCK_BYTES, 0, 0, 0};
    if (tu_gpu_vm_bind(&owner, context, ops, 1U) != TU_UAPI_OK)
        goto done;
    ops[0] = (TuVmBindOp){TU_VM_BIND_MAP, TU_VM_ACCESS_R,
                           normal_va, TU_MANAGED_BLOCK_BYTES,
                           normal_bo, 0, 0};
    if (tu_gpu_vm_bind(&owner, context, ops, 1U) != TU_UAPI_OK)
        goto done;
    status = tu_bo_map_acquire(&owner, context, normal_bo, 0,
                                TU_MANAGED_BLOCK_BYTES, &held,
                                &normal_physical);
    if (status != TU_UAPI_OK || !held)
        goto done;
    tu_bo_map_release(held);
    held = NULL;
    if (tu_context_resolve(&owner, context, &selected) != TU_UAPI_OK)
        goto done;
    regs[TU_REG_VM_SELECT / sizeof(u32)] = tu_context_slot(selected);
    mmio_mb();
    if (regs[TU_REG_VM_SELECT / sizeof(u32)] !=
        tu_context_slot(selected))
        goto done;
    root_before = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    root_hi_before = regs[TU_REG_VM_ROOT_HI / sizeof(u32)];
    generation_before = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    free_before = tu_bo_free_bytes(card);
    ops[0] = (TuVmBindOp){TU_VM_BIND_PROTECT, TU_VM_ACCESS_W,
                           normal_va, TU_MANAGED_BLOCK_BYTES, 0, 0, 0};
    ops[1] = (TuVmBindOp){TU_VM_BIND_PROTECT, TU_VM_ACCESS_R,
                           a_va, TU_MANAGED_BLOCK_BYTES, 0, 0, 0};
    if (tu_gpu_vm_bind(&owner, context, ops, 2U) != TU_UAPI_BUSY)
        goto done;
    ops[1] = (TuVmBindOp){TU_VM_BIND_UNMAP, 0, b_va,
                           TU_MANAGED_BLOCK_BYTES, 0, 0, 0};
    if (tu_gpu_vm_bind(&owner, context, ops, 2U) != TU_UAPI_BUSY ||
        tu_gpu_vm_unmap(&owner, context, a_va,
                         TU_MANAGED_BLOCK_BYTES) != TU_UAPI_BUSY ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_before ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != root_hi_before ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation_before ||
        tu_bo_free_bytes(card) != free_before)
        goto done;
    root_address = read64(regs, TU_REG_VM_ROOT_LO, TU_REG_VM_ROOT_HI);
    normal_leaf_offset = root_address + TU_VM_TABLE_ALIGN *
        (1U + ((u32)normal_va >> 24)) +
        (((u32)normal_va >> TU_VM_PAGE_SHIFT) & 0xffU) * sizeof(u64);
    if (!root_address ||
        normal_leaf_offset > tu_devices[card].bar[2].size ||
        sizeof(u64) > tu_devices[card].bar[2].size - normal_leaf_offset ||
        *(volatile u64 *)(tu_devices[card].bar[2].addr +
                           normal_leaf_offset) !=
            (normal_physical | TU_VM_PTE_VALID | TU_VM_PTE_LEAF |
             TU_VM_PTE_R))
        goto done;
    if (tu_managed_query(&owner, a, &a_info) != TU_UAPI_OK ||
        a_info.residency != TU_MANAGED_CPU_RESIDENT ||
        PageTable_user_range(&owner.user_table, a_va, 1U,
                              PTE_R | PTE_W, &cpu_physical,
                              &contiguous) != 0 ||
        !contiguous || cpu_physical != a_info.ram_physical ||
        tu_gpu_vm_managed_state(&owner, context, a_va,
                                 TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                 &managed_invalid, &physical) != TU_UAPI_OK ||
        gpu_valid || !managed_invalid ||
        physical != a_info.vram_physical)
        goto done;
    if (tu_managed_query(&owner, b, &b_info) != TU_UAPI_OK ||
        b_info.residency != TU_MANAGED_GPU_RESIDENT ||
        PageTable_user_range(&owner.user_table, b_va, 1U, PTE_R,
                              &cpu_physical, &contiguous) == 0 ||
        tu_gpu_vm_managed_state(&owner, context, b_va,
                                 TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                 &managed_invalid, &physical) != TU_UAPI_OK ||
        !gpu_valid || managed_invalid ||
        physical != b_info.vram_physical)
        goto done;
    ((u32 *)bounce.cpu_addr)[0] = 0;
    status = tu_bo_transfer_begin(&owner, context, pool_bo, pool_offset,
                                   bounce.phys_addr, sizeof(u32), true,
                                   &transfer);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_bo_transfer_wait(&transfer);
    if (!transfer.quiet)
        panic("tutorial U25 pool sentinel read not quiet");
    tu_bo_transfer_end(&transfer);
    transfer = (TuBoTransfer){0};
    if (status != TU_UAPI_OK ||
        ((u32 *)bounce.cpu_addr)[0] != (0x25c00000U | card))
        goto done;
    if (tu_managed_cpu_fault(&owner, b_va, false) != TU_UAPI_OK ||
        PageTable_user_range(&owner.user_table, b_va,
                              TU_MANAGED_BLOCK_BYTES, PTE_R | PTE_W,
                              &cpu_physical, &contiguous) != 0 ||
        !contiguous || cpu_physical != b_info.ram_physical ||
        ((volatile u32 *)cpu_physical)[0] != (0x25b00000U | card) ||
        ((volatile u32 *)(cpu_physical + TU_MANAGED_BLOCK_BYTES -
                           sizeof(u32)))[0] != (0x25bff000U | card) ||
        tu_managed_free(&owner, b) != TU_UAPI_OK ||
        tu_managed_free(&owner, a) != TU_UAPI_OK ||
        tu_pool_free(&owner, pool, block) != TU_UAPI_OK ||
        tu_pool_destroy(&owner, pool) != TU_UAPI_OK ||
        tu_gpu_vm_unmap(&owner, context, normal_va,
                         TU_MANAGED_BLOCK_BYTES) != TU_UAPI_OK ||
        tu_gpuva_release(&owner, context, normal_va,
                          TU_MANAGED_BLOCK_BYTES) != TU_UAPI_OK ||
        tu_bo_destroy(&owner, context, normal_bo) != TU_UAPI_OK)
        goto done;
    result = 0;
done:
    if (held)
        tu_bo_map_release(held);
    if (transfer.submitted) {
        if (!transfer.quiet)
            panic("tutorial U25 transfer backing not quiet");
        tu_bo_transfer_end(&transfer);
    }
    if (tu_managed_drop_owner(&owner) != TU_UAPI_OK ||
        tu_pool_drop_owner(&owner) != TU_UAPI_OK ||
        tu_gpu_vm_drop_owner(&owner) != TU_UAPI_OK ||
        tu_gpuva_drop_owner(&owner) != TU_UAPI_OK ||
        tu_bo_drop_owner(&owner) != TU_UAPI_OK ||
        (context && tu_context_destroy(&owner, context) != TU_UAPI_OK))
        panic("tutorial U25 Managed/Bind cleanup not quiet");
    if (bounce.cpu_addr)
        dma_free_pages(&bounce);
    tu_task_release(&owner);
    return result == 0 ? 0 : fail("managed-bind-coexist", card, -1);
}

/* Corrupt only a synthetic ordinary mapping, never a real Managed object:
 * failed shadow publication must not replace the old root or run a job. */
static int bind_rejects_bad_leaf(u32 card)
{
    TuTask owner = {0};
    TuContext *selected = NULL;
    TuBo *held = NULL;
    TuVmBindOp op = {0};
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    volatile u64 *leaf = NULL;
    u64 context = 0, bo = 0, va = 0, physical = 0;
    u64 root, offset, original = 0, seqno = 0;
    u32 root_lo, root_hi, generation;
    bool corrupted = false;
    int status, result = -1;

    owner.slot = 0U;
    owner.generation = 0x25b0U + card;
    if (tu_context_create(&owner, card, &context) != TU_UAPI_OK ||
        tu_bo_create(&owner, context, TU_MANAGED_BLOCK_BYTES,
                      &bo) != TU_UAPI_OK ||
        tu_gpuva_reserve(&owner, context, 0x600000ULL,
                          TU_MANAGED_BLOCK_BYTES, &va) != TU_UAPI_OK ||
        tu_gpu_vm_map(&owner, context, va, bo, 0,
                       TU_MANAGED_BLOCK_BYTES, TU_VM_ACCESS_R) != TU_UAPI_OK ||
        tu_bo_map_acquire(&owner, context, bo, 0,
                           TU_MANAGED_BLOCK_BYTES, &held,
                           &physical) != TU_UAPI_OK)
        goto done;
    tu_bo_map_release(held);
    held = NULL;
    if (tu_context_resolve(&owner, context, &selected) != TU_UAPI_OK)
        goto done;
    regs[TU_REG_VM_SELECT / sizeof(u32)] = tu_context_slot(selected);
    mmio_mb();
    if (regs[TU_REG_VM_SELECT / sizeof(u32)] !=
        tu_context_slot(selected))
        goto done;
    root_lo = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    root_hi = regs[TU_REG_VM_ROOT_HI / sizeof(u32)];
    generation = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    root = read64(regs, TU_REG_VM_ROOT_LO, TU_REG_VM_ROOT_HI);
    offset = root + TU_VM_TABLE_ALIGN * (1U + ((u32)va >> 24)) +
             (((u32)va >> TU_VM_PAGE_SHIFT) & 0xffU) * sizeof(u64);
    if (!root || offset > tu_devices[card].bar[2].size ||
        sizeof(u64) > tu_devices[card].bar[2].size - offset)
        goto done;
    leaf = (volatile u64 *)(tu_devices[card].bar[2].addr + offset);
    original = *leaf;
    if (original != (physical | TU_VM_PTE_VALID | TU_VM_PTE_LEAF |
                     TU_VM_PTE_R))
        goto done;
    *leaf = (physical + (1ULL << TU_VM_PAGE_SHIFT)) | TU_VM_PTE_LEAF |
            TU_VM_PTE_MANAGED;
    mmio_mb();
    corrupted = true;
    if (*leaf != ((physical + (1ULL << TU_VM_PAGE_SHIFT)) | TU_VM_PTE_LEAF |
                  TU_VM_PTE_MANAGED))
        goto done;
    op = (TuVmBindOp){TU_VM_BIND_PROTECT, TU_VM_ACCESS_W,
                       va, TU_MANAGED_BLOCK_BYTES, 0, 0, 0};
    status = tu_gpu_vm_bind(&owner, context, &op, 1U);
    if (status != TU_UAPI_EXECUTION ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_lo ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != root_hi ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation ||
        tu_gpu_vm_submit(&owner, context, va, va,
                          1U, 32U, 0U, &seqno) != TU_UAPI_NOT_READY ||
        seqno != 0)
        goto done;
    result = 0;
done:
    if (corrupted) {
        *leaf = original;
        mmio_mb();
        if (*leaf != original)
            panic("tutorial U25 bad leaf restore failed");
    }
    if (held)
        tu_bo_map_release(held);
    if (tu_gpu_vm_drop_owner(&owner) != TU_UAPI_OK ||
        tu_gpuva_drop_owner(&owner) != TU_UAPI_OK ||
        tu_bo_drop_owner(&owner) != TU_UAPI_OK ||
        (context && tu_context_destroy(&owner, context) != TU_UAPI_OK))
        panic("tutorial U25 bad leaf cleanup not quiet");
    tu_task_release(&owner);
    return result == 0 ? 0 : fail("managed-bind-bad-leaf", card, -1);
}

int tu_test_unit25(void)
{
    if (eight_operations() != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card)
        if (managed_bind_coexist(card) != 0 ||
            bind_rejects_bad_leaf(card) != 0)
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
            panic("tutorial U25 cleanup not quiet");
        return -1;
    }
    if (permission_fault() != 0)
        return -1;
    if (tu_run_user_unit(25U) != 0)
        return fail("user-bind", 0U, -1);
    tu_puts("TU U25 CHECK batch maps, roots, values, IRQ and UAPI\n");
    return 0;
}
