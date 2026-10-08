#include "gpuva.h"
#include "bo.h"
#include "tu_contract.h"
#include "uapi.h"

int tu_test_unit13(void)
{
    TuTask owner = {0}, foreign = {0};
    u64 before[TU_CARD_COUNT] = {0};
    u64 addresses[TU_GPUVA_CAPACITY] = {0};
    u64 context = 0, extra = 0;
    u64 root = 0, readonly = 0;
    u32 created = 0;
    int result = -1;

    if (tu_bo_init() != TU_UAPI_OK)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        before[card] = tu_bo_free_bytes(card);
        if (before[card] == ~(u64)0)
            return -1;
    }
    if (tu_run_user_unit(13U) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_free_bytes(card) != before[card])
            return -1;

    owner.slot = 1U;
    owner.generation = 0x9911U;
    foreign.slot = 0U;
    foreign.generation = 0x9911U;
    if (tu_context_create(&owner, 0, &context) != TU_UAPI_OK)
        goto done;
    if (tu_gpuva_reserve(&foreign, context, 0x10000ULL,
                          TU_GPUVA_GRANULARITY,
                          &extra) != TU_UAPI_STALE)
        goto done;
    for (; created < TU_GPUVA_CAPACITY; ++created) {
        if (tu_gpuva_reserve(&owner, context, 0,
                              TU_GPUVA_GRANULARITY,
                              &addresses[created]) != TU_UAPI_OK ||
            addresses[created] != TU_GPUVA_FIRST +
                                  (u64)created * TU_GPUVA_GRANULARITY)
            goto done;
    }
    if (tu_gpuva_reserve(&owner, context, 0,
                          TU_GPUVA_GRANULARITY,
                          &extra) != TU_UAPI_NO_MEMORY ||
        tu_context_destroy(&owner, context) != TU_UAPI_BUSY)
        goto done;
    for (u32 index = 0; index < created; ++index) {
        if (tu_gpuva_release(&owner, context, addresses[index],
                              TU_GPUVA_GRANULARITY) != TU_UAPI_OK)
            goto done;
        addresses[index] = 0;
    }
    created = 0;
    if (tu_gpuva_reserve(&owner, context, 0x10000ULL,
                          TU_GPUVA_GRANULARITY, &extra) != TU_UAPI_OK ||
        tu_task_allocate_page(&owner, TU_PAGE_TABLE, &root) != 0)
        goto done;
    owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&owner, TU_PAGE_USER, &readonly) != 0 ||
        tu_task_map_page(&owner, 0x500000ULL, readonly,
                         PTE_U | PTE_R) != 0)
        goto done;
    memset((void *)readonly, 0, PAGE_SIZE);
    TuVaRelease *request = (TuVaRelease *)readonly;
    request->header.version = TU_UAPI_VERSION;
    request->header.size = sizeof(*request);
    request->context = context;
    request->address = extra;
    request->bytes = TU_GPUVA_GRANULARITY;
    if (tu_uapi_dispatch(&owner, TU_UAPI_VA_RELEASE, 0x500000ULL,
                          sizeof(*request)) != TU_UAPI_OK)
        goto done;
    if (tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    context = 0;
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_free_bytes(card) != before[card])
            goto done;
    tu_puts("TU U13 CHECK per-Context VA reservation, no backing\n");
    result = 0;
done:
    if (context) {
        if (tu_gpuva_drop_owner(&owner) != TU_UAPI_OK)
            tu_puts("TU U13 CLEANUP FAIL: VA still referenced\n");
        tu_context_destroy(&owner, context);
    }
    tu_task_release(&owner);
    return result;
}
