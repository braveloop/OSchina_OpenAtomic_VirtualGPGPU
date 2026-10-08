#include "primary.h"
#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "uapi.h"
#include "tu_contract.h"

#define U19_PAGE_BYTES 65536ULL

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

static void header(TuUapiHeader *value, u32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = 0;
    value->reserved[1] = 0;
}

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U19 FAIL phase=");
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
        panic("tutorial U19 transfer failed to quiet");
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
                          U19_PAGE_BYTES, &fixture->regular_bo);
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
                          U19_PAGE_BYTES, &fixture->primary_bo);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_gpuva_reserve(&fixture->owner, fixture->primary,
                              0x90000ULL, U19_PAGE_BYTES,
                              &fixture->primary_va);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_gpu_vm_map(&fixture->owner, fixture->primary,
                           fixture->primary_va, fixture->primary_bo, 0,
                           U19_PAGE_BYTES, TU_VM_ACCESS_R);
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
            panic("tutorial U19 failed DMA still owns page");
        tu_bo_transfer_end(&token);
    }
    if (result != 0)
        fail("card", card, status);
    tu_task_release(&fixture->owner);
    dma_free_pages(&fixture->bounce);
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

int tu_test_unit19(void)
{
    if (tu_run_user_unit(19U) != 0)
        return fail("user", 0, -1);
    if (readonly_output() != 0)
        return fail("readonly-output", 0, -1);
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card) != 0)
            return -1;
    tu_puts("TU U19 CHECK primary epoch, scoped reset and runtime DMA\n");
    return 0;
}
