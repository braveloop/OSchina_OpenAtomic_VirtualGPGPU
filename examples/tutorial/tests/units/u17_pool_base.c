#include "bo.h"
#include "pool.h"
#include "tu_contract.h"

/* The early Pool lesson uses only Context, BO, GPUVA and GPUVM. */
static int tu_pool_base_card(u32 device)
{
    TuTask owner = {0};
    TuTask foreign = {0};
    DmaBuffer page = {0};
    TuBoTransfer transfer = {0};
    u64 context = 0, pool = 0, block[2] = {0}, bo[2] = {0};
    u64 offset[2] = {0}, va[2] = {0};
    u64 recycled = 0, recycled_bo = 0, recycled_offset = 0;
    u64 recycled_va = 0, old = 0;
    int result = -1;

    owner.slot = 2U;
    owner.generation = 0x3101U;
    foreign.slot = 3U;
    foreign.generation = 0x3102U;
    if (tu_context_create(&owner, device, &context) != TU_UAPI_OK ||
        tu_pool_create(&owner, context, 2U * TU_POOL_BLOCK_BYTES,
                       &pool) != TU_UAPI_OK ||
        dma_alloc_pages(0, &page) != 0)
        goto done;
    for (u32 i = 0; i < 2U; ++i)
        if (tu_pool_alloc(&owner, pool, TU_POOL_BLOCK_BYTES, &block[i],
                          &bo[i], &offset[i], &va[i]) != TU_UAPI_OK)
            goto done;
    if (bo[0] != bo[1] || offset[0] == offset[1] || va[0] == va[1] ||
        tu_pool_alloc(&owner, pool, TU_POOL_BLOCK_BYTES, &recycled,
                      &recycled_bo, &recycled_offset,
                      &recycled_va) != TU_UAPI_NO_MEMORY ||
        tu_pool_free(&foreign, pool, block[0]) != TU_UAPI_STALE ||
        tu_pool_destroy(&owner, pool) != TU_UAPI_BUSY)
        goto done;

    /* A submitted ring DMA retains the backing BO after device completion. */
    if (tu_bo_transfer_begin(&owner, context, bo[0], offset[0],
                             page.phys_addr, TU_DMA_PAGE_BYTES, false,
                             &transfer) != TU_UAPI_OK ||
        tu_pool_free(&owner, pool, block[0]) != TU_UAPI_BUSY ||
        tu_bo_transfer_wait(&transfer) != TU_UAPI_OK ||
        !transfer.quiet ||
        tu_pool_free(&owner, pool, block[0]) != TU_UAPI_BUSY)
        goto done;
    tu_bo_transfer_end(&transfer);
    if (tu_pool_free(&owner, pool, block[0]) != TU_UAPI_OK)
        goto done;
    old = block[0];
    block[0] = 0;
    if (tu_pool_alloc(&owner, pool, TU_POOL_BLOCK_BYTES, &recycled,
                      &recycled_bo, &recycled_offset,
                      &recycled_va) != TU_UAPI_OK ||
        recycled_bo != bo[0] || recycled_offset != offset[0] ||
        recycled_va != va[0] || recycled == old ||
        tu_pool_free(&owner, pool, old) != TU_UAPI_STALE ||
        tu_pool_free(&owner, pool, recycled) != TU_UAPI_OK ||
        tu_pool_free(&owner, pool, block[1]) != TU_UAPI_OK ||
        tu_pool_destroy(&owner, pool) != TU_UAPI_OK)
        goto done;
    pool = 0;
    if (tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    context = 0;
    tu_puts("TU U17 BASE CHECK capacity, DMA hold, foreign, stale token, reuse\n");
    result = 0;
done:
    if (transfer.submitted) {
        if (!transfer.quiet)
            (void)tu_bo_transfer_wait(&transfer);
        if (!transfer.quiet)
            panic("tutorial U17 DMA backing not quiet");
        tu_bo_transfer_end(&transfer);
    }
    if (page.cpu_addr)
        dma_free_pages(&page);
    if (result)
        tu_puts("TU U17 BASE CHECK FAIL\n");
    return result;
}

int tu_test_pool_base(void)
{
    for (u32 device = 0; device < tu_device_count; ++device)
        if (tu_pool_base_card(device))
            return -1;
    return 0;
}
