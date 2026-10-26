#include "bo.h"
#include "context.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "module.h"
#include "pin.h"
#include "pool.h"
#include "primary.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include "uapi.h"
#include <rvos/mmio.h>

#define U17_PAGE 65536ULL
#define U17_REQUEST_RO 0x900000ULL
#define U17_REQUEST_RW 0x901000ULL
#define U17_PROGRESS_LIMIT 20000000U

typedef struct TuU29Block {
    u64 handle;
    u64 bo;
    u64 offset;
    u64 va;
} TuU29Block;

typedef struct TuU29Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 request_ro_page;
    u64 request_rw_page;
    u64 context;
    u64 stream;
    u32 generation;
} TuU29Fixture;

static TuU29Fixture tu_u29_fixture;

typedef struct TuU29Peer {
    TuTask owner;
    u64 context;
    u64 bo;
    u32 generation;
} TuU29Peer;

static TuU29Peer tu_u29_peers[6];

extern const u8 tu_gpu_stream_add_start[], tu_gpu_stream_add_end[];

static int fail(const char *phase, int status)
{
    tu_puts("TU U17 FAIL phase=");
    tu_puts(phase);
    tu_puts(" status=");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static void header(TuUapiHeader *value, u32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

static u8 pattern(u32 block, u32 byte, u32 round)
{
    return (u8)(0x27U + block * 17U + round * 31U +
                byte * 7U + (byte >> 8));
}

static u32 generation(u32 card)
{
    volatile u32 *mmio = (volatile u32 *)tu_devices[card].bar[0].addr;

    return mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
}

static int setup(TuU29Fixture *fixture)
{
    u64 root = 0;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x2700U;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = 0x2701U;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE,
                              &root) != 0)
        return fail("root", -1);
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                              &fixture->request_ro_page) != 0 ||
        tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                              &fixture->request_rw_page) != 0 ||
        tu_task_map_page(&fixture->owner, U17_REQUEST_RO,
                         fixture->request_ro_page, PTE_U | PTE_R) != 0 ||
        tu_task_map_page(&fixture->owner, U17_REQUEST_RW,
                         fixture->request_rw_page,
                         PTE_U | PTE_R | PTE_W) != 0 ||
        tu_context_create(&fixture->owner, 0U,
                           &fixture->context) != TU_UAPI_OK ||
        dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("fixture", -1);
    fixture->generation = generation(0U);
    return 0;
}

static int transfer_owner(TuU29Fixture *fixture, TuTask *owner,
                          u64 context, u64 bo, u64 offset,
                          bool from_vram)
{
    TuBoTransfer transfer = {0};
    int status = tu_bo_transfer_begin(owner, context,
                                      bo, offset,
                                      fixture->bounce.phys_addr, 4096U,
                                      from_vram, &transfer);

    if (status != TU_UAPI_OK)
        return fail("transfer-submit", status);
    status = TU_UAPI_NOT_READY;
    for (u32 attempt = 0; attempt < U17_PROGRESS_LIMIT; ++attempt) {
        status = tu_ring_poll(transfer.ring, transfer.seqno);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK)
        return fail("transfer-fence", status);
    transfer.quiet = true;
    tu_bo_transfer_end(&transfer);
    return 0;
}

static int transfer(TuU29Fixture *fixture, const TuU29Block *block,
                    bool from_vram)
{
    return transfer_owner(fixture, &fixture->owner, fixture->context,
                           block->bo, block->offset, from_vram);
}

static int fill_block(TuU29Fixture *fixture, const TuU29Block *block,
                      u32 index, u32 round)
{
    for (u32 byte = 0; byte < 4096U; ++byte)
        ((u8 *)fixture->bounce.cpu_addr)[byte] = pattern(index, byte, round);
    return transfer(fixture, block, false);
}

static int check_block(TuU29Fixture *fixture, const TuU29Block *block,
                       u32 index, u32 round)
{
    memset(fixture->bounce.cpu_addr, 0, 4096U);
    if (transfer(fixture, block, true))
        return -1;
    for (u32 byte = 0; byte < 4096U; ++byte)
        if (((u8 *)fixture->bounce.cpu_addr)[byte] !=
            pattern(index, byte, round))
            return fail("block-data", (int)(index * 4096U + byte));
    return 0;
}

static int check_copy_destination(TuU29Fixture *fixture,
                                  const TuU29Block *block)
{
    memset(fixture->bounce.cpu_addr, 0, 4096U);
    if (transfer(fixture, block, true))
        return -1;
    for (u32 byte = 0; byte < 4096U; ++byte) {
        u8 expected = byte < 128U ? pattern(0U, byte, 0U) :
                       pattern(1U, byte, 0U);

        if (((u8 *)fixture->bounce.cpu_addr)[byte] != expected)
            return fail("copy-bytes", (int)byte);
    }
    return 0;
}

static int alloc_block(TuU29Fixture *fixture, u64 pool,
                       TuU29Block *block)
{
    int status = tu_pool_alloc(&fixture->owner, pool, U17_PAGE,
                               &block->handle, &block->bo,
                               &block->offset, &block->va);

    return status == TU_UAPI_OK ? 0 : fail("block-alloc", status);
}

static int capacity_blocks(TuU29Fixture *fixture)
{
    TuU29Block blocks[TU_POOL_BLOCK_CAPACITY] = {{0}};
    TuU29Block old, replacement = {0};
    u64 pool = 0, baseline;

    /* Establish the Context VM/PT before taking the backing baseline. */
    if (tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE, &pool) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_OK)
        return fail("warm-vm", -1);
    baseline = tu_bo_free_bytes(0U);
    if (tu_pool_create(&fixture->owner, fixture->context,
                       TU_POOL_BLOCK_CAPACITY * U17_PAGE,
                       &pool) != TU_UAPI_OK)
        return fail("pool-1m", -1);
    for (u32 i = 0; i < TU_POOL_BLOCK_CAPACITY; ++i)
        if (alloc_block(fixture, pool, &blocks[i]) ||
            fill_block(fixture, &blocks[i], i, 0U))
            return -1;
    {
        TuU29Block unused = {0};

        if (tu_pool_alloc(&fixture->owner, pool, U17_PAGE,
                           &unused.handle, &unused.bo, &unused.offset,
                           &unused.va) != TU_UAPI_NO_MEMORY ||
            tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_BUSY)
            return fail("block-17", -1);
    }
    old = blocks[7];
    if (tu_pool_free(&fixture->owner, pool, old.handle) != TU_UAPI_OK ||
        alloc_block(fixture, pool, &replacement) ||
        replacement.bo != old.bo || replacement.offset != old.offset ||
        replacement.va != old.va || replacement.handle == old.handle ||
        tu_pool_free(&fixture->owner, pool, old.handle) != TU_UAPI_STALE ||
        check_block(fixture, &replacement, 7U, 0U) ||
        fill_block(fixture, &replacement, 7U, 1U))
        return fail("block-reuse", -1);
    blocks[7] = replacement;
    for (u32 i = 0; i < TU_POOL_BLOCK_CAPACITY; ++i)
        if (check_block(fixture, &blocks[i], i, i == 7U ? 1U : 0U))
            return -1;
    for (u32 i = 0; i < TU_POOL_BLOCK_CAPACITY; ++i)
        if (tu_pool_free(&fixture->owner, pool,
                          blocks[i].handle) != TU_UAPI_OK)
            return fail("block-free", (int)i);
    if (tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_STALE ||
        tu_bo_free_bytes(0U) != baseline ||
        generation(0U) != fixture->generation)
        return fail("pool-backend", -1);
    return 0;
}

static int capacity_pools(TuU29Fixture *fixture)
{
    u64 pools[TU_POOL_CAPACITY] = {0};
    u64 replacement = 0;
    u64 baseline = tu_bo_free_bytes(0U);

    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i)
        if (tu_pool_create(&fixture->owner, fixture->context,
                           U17_PAGE, &pools[i]) != TU_UAPI_OK)
            return fail("pool-eight", (int)i);
    if (tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE, &replacement) != TU_UAPI_NO_MEMORY ||
        tu_pool_destroy(&fixture->owner, pools[3]) != TU_UAPI_OK ||
        tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE, &replacement) != TU_UAPI_OK ||
        replacement == pools[3])
        return fail("pool-nine", -1);
    pools[3] = replacement;
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i)
        if (tu_pool_destroy(&fixture->owner, pools[i]) != TU_UAPI_OK)
            return fail("pool-destroy", (int)i);
    if (tu_bo_free_bytes(0U) != baseline ||
        generation(0U) != fixture->generation)
        return fail("pool-capacity-baseline", -1);
    return 0;
}

static int stream_tail(TuU29Fixture *fixture, u64 stream, u64 *tail);

static int syntax_and_roles(TuU29Fixture *fixture)
{
    TuU29Block live = {0};
    TuVmBindOp bind = {0};
    TuFence *ticket = NULL;
    u64 pool = 0, private_va = 0;
    u64 extra_va = 0, stream = 0, ticket_handle = 0;
    u64 accepted_before = 0, accepted_after = 0;
    volatile u32 *mmio = (volatile u32 *)tu_devices[0].bar[0].addr;
    u32 tail_before;
    u32 before = generation(0U);

    if (tu_pool_create(&fixture->owner, fixture->context,
                       0U, &pool) != TU_UAPI_INVALID ||
        tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE + 1U, &pool) != TU_UAPI_INVALID ||
        tu_pool_create(&fixture->owner, fixture->context,
                       (TU_POOL_BLOCK_CAPACITY + 1U) * U17_PAGE,
                       &pool) != TU_UAPI_INVALID ||
        tu_pool_create(&fixture->foreign, fixture->context,
                       U17_PAGE, &pool) != TU_UAPI_STALE ||
        tu_pool_create(&fixture->owner, fixture->context,
                       2U * U17_PAGE, &pool) != TU_UAPI_OK)
        return fail("syntax-create", -1);
    if (tu_pool_alloc(&fixture->owner, pool, 0U,
                       &live.handle, &live.bo,
                       &live.offset, &live.va) != TU_UAPI_INVALID ||
        tu_pool_alloc(&fixture->owner, pool, U17_PAGE - 1U,
                       &live.handle, &live.bo,
                       &live.offset, &live.va) != TU_UAPI_INVALID ||
        tu_pool_alloc(&fixture->owner, pool, 2U * U17_PAGE,
                       &live.handle, &live.bo,
                       &live.offset, &live.va) != TU_UAPI_INVALID ||
        tu_pool_alloc(&fixture->foreign, pool, U17_PAGE,
                       &live.handle, &live.bo,
                       &live.offset, &live.va) != TU_UAPI_STALE ||
        alloc_block(fixture, pool, &live) ||
        fill_block(fixture, &live, 2U, 0U) ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &stream) != TU_UAPI_OK ||
        stream_tail(fixture, stream, &accepted_before))
        return fail("syntax-alloc", -1);
    private_va = live.va - live.offset;
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_bo_destroy(&fixture->owner, fixture->context,
                       live.bo) != TU_UAPI_BUSY ||
        tu_bo_module_mark(&fixture->owner, fixture->context,
                           live.bo, TU_BO_ROLE_MODULE_CODE) != TU_UAPI_BUSY ||
        tu_gpuva_release(&fixture->owner, fixture->context,
                          private_va, 2U * U17_PAGE) != TU_UAPI_BUSY ||
        tu_gpuva_module_mark(&fixture->owner, fixture->context,
                              private_va, 2U * U17_PAGE) != TU_UAPI_BUSY ||
        tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                         private_va, 2U * U17_PAGE) != TU_UAPI_BUSY ||
        tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_BUSY ||
        tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_BUSY ||
        tu_pool_destroy(&fixture->foreign, pool) != TU_UAPI_STALE ||
        tu_pool_free(&fixture->foreign, pool,
                      live.handle) != TU_UAPI_STALE)
        return fail("private-owner", -1);
    bind.address = private_va;
    bind.bytes = 2U * U17_PAGE;
    bind.operation = TU_VM_BIND_UNMAP;
    if (tu_gpu_vm_bind(&fixture->owner, fixture->context,
                       &bind, 1U) != TU_UAPI_BUSY ||
        tu_gpu_vm_async_prepare(&fixture->owner, fixture->context,
                                 &bind, 1U, 0U, &ticket,
                                 &ticket_handle) != TU_UAPI_BUSY)
        return fail("private-bind-unmap", -1);
    bind.operation = TU_VM_BIND_PROTECT;
    bind.permissions = TU_VM_ACCESS_R;
    if (tu_gpu_vm_bind(&fixture->owner, fixture->context,
                       &bind, 1U) != TU_UAPI_BUSY ||
        tu_gpu_vm_async_prepare(&fixture->owner, fixture->context,
                                 &bind, 1U, 0U, &ticket,
                                 &ticket_handle) != TU_UAPI_BUSY ||
        ticket || ticket_handle ||
        stream_tail(fixture, stream, &accepted_after) ||
        accepted_after != accepted_before ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        check_block(fixture, &live, 2U, 0U))
        return fail("private-bind-protect", -1);
    tail_before = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_gpuva_reserve(&fixture->owner, fixture->context,
                         0x8000000ULL, U17_PAGE,
                         &extra_va) != TU_UAPI_OK ||
        extra_va != 0x8000000ULL ||
        tu_gpu_vm_map(&fixture->owner, fixture->context,
                       extra_va, live.bo, 0U, U17_PAGE,
                       TU_VM_ACCESS_R | TU_VM_ACCESS_W) != TU_UAPI_BUSY)
        return fail("private-map", -1);
    bind = (TuVmBindOp){0};
    bind.operation = TU_VM_BIND_MAP;
    bind.address = extra_va;
    bind.bytes = U17_PAGE;
    bind.bo_handle = live.bo;
    bind.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    if (tu_gpu_vm_bind(&fixture->owner, fixture->context,
                       &bind, 1U) != TU_UAPI_BUSY ||
        tu_gpu_vm_async_prepare(&fixture->owner, fixture->context,
                                 &bind, 1U, 0U, &ticket,
                                 &ticket_handle) != TU_UAPI_BUSY ||
        stream_tail(fixture, stream, &accepted_after) ||
        accepted_after != accepted_before ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail_before ||
        tu_gpuva_release(&fixture->owner, fixture->context,
                          extra_va, U17_PAGE) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_pool_free(&fixture->owner, pool,
                      live.handle) != TU_UAPI_OK ||
        tu_pool_free(&fixture->owner, pool,
                      live.handle) != TU_UAPI_STALE ||
        tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_OK ||
        generation(0U) != before)
        return fail("private-release", -1);
    return 0;
}

static int cross_pool_handle(TuU29Fixture *fixture)
{
    TuU29Block left = {0}, right = {0}, replacement = {0};
    volatile u32 *mmio = (volatile u32 *)tu_devices[0].bar[0].addr;
    u64 pools[2] = {0};
    u64 new_pool = 0;
    u32 tail;

    if (tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE, &pools[0]) != TU_UAPI_OK ||
        tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE, &pools[1]) != TU_UAPI_OK ||
        alloc_block(fixture, pools[0], &left) ||
        alloc_block(fixture, pools[1], &right) ||
        left.handle == right.handle ||
        fill_block(fixture, &left, 0U, 0U) ||
        fill_block(fixture, &right, 1U, 0U))
        return fail("cross-pool-setup", -1);
    tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_pool_free(&fixture->owner, pools[1],
                      left.handle) != TU_UAPI_STALE ||
        tu_pool_free(&fixture->owner, pools[0],
                      right.handle) != TU_UAPI_STALE ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
        check_block(fixture, &left, 0U, 0U) ||
        check_block(fixture, &right, 1U, 0U) ||
        tu_pool_free(&fixture->owner, pools[0],
                      left.handle) != TU_UAPI_OK ||
        tu_pool_free(&fixture->owner, pools[1],
                      right.handle) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, pools[0]) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, pools[1]) != TU_UAPI_OK)
        return fail("cross-pool-stale", -1);
    if (tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE, &new_pool) != TU_UAPI_OK ||
        (u32)new_pool != (u32)pools[0] ||
        alloc_block(fixture, new_pool, &replacement) ||
        replacement.handle == left.handle ||
        fill_block(fixture, &replacement, 2U, 0U))
        return fail("pool-slot-reuse", -1);
    tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_pool_free(&fixture->owner, new_pool,
                      left.handle) != TU_UAPI_STALE ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
        check_block(fixture, &replacement, 2U, 0U) ||
        tu_pool_free(&fixture->owner, new_pool,
                      replacement.handle) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, new_pool) != TU_UAPI_OK)
        return fail("old-block-new-pool", -1);
    return 0;
}

static int uapi_permissions(TuU29Fixture *fixture)
{
    TuPoolCreate create = {0};
    TuPoolAlloc alloc = {0};
    TuPoolFree free_request = {0};
    TuPoolDestroy destroy = {0};
    u64 baseline = tu_bo_free_bytes(0U);
    int status;

    header(&create.header, sizeof(create));
    create.context = fixture->context;
    create.capacity_bytes = 2U * U17_PAGE;
    *((TuPoolCreate *)fixture->request_ro_page) = create;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_CREATE,
                          U17_REQUEST_RO, sizeof(create)) !=
            TU_UAPI_FAULT ||
        tu_bo_free_bytes(0U) != baseline)
        return fail("create-ro", -1);
    create.flags = 1U;
    *((TuPoolCreate *)fixture->request_rw_page) = create;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_CREATE,
                          U17_REQUEST_RW, sizeof(create)) !=
        TU_UAPI_INVALID)
        return fail("create-flags", -1);
    create.flags = 0U;
    create.reserved = 1U;
    *((TuPoolCreate *)fixture->request_rw_page) = create;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_CREATE,
                          U17_REQUEST_RW, sizeof(create)) !=
        TU_UAPI_INVALID)
        return fail("create-reserved", -1);
    create.reserved = 0U;
    *((TuPoolCreate *)fixture->request_rw_page) = create;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_CREATE,
                          U17_REQUEST_RW, sizeof(create)) != TU_UAPI_OK)
        return fail("create-rw", -1);
    create = *((TuPoolCreate *)fixture->request_rw_page);
    if (!create.pool)
        return fail("create-output", -1);
    header(&alloc.header, sizeof(alloc));
    alloc.pool = create.pool;
    alloc.bytes = U17_PAGE;
    *((TuPoolAlloc *)fixture->request_ro_page) = alloc;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_ALLOC,
                          U17_REQUEST_RO, sizeof(alloc)) !=
        TU_UAPI_FAULT)
        return fail("alloc-ro", -1);
    alloc.flags = 1U;
    *((TuPoolAlloc *)fixture->request_rw_page) = alloc;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_ALLOC,
                          U17_REQUEST_RW, sizeof(alloc)) !=
        TU_UAPI_INVALID)
        return fail("alloc-flags", -1);
    alloc.flags = 0U;
    alloc.reserved = 1U;
    *((TuPoolAlloc *)fixture->request_rw_page) = alloc;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_ALLOC,
                          U17_REQUEST_RW, sizeof(alloc)) !=
        TU_UAPI_INVALID)
        return fail("alloc-reserved", -1);
    alloc.reserved = 0U;
    *((TuPoolAlloc *)fixture->request_rw_page) = alloc;
    status = tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_ALLOC,
                              U17_REQUEST_RW, sizeof(alloc));
    alloc = *((TuPoolAlloc *)fixture->request_rw_page);
    if (status != TU_UAPI_OK || !alloc.block || !alloc.bo ||
        !alloc.gpu_va || alloc.bo_offset ||
        (alloc.gpu_va & (U17_PAGE - 1U)))
        return fail("alloc-rw", status);
    header(&free_request.header, sizeof(free_request));
    free_request.pool = create.pool;
    free_request.block = alloc.block;
    *((TuPoolFree *)fixture->request_ro_page) = free_request;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_FREE,
                          U17_REQUEST_RO, sizeof(free_request)) !=
        TU_UAPI_OK)
        return fail("free-ro", -1);
    header(&destroy.header, sizeof(destroy));
    destroy.pool = create.pool;
    *((TuPoolDestroy *)fixture->request_ro_page) = destroy;
    if (tu_uapi_dispatch(&fixture->owner, TU_UAPI_POOL_DESTROY,
                          U17_REQUEST_RO, sizeof(destroy)) !=
            TU_UAPI_OK ||
        tu_bo_free_bytes(0U) != baseline ||
        generation(0U) != fixture->generation)
        return fail("destroy-ro", -1);
    return 0;
}

static int exhausted_bo_slots(TuU29Fixture *fixture)
{
    u64 objects[TU_BO_CAPACITY] = {0};
    u64 pool = ~0ULL, baseline = tu_bo_free_bytes(0U);
    u32 before = generation(0U);

    for (u32 i = 0; i < TU_BO_CAPACITY; ++i)
        if (tu_bo_create(&fixture->owner, fixture->context,
                          U17_PAGE, &objects[i]) != TU_UAPI_OK)
            return fail("bo64-fill", (int)i);
    if (tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE, &pool) != TU_UAPI_NO_MEMORY || pool)
        return fail("bo64-rollback", -1);
    if (tu_bo_destroy(&fixture->owner, fixture->context,
                       objects[17]) != TU_UAPI_OK)
        return fail("bo64-free17", -1);
    objects[17] = 0;
    if (tu_bo_destroy(&fixture->owner, fixture->context,
                       objects[18]) != TU_UAPI_OK)
        return fail("bo64-free18", -1);
    objects[18] = 0;
    if (tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE, &pool) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_OK)
        return fail("bo64-retry", -1);
    for (u32 i = 0; i < TU_BO_CAPACITY; ++i)
        if (objects[i] &&
            tu_bo_destroy(&fixture->owner, fixture->context,
                           objects[i]) != TU_UAPI_OK)
            return fail("bo64-drop", (int)i);
    if (tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("bo64-context-drop", -1);
    fixture->context = 0;
    if (tu_context_create(&fixture->owner, 0U,
                           &fixture->context) != TU_UAPI_OK)
        return fail("bo64-context-new", -1);
    if (tu_bo_free_bytes(0U) != baseline || generation(0U) != before)
        return fail("bo64-baseline", -1);
    return 0;
}

static int exhausted_va_slots(TuU29Fixture *fixture)
{
    u64 addresses[TU_GPUVA_CAPACITY] = {0};
    u64 pool = 0, baseline = tu_bo_free_bytes(0U);
    u32 before = generation(0U);

    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        u64 requested = 0x1000000ULL + (u64)i * U17_PAGE;

        if (tu_gpuva_reserve(&fixture->owner, fixture->context,
                             requested, U17_PAGE,
                             &addresses[i]) != TU_UAPI_OK ||
            addresses[i] != requested)
            return fail("va64-fill", (int)i);
    }
    if (tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE, &pool) != TU_UAPI_NO_MEMORY ||
        tu_bo_free_bytes(0U) != baseline ||
        tu_gpuva_release(&fixture->owner, fixture->context,
                          addresses[17], U17_PAGE) != TU_UAPI_OK ||
        tu_pool_create(&fixture->owner, fixture->context,
                       U17_PAGE, &pool) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_OK)
        return fail("va64-rollback", -1);
    addresses[17] = 0;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (addresses[i] &&
            tu_gpuva_release(&fixture->owner, fixture->context,
                              addresses[i], U17_PAGE) != TU_UAPI_OK)
            return fail("va64-drop", (int)i);
    if (tu_bo_free_bytes(0U) != baseline || generation(0U) != before)
        return fail("va64-baseline", -1);
    return 0;
}

static int stream_tail(TuU29Fixture *fixture, u64 stream, u64 *tail)
{
    TuContext *context = NULL;
    TuStreamPrefix prefix = {0};

    if (tu_context_acquire(&fixture->owner, fixture->context,
                            &context) != TU_UAPI_OK)
        return fail("stream-prefix", -1);
    if (tu_stream_prefix_capture(&fixture->owner, stream, context,
                                  &prefix) != TU_UAPI_OK) {
        tu_context_put(context);
        return fail("stream-prefix", -1);
    }
    *tail = prefix.tail;
    tu_stream_prefix_put(&prefix);
    tu_context_put(context);
    return 0;
}

static int pool_copy_lifetime(TuU29Fixture *fixture)
{
    TuU29Block blocks[2] = {{0}};
    TuCopyD2DAsync copy = {0};
    TuCopy2DAsync rectangle = {0};
    volatile u32 *mmio = (volatile u32 *)tu_devices[0].bar[0].addr;
    u64 pool = 0, stream = 0, pin_handle = 0;
    u64 before_tail = 0, after_tail = 0;
    u32 ring_tail;
    int status;

    if (tu_pool_create(&fixture->owner, fixture->context,
                       2U * U17_PAGE, &pool) != TU_UAPI_OK ||
        alloc_block(fixture, pool, &blocks[0]) ||
        alloc_block(fixture, pool, &blocks[1]) ||
        fill_block(fixture, &blocks[0], 0U, 0U) ||
        fill_block(fixture, &blocks[1], 1U, 0U) ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &stream) != TU_UAPI_OK ||
        tu_pin_register(&fixture->owner, U17_REQUEST_RW, 4096U,
                         TU_HOST_ACCESS_READ, &pin_handle) != TU_UAPI_OK)
        return fail("copy-setup", -1);
    header(&copy.header, sizeof(copy));
    copy.context = fixture->context;
    copy.stream = stream;
    copy.src_va = blocks[0].va + U17_PAGE - 16U;
    copy.dst_va = blocks[1].va;
    copy.bytes = 64U;
    if (stream_tail(fixture, stream, &before_tail))
        return -1;
    ring_tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_stream_copy_d2d_async(&fixture->owner,
                                  &copy) != TU_UAPI_INVALID ||
        stream_tail(fixture, stream, &after_tail) ||
        after_tail != before_tail ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != ring_tail)
        return fail("d2d-cross-block", -1);
    header(&rectangle.header, sizeof(rectangle));
    rectangle.context = fixture->context;
    rectangle.stream = stream;
    rectangle.pin = pin_handle;
    rectangle.bo = blocks[0].bo;
    rectangle.bo_offset = blocks[0].offset + U17_PAGE - 16U;
    rectangle.width_bytes = 16U;
    rectangle.height = 2U;
    rectangle.host_pitch = 16U;
    rectangle.bo_pitch = 16U;
    rectangle.direction = TU_BO_COPY_H2D;
    if (tu_stream_copy_2d_async(&fixture->owner,
                                 &rectangle) != TU_UAPI_INVALID ||
        stream_tail(fixture, stream, &after_tail) ||
        after_tail != before_tail ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != ring_tail)
        return fail("pitch-cross-block", -1);
    copy.src_va = blocks[0].va;
    copy.bytes = 128U;
    if (tu_stream_copy_d2d_async(&fixture->owner,
                                  &copy) != TU_UAPI_OK ||
        stream_tail(fixture, stream, &after_tail) ||
        after_tail != before_tail + 1U ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != ring_tail ||
        tu_pool_free(&fixture->owner, pool,
                      blocks[0].handle) != TU_UAPI_BUSY ||
        tu_pool_free(&fixture->owner, pool,
                      blocks[1].handle) != TU_UAPI_BUSY ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_OK ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != ring_tail ||
        tu_stream_query(&fixture->owner,
                         stream) != TU_UAPI_CANCELLED ||
        check_block(fixture, &blocks[1], 1U, 0U))
        return fail("queued-copy", -1);
    if (tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &stream) != TU_UAPI_OK)
        return fail("queued-reuse", -1);
    copy.stream = stream;
    if (tu_stream_copy_d2d_async(&fixture->owner,
                                  &copy) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] == ring_tail ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_OK ||
        tu_pool_free(&fixture->owner, pool,
                      blocks[0].handle) != TU_UAPI_BUSY)
        return fail("started-copy", -1);
    status = TU_UAPI_NOT_READY;
    for (u32 attempt = 0; attempt < U17_PROGRESS_LIMIT; ++attempt) {
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("copy-progress", -1);
        status = tu_stream_query(&fixture->owner, stream);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK ||
        check_copy_destination(fixture, &blocks[1]) ||
        tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_pin_unregister(&fixture->owner,
                           pin_handle) != TU_UAPI_OK ||
        tu_pool_free(&fixture->owner, pool,
                      blocks[0].handle) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &stream) != TU_UAPI_OK)
        return fail("copy-quiet", status);
    copy.stream = stream;
    if (stream_tail(fixture, stream, &before_tail))
        return -1;
    ring_tail = mmio[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_stream_copy_d2d_async(&fixture->owner,
                                  &copy) != TU_UAPI_INVALID ||
        stream_tail(fixture, stream, &after_tail) ||
        after_tail != before_tail ||
        mmio[GPGPU_REG_RING_TAIL / sizeof(u32)] != ring_tail ||
        tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_pool_free(&fixture->owner, pool,
                      blocks[1].handle) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_OK ||
        generation(0U) != fixture->generation)
        return fail("freed-span", -1);
    return 0;
}

static int opaque_kernel_hold(TuU29Fixture *fixture)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    TuU29Block blocks[4] = {{0}};
    u64 pool = 0, stream = 0, module = 0, function = 0;
    u64 before_tail = 0, after_tail = 0;
    u32 ring_tail;
    u32 args[3];

    if (tu_pool_create(&fixture->owner, fixture->context,
                       4U * U17_PAGE, &pool) != TU_UAPI_OK)
        return fail("opaque-pool", -1);
    for (u32 i = 0; i < 3U; ++i)
        if (alloc_block(fixture, pool, &blocks[i]))
            return -1;
    if (tu_module_load(&fixture->owner, fixture->context,
                       tu_gpu_stream_add_start,
                       (u32)(tu_gpu_stream_add_end -
                             tu_gpu_stream_add_start),
                       sizeof(args), 0U, &module) != TU_UAPI_OK ||
        tu_module_function_get(&fixture->owner, module,
                                main_name, &function) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &stream) != TU_UAPI_OK)
        return fail("opaque-setup", -1);
    args[0] = (u32)blocks[0].va;
    args[1] = (u32)blocks[1].va;
    args[2] = (u32)blocks[2].va;
    if (stream_tail(fixture, stream, &before_tail))
        return -1;
    ring_tail = ((volatile u32 *)tu_devices[0].bar[0].addr)
        [GPGPU_REG_RING_TAIL / sizeof(u32)];
    for (u32 i = 0; i < TU_STREAM_FIFO_CAPACITY; ++i)
        if (tu_stream_launch_async(&fixture->owner, fixture->context,
                                    stream, function, args,
                                    sizeof(args), 1U, 32U, 0U) !=
            TU_UAPI_OK)
            return fail("opaque-accept", (int)i);
    if (stream_tail(fixture, stream, &after_tail) ||
        after_tail != before_tail + TU_STREAM_FIFO_CAPACITY ||
        ((volatile u32 *)tu_devices[0].bar[0].addr)
            [GPGPU_REG_RING_TAIL / sizeof(u32)] != ring_tail ||
        tu_pool_alloc(&fixture->owner, pool, U17_PAGE,
                       &blocks[3].handle, &blocks[3].bo,
                       &blocks[3].offset, &blocks[3].va) != TU_UAPI_BUSY ||
        tu_pool_free(&fixture->owner, pool,
                      blocks[0].handle) != TU_UAPI_BUSY ||
        tu_stream_launch_async(&fixture->owner, fixture->context,
                                stream, function, args,
                                sizeof(args), 1U, 32U, 0U) !=
            TU_UAPI_BUSY ||
        tu_stream_cancel_queued(&fixture->owner,
                                 stream) != TU_UAPI_OK ||
        ((volatile u32 *)tu_devices[0].bar[0].addr)
            [GPGPU_REG_RING_TAIL / sizeof(u32)] != ring_tail ||
        tu_stream_query(&fixture->owner,
                         stream) != TU_UAPI_CANCELLED)
        return fail("opaque-hold", -1);
    if (tu_stream_destroy(&fixture->owner, stream) != TU_UAPI_OK ||
        tu_module_unload(&fixture->owner, module) != TU_UAPI_OK ||
        alloc_block(fixture, pool, &blocks[3]))
        return fail("opaque-rollback", -1);
    for (u32 i = 0; i < 4U; ++i)
        if (tu_pool_free(&fixture->owner, pool,
                          blocks[i].handle) != TU_UAPI_OK)
            return fail("opaque-free", (int)i);
    if (tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_OK ||
        generation(0U) != fixture->generation)
        return fail("opaque-cleanup", -1);
    return 0;
}

static int setup_peers(TuU29Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU29Peer *peer = &tu_u29_peers[card];

        memset(peer, 0, sizeof(*peer));
        peer->owner.slot = 1U;
        peer->owner.generation = 0x2740U + card;
        if (tu_context_create(&peer->owner, card,
                               &peer->context) != TU_UAPI_OK ||
            tu_bo_create(&peer->owner, peer->context,
                          U17_PAGE, &peer->bo) != TU_UAPI_OK)
            return fail("peer-create", (int)card);
        for (u32 byte = 0; byte < 4096U; ++byte)
            ((u8 *)fixture->bounce.cpu_addr)[byte] =
                (u8)(0xa0U + card * 11U + byte);
        if (transfer_owner(fixture, &peer->owner, peer->context,
                            peer->bo, 0U, false))
            return -1;
        peer->generation = generation(card);
    }
    return 0;
}

static int check_peers(TuU29Fixture *fixture)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU29Peer *peer = &tu_u29_peers[card];

        if (generation(card) != peer->generation ||
            transfer_owner(fixture, &peer->owner, peer->context,
                            peer->bo, 0U, true))
            return fail("peer-generation", (int)card);
        for (u32 byte = 0; byte < 4096U; ++byte)
            if (((u8 *)fixture->bounce.cpu_addr)[byte] !=
                (u8)(0xa0U + card * 11U + byte))
                return fail("peer-data", (int)card);
    }
    return 0;
}

static int release_peers(void)
{
    for (u32 card = 1U; card < tu_device_count; ++card) {
        TuU29Peer *peer = &tu_u29_peers[card];

        if (tu_bo_destroy(&peer->owner, peer->context,
                           peer->bo) != TU_UAPI_OK ||
            tu_context_destroy(&peer->owner,
                                peer->context) != TU_UAPI_OK)
            return fail("peer-drop", (int)card);
    }
    return 0;
}

static int primary_and_reset(TuU29Fixture *fixture)
{
    TuTask primary_owner = {.slot = 1U, .generation = 0x2770U};
    TuTask reset_owner = {.slot = 1U, .generation = 0x2771U};
    TuPrimaryUndo undo = {0};
    TuU29Block block = {0};
    TuBoTransfer held = {0};
    TuRing *ring = tu_bo_device_ring(0U);
    u64 primary = 0, pool = 0, reset_context = 0;
    u64 state_handle = 0, state_epoch = 0;
    u32 state_active = 0, state_count = 0;
    u32 before = generation(0U);

    if (setup_peers(fixture) || !ring ||
        tu_primary_retain(&primary_owner, 0U,
                           &primary, &undo) != TU_UAPI_OK ||
        tu_pool_create(&primary_owner, primary,
                        U17_PAGE, &pool) != TU_UAPI_OK ||
        tu_pool_alloc(&primary_owner, pool, U17_PAGE,
                       &block.handle, &block.bo,
                       &block.offset, &block.va) != TU_UAPI_OK)
        return fail("primary-setup", -1);
    memset(fixture->bounce.cpu_addr, 0x27, 4096U);
    if (tu_bo_transfer_begin(&primary_owner, primary, block.bo,
                              block.offset, fixture->bounce.phys_addr,
                              4096U, false, &held) != TU_UAPI_OK ||
        tu_bo_transfer_wait(&held) != TU_UAPI_OK || !held.quiet ||
        tu_primary_reset(&primary_owner, 0U) != TU_UAPI_BUSY ||
        generation(0U) != before)
        return fail("primary-held", -1);
    tu_bo_transfer_end(&held);
    held = (TuBoTransfer){0};
    if (tu_primary_reset(&primary_owner, 0U) != TU_UAPI_OK ||
        tu_pool_free(&primary_owner, pool,
                      block.handle) != TU_UAPI_STALE ||
        tu_pool_destroy(&primary_owner, pool) != TU_UAPI_STALE ||
        tu_primary_release(&primary_owner, 0U) != TU_UAPI_OK ||
        generation(0U) != before || check_peers(fixture))
        return fail("primary-reset", -1);
    tu_task_release(&primary_owner);
    if (tu_primary_state(&reset_owner, 0U, &state_active, &state_count,
                         &state_handle, &state_epoch) != TU_UAPI_OK ||
        state_active || state_count || state_handle || state_epoch)
        return fail("primary-owner-drop", -1);
    if (tu_context_create(&reset_owner, 0U,
                           &reset_context) != TU_UAPI_OK ||
        tu_pool_create(&reset_owner, reset_context,
                        U17_PAGE, &pool) != TU_UAPI_OK ||
        tu_pool_alloc(&reset_owner, pool, U17_PAGE,
                       &block.handle, &block.bo,
                       &block.offset, &block.va) != TU_UAPI_OK)
        return fail("explicit-setup", -1);
    memset(fixture->bounce.cpu_addr, 0x72, 4096U);
    if (transfer_owner(fixture, &reset_owner, reset_context,
                        block.bo, block.offset, false) ||
        tu_ring_init(ring, ring->card,
                      ring->offset, ring->entries) != 0 ||
        generation(0U) != before + 1U ||
        tu_pool_free(&reset_owner, pool,
                      block.handle) != TU_UAPI_STALE ||
        tu_pool_destroy(&reset_owner, pool) != TU_UAPI_STALE ||
        tu_pool_drop_owner(&reset_owner) != TU_UAPI_OK ||
        tu_context_destroy(&reset_owner,
                            reset_context) != TU_UAPI_OK ||
        generation(0U) != before + 1U || check_peers(fixture) ||
        release_peers())
        return fail("explicit-reset", -1);
    fixture->generation = before + 1U;
    return 0;
}

int tu_test_unit17(void)
{
    TuU29Fixture *fixture = &tu_u29_fixture;
    u64 before_bytes[6] = {0};
    u32 before_generation[6] = {0};

    if (!tu_device_count || tu_device_count > 6U)
        return fail("device-count", (int)tu_device_count);
    for (u32 card = 0; card < tu_device_count; ++card) {
        before_bytes[card] = tu_bo_free_bytes(card);
        before_generation[card] = generation(card);
    }

    if (tu_run_user_unit(17U) != 0)
        return fail("user", -1);
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_free_bytes(card) != before_bytes[card] ||
            generation(card) != before_generation[card])
            return fail("task-exit-backend", (int)card);
    if (setup(fixture) || exhausted_bo_slots(fixture) ||
        capacity_blocks(fixture) ||
        uapi_permissions(fixture) || capacity_pools(fixture) ||
        syntax_and_roles(fixture) || cross_pool_handle(fixture) ||
        exhausted_va_slots(fixture) || pool_copy_lifetime(fixture) ||
        opaque_kernel_hold(fixture) || primary_and_reset(fixture))
        return -1;
    if (tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("context-destroy", -1);
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    tu_puts("TU U17 CHECK pools=8 blocks=16 BOslots=64 VAslots=64 peers=");
    tu_print_dec(tu_device_count - 1U);
    tu_puts(" cross-pool, whole-block, Copy/Kernel holds, Reset quiet\n");
    return 0;
}
