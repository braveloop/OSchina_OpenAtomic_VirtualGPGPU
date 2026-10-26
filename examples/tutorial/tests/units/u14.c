#include "bo.h"
#include "tu_contract.h"
#include "uapi.h"

int tu_test_unit14(void)
{
    TuTask owner = {0};
    TuTask foreign = {0};
    DmaBuffer page = {0};
    TuBoTransfer transfer = {0};
    u64 context = 0, first = 0;
    u64 root = 0, readonly = 0;
    u64 handles[TU_BO_CAPACITY] = {0};
    u32 created = 0;
    int result = -1;

    if (tu_bo_init() != TU_UAPI_OK)
        return -1;
    owner.slot = 1U;
    owner.generation = 0x1234U;
    foreign.slot = 0U;
    foreign.generation = 0x4321U;
    if (tu_context_create(&owner, 0, &context) != TU_UAPI_OK ||
        tu_bo_create(&owner, context, TU_BO_GRANULARITY,
                     &first) != TU_UAPI_OK ||
        dma_alloc_pages(0, &page) != 0)
        goto done;
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i)
        ((u8 *)page.cpu_addr)[i] = (u8)(i * 3U + 7U);
    if (tu_bo_transfer_begin(&owner, context, first, 0,
                             page.phys_addr, TU_DMA_PAGE_BYTES, false,
                             &transfer) != TU_UAPI_OK)
        goto done;
    if (tu_bo_destroy(&owner, context, first) != TU_UAPI_BUSY)
        goto done;
    if (tu_bo_transfer_wait(&transfer) != TU_UAPI_OK ||
        !transfer.quiet)
        goto done;
    tu_bo_transfer_end(&transfer);
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i)
        ((u8 *)page.cpu_addr)[i] = 0;
    if (tu_bo_transfer_begin(&owner, context, first, 0,
                             page.phys_addr, TU_DMA_PAGE_BYTES, true,
                             &transfer) != TU_UAPI_OK ||
        tu_bo_transfer_wait(&transfer) != TU_UAPI_OK ||
        !transfer.quiet)
        goto done;
    tu_bo_transfer_end(&transfer);
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i)
        if (((u8 *)page.cpu_addr)[i] != (u8)(i * 3U + 7U))
            goto done;
    if (tu_bo_destroy(&foreign, context, first) != TU_UAPI_STALE)
        goto done;
    if (tu_bo_transfer_begin(&owner, context, first, 0,
                             page.phys_addr, TU_DMA_PAGE_BYTES, false,
                             &transfer) != TU_UAPI_OK ||
        tu_ring_reset(transfer.ring) != 0 ||
        tu_bo_transfer_wait(&transfer) != TU_UAPI_EXECUTION ||
        !transfer.quiet)
        goto done;
    tu_bo_transfer_end(&transfer);
    if (tu_bo_create(&owner, context, TU_BO_GRANULARITY,
                     &handles[0]) != TU_UAPI_STALE ||
        tu_bo_transfer_begin(&owner, context, first, 0,
                             page.phys_addr, TU_DMA_PAGE_BYTES, false,
                             &transfer) != TU_UAPI_STALE)
        goto done;
    if (tu_bo_destroy(&owner, context, first) != TU_UAPI_OK)
        goto done;
    first = 0;
    if (tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    context = 0;
    if (tu_context_create(&owner, 0, &context) != TU_UAPI_OK ||
        tu_bo_create(&owner, context, TU_BO_GRANULARITY,
                     &first) != TU_UAPI_OK)
        goto done;
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i)
        ((u8 *)page.cpu_addr)[i] = (u8)(i * 5U + 11U);
    if (tu_bo_transfer_begin(&owner, context, first, 0,
                             page.phys_addr, TU_DMA_PAGE_BYTES, false,
                             &transfer) != TU_UAPI_OK ||
        tu_bo_transfer_wait(&transfer) != TU_UAPI_OK ||
        !transfer.quiet)
        goto done;
    tu_bo_transfer_end(&transfer);
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i)
        ((u8 *)page.cpu_addr)[i] = 0;
    if (tu_bo_transfer_begin(&owner, context, first, 0,
                             page.phys_addr, TU_DMA_PAGE_BYTES, true,
                             &transfer) != TU_UAPI_OK ||
        tu_bo_transfer_wait(&transfer) != TU_UAPI_OK ||
        !transfer.quiet)
        goto done;
    tu_bo_transfer_end(&transfer);
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i)
        if (((u8 *)page.cpu_addr)[i] != (u8)(i * 5U + 11U))
            goto done;
    if (tu_task_allocate_page(&owner, TU_PAGE_TABLE, &root) != 0)
        goto done;
    owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&owner, TU_PAGE_USER, &readonly) != 0 ||
        tu_task_map_page(&owner, 0x400000ULL, readonly,
                         PTE_U | PTE_R) != 0)
        goto done;
    memset((void *)readonly, 0, PAGE_SIZE);
    TuBoCopy *read_copy = (TuBoCopy *)readonly;
    read_copy->header.version = TU_UAPI_VERSION;
    read_copy->header.size = sizeof(*read_copy);
    read_copy->context = context;
    read_copy->handle = first;
    read_copy->user_va = 0x400100ULL;
    read_copy->bytes = 16;
    read_copy->direction = TU_BO_COPY_H2D;
    for (u32 i = 0; i < 16; ++i)
        ((u8 *)readonly)[0x100U + i] = (u8)(i + 13U);
    if (tu_uapi_dispatch(&owner, TU_UAPI_BO_COPY, 0x400000ULL,
                          sizeof(*read_copy)) != TU_UAPI_OK)
        goto done;
    TuBoDestroy *read_destroy = (TuBoDestroy *)readonly;
    memset((void *)readonly, 0, sizeof(*read_destroy));
    read_destroy->header.version = TU_UAPI_VERSION;
    read_destroy->header.size = sizeof(*read_destroy);
    read_destroy->context = context;
    read_destroy->handle = first;
    if (tu_uapi_dispatch(&owner, TU_UAPI_BO_DESTROY, 0x400000ULL,
                          sizeof(*read_destroy)) != TU_UAPI_OK)
        goto done;
    first = 0;
    dma_free_pages(&page);
    page = (DmaBuffer){0};
    if (tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    context = 0;
    if (tu_run_user_unit(14U) != 0)
        goto done;

    /* One user Task exited with a live BO.  All 64 slots must be reusable. */
    if (tu_context_create(&owner, 0, &context) != TU_UAPI_OK)
        goto done;
    for (; created < TU_BO_CAPACITY; ++created)
        if (tu_bo_create(&owner, context, TU_BO_GRANULARITY,
                         &handles[created]) != TU_UAPI_OK)
            goto done;
    if (tu_bo_create(&owner, context, TU_BO_GRANULARITY,
                     &first) != TU_UAPI_NO_MEMORY)
        goto done;
    for (u32 i = 0; i < created; ++i) {
        if (tu_bo_destroy(&owner, context, handles[i]) != TU_UAPI_OK)
            goto done;
        handles[i] = 0;
    }
    created = 0;
    if (tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    context = 0;
    tu_puts("TU U14 CHECK U-mode BO DMA, owner, busy and cleanup\n");
    result = 0;
done:
    if (transfer.submitted) {
        if (!transfer.quiet && tu_bo_transfer_wait(&transfer) !=
                               TU_UAPI_OK && !transfer.quiet)
            tu_puts("TU U14 CLEANUP FAIL: DMA still active\n");
        if (transfer.quiet)
            tu_bo_transfer_end(&transfer);
    }
    if (page.cpu_addr && !transfer.submitted)
        dma_free_pages(&page);
    if (first)
        tu_bo_destroy(&owner, context, first);
    for (u32 i = 0; i < created; ++i)
        if (handles[i])
            tu_bo_destroy(&owner, context, handles[i]);
    if (context)
        tu_context_destroy(&owner, context);
    tu_task_release(&owner);
    return result;
}
