#include "primary.h"
#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "managed.h"
#include "pool.h"
#include "stream.h"
#include "uapi.h"
#include "tu_contract.h"

#define U28_PAGE_BYTES 65536ULL

typedef struct TuU19Fixture {
    TuTask owner;
    DmaBuffer bounce;
    u64 primary;
    u64 regular;
    u64 primary_bo;
    u64 primary_va;
    u64 regular_bo;
    u32 card;
} TuU19Fixture;

static TuU19Fixture tu_u19_fixture;

typedef struct TuU28ScopeFixture {
    TuTask owner;
    TuManagedInfo managed_info;
    TuManagedInfo peer_info;
    u64 primary;
    u64 peer;
    u64 managed;
    u64 managed_va;
    u64 peer_managed;
    u64 peer_va;
    u64 peer_reservation;
    u64 regular_bo;
    u64 regular_va;
    u64 stream;
    u64 peer_stream;
    u64 pool;
    u64 block;
} TuU28ScopeFixture;

static TuU28ScopeFixture tu_u28_scope;

static void header(TuUapiHeader *value, u32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = 0;
    value->reserved[1] = 0;
}

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U28 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int transfer(TuU19Fixture *fixture, u64 context, u64 bo,
                    u32 value, bool verify)
{
    TuBoTransfer token = {0};
    u32 *word = (u32 *)fixture->bounce.cpu_addr;
    int status;

    *word = verify ? 0 : value;
    status = tu_bo_transfer_begin(&fixture->owner, context, bo, 0,
                                  fixture->bounce.phys_addr, sizeof(*word),
                                  verify, &token);
    if (status != TU_UAPI_OK)
        return fail("transfer-begin", fixture->card, status);
    status = tu_bo_transfer_wait(&token);
    if (!token.quiet)
        panic("tutorial U28 transfer failed to quiet");
    tu_bo_transfer_end(&token);
    if (status != TU_UAPI_OK)
        return fail("transfer-wait", fixture->card, status);
    if (verify && *word != value)
        return fail("transfer-value", fixture->card, -1);
    return 0;
}

static int one_card(u32 card)
{
    TuU19Fixture *fixture = &tu_u19_fixture;
    TuPrimaryUndo undo;
    TuBoTransfer token = {0};
    TuContext *context;
    volatile u32 *regs;
    u32 before, active, count;
    u64 handle, epoch, first_epoch;
    int status, result = -1;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x1900U + card;
    fixture->card = card;
    regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    if (!regs || dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("setup-bounce", card, -1);
    before = regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    status = tu_context_create(&fixture->owner, card, &fixture->regular);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_bo_create(&fixture->owner, fixture->regular,
                          U28_PAGE_BYTES, &fixture->regular_bo);
    if (status != TU_UAPI_OK)
        goto done;
    if (transfer(fixture, fixture->regular, fixture->regular_bo,
                 0x19000000U + card, false) != 0)
        goto done;
    status = tu_primary_retain(&fixture->owner, card, &fixture->primary,
                               &undo);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_context_resolve(&fixture->owner, fixture->primary,
                                &context);
    if (status != TU_UAPI_OK || !tu_context_is_primary(context))
        goto done;
    status = tu_bo_create(&fixture->owner, fixture->primary,
                          U28_PAGE_BYTES, &fixture->primary_bo);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_gpuva_reserve(&fixture->owner, fixture->primary,
                              0x90000ULL, U28_PAGE_BYTES,
                              &fixture->primary_va);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_gpu_vm_map(&fixture->owner, fixture->primary,
                           fixture->primary_va, fixture->primary_bo, 0,
                           U28_PAGE_BYTES, TU_VM_ACCESS_R);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_primary_state(&fixture->owner, card, &active, &count,
                              &handle, &first_epoch);
    if (status != TU_UAPI_OK || !active || count != 1U ||
        handle != fixture->primary)
        goto done;
    *(u32 *)fixture->bounce.cpu_addr = 0x19010000U + card;
    status = tu_bo_transfer_begin(&fixture->owner, fixture->primary,
                                  fixture->primary_bo, 0,
                                  fixture->bounce.phys_addr, sizeof(u32),
                                  false, &token);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_bo_transfer_wait(&token);
    if (status != TU_UAPI_OK || !token.quiet)
        goto done;
    /* A completed DMA is still owned until transfer_end releases its ref. */
    if (tu_primary_reset(&fixture->owner, card) != TU_UAPI_BUSY ||
        tu_primary_state(&fixture->owner, card, &active, &count,
                          &handle, &epoch) != TU_UAPI_OK ||
        !active || count != 1U || epoch != first_epoch ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != before)
        goto done;
    tu_bo_transfer_end(&token);
    token = (TuBoTransfer){0};
    if (tu_primary_reset(&fixture->owner, card) != TU_UAPI_OK ||
        tu_primary_state(&fixture->owner, card, &active, &count,
                          &handle, &epoch) != TU_UAPI_OK ||
        active || count != 1U || handle != fixture->primary ||
        epoch != first_epoch + 1U ||
        tu_context_acquire(&fixture->owner, fixture->primary,
                            &context) != TU_UAPI_NOT_READY ||
        tu_context_validate_identity(&fixture->owner, fixture->primary,
                                      &context) != TU_UAPI_OK ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != before)
        goto done;
    if (transfer(fixture, fixture->regular, fixture->regular_bo,
                 0x19000000U + card, true) != 0 ||
        tu_primary_retain(&fixture->owner, card, &handle, &undo) !=
            TU_UAPI_OK || handle != fixture->primary ||
        tu_primary_state(&fixture->owner, card, &active, &count,
                          &handle, &epoch) != TU_UAPI_OK ||
        !active || count != 2U || epoch != first_epoch + 1U ||
        tu_primary_release(&fixture->owner, card) != TU_UAPI_OK ||
        tu_primary_release(&fixture->owner, card) != TU_UAPI_OK ||
        tu_primary_release(&fixture->owner, card) != TU_UAPI_STALE ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != before)
        goto done;
    result = 0;
done:
    if (token.submitted) {
        if (!token.quiet)
            (void)tu_bo_transfer_wait(&token);
        if (!token.quiet)
            panic("tutorial U28 failed DMA still owns page");
        tu_bo_transfer_end(&token);
    }
    if (result != 0)
        fail("card", card, status);
    tu_task_release(&fixture->owner);
    dma_free_pages(&fixture->bounce);
    return result;
}

static int scope_state(TuU28ScopeFixture *fixture, u32 card, u64 epoch,
                       u32 hardware_generation, bool gpu_owned,
                       u32 canary)
{
    TuManagedInfo info = {0}, peer = {0};
    u32 active, count;
    u64 handle, current_epoch, physical = 0;
    bool gpu_valid = false, managed_invalid = false, contiguous = false;
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    int status;

    status = tu_primary_state(&fixture->owner, card, &active, &count,
                              &handle, &current_epoch);
    if (status != TU_UAPI_OK || !active || count != 1U ||
        handle != fixture->primary || current_epoch != epoch ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            hardware_generation)
        return fail("scope-state", card, status);
    status = tu_managed_query(&fixture->owner, fixture->managed, &info);
    if (status != TU_UAPI_OK || info.handle != fixture->managed_info.handle ||
        info.address != fixture->managed_info.address ||
        info.bytes != fixture->managed_info.bytes ||
        info.ram_physical != fixture->managed_info.ram_physical ||
        info.vram_physical != fixture->managed_info.vram_physical ||
        info.device != fixture->managed_info.device ||
        info.residency != (gpu_owned ? TU_MANAGED_GPU_RESIDENT :
                                       TU_MANAGED_CPU_RESIDENT) ||
        *(volatile u32 *)info.ram_physical != canary)
        return fail("scope-backing", card, status);
    status = tu_gpu_vm_managed_state(&fixture->owner, fixture->primary,
                                     fixture->managed_va,
                                     TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                     &managed_invalid, &physical);
    if (status != TU_UAPI_OK || gpu_valid != gpu_owned ||
        managed_invalid == gpu_owned || physical != info.vram_physical)
        return fail("scope-gpu-pte", card, status);
    status = PageTable_user_range(&fixture->owner.user_table,
                                   fixture->managed_va,
                                   TU_MANAGED_BLOCK_BYTES, PTE_R | PTE_W,
                                   &physical, &contiguous);
    if (gpu_owned ? status == 0 :
                    (status != 0 || !contiguous ||
                     physical != info.ram_physical))
        return fail("scope-cpu-pte", card, status);
    status = tu_managed_query(&fixture->owner, fixture->peer_managed, &peer);
    if (status != TU_UAPI_OK ||
        peer.handle != fixture->peer_info.handle ||
        peer.address != fixture->peer_info.address ||
        peer.ram_physical != fixture->peer_info.ram_physical ||
        peer.residency != TU_MANAGED_CPU_RESIDENT ||
        *(volatile u32 *)peer.ram_physical != (canary ^ 0x11110000U) ||
        tu_stream_query(&fixture->owner, fixture->peer_stream) != TU_UAPI_OK)
        return fail("scope-peer", card, status);
    return 0;
}

static int peer_state(TuU28ScopeFixture *fixture, u32 card, u32 canary)
{
    TuManagedInfo info = {0};
    u64 physical = 0;
    bool gpu_valid = false, managed_invalid = false, contiguous = false;
    int status = tu_managed_query(&fixture->owner, fixture->peer_managed,
                                   &info);

    if (status != TU_UAPI_OK || info.handle != fixture->peer_info.handle ||
        info.address != fixture->peer_info.address ||
        info.bytes != fixture->peer_info.bytes ||
        info.ram_physical != fixture->peer_info.ram_physical ||
        info.vram_physical != fixture->peer_info.vram_physical ||
        info.device != fixture->peer_info.device ||
        info.residency != TU_MANAGED_CPU_RESIDENT ||
        *(volatile u32 *)info.ram_physical != (canary ^ 0x11110000U) ||
        tu_stream_query(&fixture->owner, fixture->peer_stream) != TU_UAPI_OK)
        return fail("scope-peer", card, status);
    status = tu_gpu_vm_managed_state(&fixture->owner, fixture->peer,
                                     fixture->peer_va,
                                     TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                     &managed_invalid, &physical);
    if (status != TU_UAPI_OK || gpu_valid || !managed_invalid ||
        physical != info.vram_physical ||
        PageTable_user_range(&fixture->owner.user_table,
                             fixture->peer_va, TU_MANAGED_BLOCK_BYTES,
                             PTE_R | PTE_W, &physical, &contiguous) != 0 ||
        !contiguous || physical != info.ram_physical)
        return fail("scope-peer-pte", card, status);
    return 0;
}

static int managed_scope_card(u32 card)
{
    TuU28ScopeFixture *fixture = &tu_u28_scope;
    TuPrimaryUndo undo;
    TuContext *context;
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    u32 active, count, hardware_generation, canary = 0x28000000U | card;
    u64 root, handle, epoch, after;
    const char *phase = "scope-setup";
    int status = TU_UAPI_OK, result = -1;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x28a0U + card;
    hardware_generation = regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE, &root) != 0)
        goto done;
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    status = tu_primary_retain(&fixture->owner, card, &fixture->primary,
                               &undo);
    if (status != TU_UAPI_OK ||
        tu_context_create(&fixture->owner, card, &fixture->peer) !=
            TU_UAPI_OK ||
        tu_managed_alloc(&fixture->owner, fixture->primary,
                          TU_MANAGED_BLOCK_BYTES, &fixture->managed,
                          &fixture->managed_va) != TU_UAPI_OK ||
        tu_managed_query(&fixture->owner, fixture->managed,
                          &fixture->managed_info) != TU_UAPI_OK ||
        tu_gpuva_reserve(&fixture->owner, fixture->peer,
                          fixture->managed_va, TU_MANAGED_BLOCK_BYTES,
                          &fixture->peer_reservation) != TU_UAPI_OK ||
        fixture->peer_reservation != fixture->managed_va ||
        tu_managed_alloc(&fixture->owner, fixture->peer,
                          TU_MANAGED_BLOCK_BYTES, &fixture->peer_managed,
                          &fixture->peer_va) != TU_UAPI_OK ||
        fixture->peer_va == fixture->managed_va ||
        tu_managed_query(&fixture->owner, fixture->peer_managed,
                          &fixture->peer_info) != TU_UAPI_OK ||
        tu_bo_create(&fixture->owner, fixture->primary, U28_PAGE_BYTES,
                      &fixture->regular_bo) != TU_UAPI_OK ||
        tu_gpuva_reserve(&fixture->owner, fixture->primary, 0x90000ULL,
                          U28_PAGE_BYTES, &fixture->regular_va) !=
            TU_UAPI_OK ||
        tu_gpu_vm_map(&fixture->owner, fixture->primary,
                       fixture->regular_va, fixture->regular_bo, 0,
                       U28_PAGE_BYTES, TU_VM_ACCESS_R) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->primary,
                          &fixture->stream) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->peer,
                          &fixture->peer_stream) != TU_UAPI_OK)
        goto done;
    *(volatile u32 *)fixture->managed_info.ram_physical = canary;
    *(volatile u32 *)fixture->peer_info.ram_physical =
        canary ^ 0x11110000U;
    status = tu_primary_state(&fixture->owner, card, &active, &count,
                              &handle, &epoch);
    if (status != TU_UAPI_OK || !active || count != 1U ||
        handle != fixture->primary)
        goto done;
    phase = "scope-cpu-busy";
    if (tu_primary_reset(&fixture->owner, card) != TU_UAPI_BUSY ||
        tu_primary_release(&fixture->owner, card) != TU_UAPI_BUSY ||
        scope_state(fixture, card, epoch, hardware_generation, false,
                    canary) != 0)
        goto done;
    if (tu_gpu_vm_unmap(&fixture->owner, fixture->primary,
                         fixture->regular_va, U28_PAGE_BYTES) != TU_UAPI_OK ||
        tu_gpuva_release(&fixture->owner, fixture->primary,
                          fixture->regular_va, U28_PAGE_BYTES) !=
            TU_UAPI_OK ||
        tu_bo_destroy(&fixture->owner, fixture->primary,
                       fixture->regular_bo) != TU_UAPI_OK ||
        tu_primary_reset(&fixture->owner, card) != TU_UAPI_BUSY ||
        tu_primary_release(&fixture->owner, card) != TU_UAPI_BUSY ||
        scope_state(fixture, card, epoch, hardware_generation, false,
                    canary) != 0)
        goto done;
    phase = "scope-gpu-busy";
    status = tu_managed_publish_gpu(&fixture->owner, fixture->managed);
    if (status != TU_UAPI_OK ||
        *(volatile u32 *)((volatile u8 *)tu_devices[card].bar[2].addr +
                           fixture->managed_info.vram_physical) != canary ||
        tu_primary_reset(&fixture->owner, card) != TU_UAPI_BUSY ||
        scope_state(fixture, card, epoch, hardware_generation, true,
                    canary) != 0)
        goto done;
    phase = "scope-reclaim";
    if (tu_managed_cpu_fault(&fixture->owner, fixture->managed_va,
                             false) != TU_UAPI_OK ||
        tu_managed_free(&fixture->owner, fixture->managed) != TU_UAPI_OK ||
        tu_primary_reset(&fixture->owner, card) != TU_UAPI_OK ||
        tu_primary_state(&fixture->owner, card, &active, &count,
                          &handle, &after) != TU_UAPI_OK ||
        active || count != 1U || handle != fixture->primary ||
        after != epoch + 1U ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            hardware_generation ||
        tu_managed_query(&fixture->owner, fixture->managed,
                          &fixture->managed_info) != TU_UAPI_STALE ||
        tu_stream_query(&fixture->owner, fixture->stream) != TU_UAPI_STALE ||
        peer_state(fixture, card, canary) != 0 ||
        tu_primary_release(&fixture->owner, card) != TU_UAPI_OK)
        goto done;
    status = tu_context_validate_identity(&fixture->owner, fixture->peer,
                                           &context);
    if (status != TU_UAPI_OK ||
        tu_context_resource_epoch(context) != 1U ||
        tu_managed_free(&fixture->owner, fixture->peer_managed) !=
            TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, fixture->peer_stream) !=
            TU_UAPI_OK ||
        tu_gpuva_release(&fixture->owner, fixture->peer,
                          fixture->peer_reservation,
                          TU_MANAGED_BLOCK_BYTES) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->owner, fixture->peer) != TU_UAPI_OK)
        goto done;
    result = 0;
done:
    if (result != 0)
        fail(phase, card, status);
    tu_task_release(&fixture->owner);
    return result;
}

static int queued_free_scope_card(u32 card)
{
    TuU28ScopeFixture *fixture = &tu_u28_scope;
    TuPrimaryUndo undo;
    TuPoolFreeAsync request = {0};
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    u32 active, count, hardware_generation;
    u64 root, handle, epoch, after, bo, offset, va;
    u64 retired_before;
    const char *phase = "free-setup";
    int status = TU_UAPI_OK, result = -1;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x28b0U + card;
    hardware_generation = regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE, &root) != 0)
        goto done;
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    status = tu_primary_retain(&fixture->owner, card, &fixture->primary,
                               &undo);
    if (status != TU_UAPI_OK ||
        tu_pool_create(&fixture->owner, fixture->primary, U28_PAGE_BYTES,
                        &fixture->pool) != TU_UAPI_OK ||
        tu_pool_alloc(&fixture->owner, fixture->pool, U28_PAGE_BYTES,
                       &fixture->block, &bo, &offset, &va) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->primary,
                          &fixture->stream) != TU_UAPI_OK)
        goto done;
    status = tu_primary_state(&fixture->owner, card, &active, &count,
                              &handle, &epoch);
    if (status != TU_UAPI_OK || !active || count != 1U ||
        handle != fixture->primary)
        goto done;
    header(&request.header, sizeof(request));
    request.context = fixture->primary;
    request.stream = fixture->stream;
    request.pool = fixture->pool;
    request.block = fixture->block;
    retired_before = tu_stream_free_retire_count();
    phase = "free-queued-busy";
    if (tu_stream_pool_free_async(&fixture->owner, &request) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner, fixture->stream) !=
            TU_UAPI_NOT_READY ||
        tu_primary_reset(&fixture->owner, card) != TU_UAPI_BUSY ||
        tu_primary_state(&fixture->owner, card, &active, &count,
                          &handle, &after) != TU_UAPI_OK ||
        !active || count != 1U || handle != fixture->primary ||
        after != epoch ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            hardware_generation ||
        tu_stream_free_retire_count() != retired_before ||
        tu_stream_query(&fixture->owner, fixture->stream) !=
            TU_UAPI_NOT_READY ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      fixture->block) != TU_UAPI_BUSY)
        goto done;
    phase = "free-retire-reset";
    status = TU_UAPI_NOT_READY;
    for (u32 spin = 0; spin < 100000U; ++spin) {
        if (tu_stream_progress() != TU_UAPI_OK) {
            status = TU_UAPI_EXECUTION;
            break;
        }
        status = tu_stream_query(&fixture->owner, fixture->stream);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK ||
        tu_stream_free_retire_count() != retired_before + 1U ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      fixture->block) != TU_UAPI_STALE ||
        tu_primary_reset(&fixture->owner, card) != TU_UAPI_OK ||
        tu_primary_state(&fixture->owner, card, &active, &count,
                          &handle, &after) != TU_UAPI_OK ||
        active || count != 1U || handle != fixture->primary ||
        after != epoch + 1U ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            hardware_generation ||
        tu_stream_query(&fixture->owner, fixture->stream) != TU_UAPI_STALE ||
        tu_primary_release(&fixture->owner, card) != TU_UAPI_OK)
        goto done;
    result = 0;
done:
    if (result != 0)
        fail(phase, card, status);
    tu_task_release(&fixture->owner);
    return result;
}

/* A real S-owned Sv39 RO leaf tests output preflight, not forged U-mode VA. */
static int readonly_output(void)
{
    static TuTask owner;
    u64 root = 0, readonly = 0;
    TuPrimaryRetain *retain;
    TuRuntimeResolve *resolve;
    u32 active, count;
    u64 handle, epoch;
    int result = -1;

    memset(&owner, 0, sizeof(owner));
    owner.slot = 0U;
    owner.generation = 0x19f0U;
    if (tu_task_allocate_page(&owner, TU_PAGE_TABLE, &root) != 0)
        goto done;
    owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&owner, TU_PAGE_USER, &readonly) != 0 ||
        tu_task_map_page(&owner, 0x501000ULL, readonly,
                         PTE_U | PTE_R) != 0)
        goto done;
    memset((void *)readonly, 0, PAGE_SIZE);
    retain = (TuPrimaryRetain *)readonly;
    header(&retain->header, sizeof(*retain));
    retain->device = 0;
    resolve = (TuRuntimeResolve *)(readonly + 64U);
    header(&resolve->header, sizeof(*resolve));
    if (tu_uapi_dispatch(&owner, TU_UAPI_PRIMARY_RETAIN,
                         0x501000ULL, sizeof(*retain)) != TU_UAPI_FAULT ||
        retain->handle ||
        tu_uapi_dispatch(&owner, TU_UAPI_RUNTIME_RESOLVE,
                         0x501040ULL, sizeof(*resolve)) != TU_UAPI_FAULT ||
        resolve->context ||
        tu_primary_state(&owner, 0U, &active, &count, &handle,
                          &epoch) != TU_UAPI_OK ||
        active || count || handle || epoch || owner.current_depth)
        goto done;
    result = 0;
done:
    tu_task_release(&owner);
    return result;
}

int tu_test_unit28(void)
{
    if (tu_run_user_unit(28U) != 0)
        return fail("user", 0, -1);
    if (readonly_output() != 0)
        return fail("readonly-output", 0, -1);
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card) != 0)
            return -1;
    for (u32 card = 0; card < tu_device_count; ++card)
        if (managed_scope_card(card) != 0 ||
            queued_free_scope_card(card) != 0)
            return -1;
    tu_puts("TU U28 CHECK primary epoch, scoped reset and runtime DMA\n");
    tu_puts("TU U28 CHECK managed scope, peer isolation and queued FREE\n");
    return 0;
}
