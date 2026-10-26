#include "bo.h"
#include "pool.h"
#include "stream.h"
#include "tu_contract.h"

/* FREE is ordered on the real Stream FIFO and the real ring/BO lifetime. */
static int tu_free_base_card(u32 device)
{
    TuTask owner = {0};
    DmaBuffer page = {0};
    TuBoTransfer transfer = {0};
    TuPoolFreeAsync free_request = {0};
    u64 context = 0, pool[2] = {0}, stream = 0;
    u64 block[2] = {0}, bo[2] = {0}, offset[2] = {0}, va[2] = {0};
    u64 recycled = 0, recycled_bo = 0, recycled_offset = 0;
    u64 recycled_va = 0, retired = tu_stream_free_retire_count();
    int result = -1;

    owner.slot = 4U;
    owner.generation = 0x3201U;
    if (tu_context_create(&owner, device, &context) != TU_UAPI_OK ||
        tu_pool_create(&owner, context, TU_POOL_BLOCK_BYTES,
                       &pool[0]) != TU_UAPI_OK ||
        tu_pool_create(&owner, context, TU_POOL_BLOCK_BYTES,
                       &pool[1]) != TU_UAPI_OK ||
        tu_stream_create(&owner, context, &stream) != TU_UAPI_OK ||
        dma_alloc_pages(0, &page) != 0)
        goto done;
    for (u32 i = 0; i < 2U; ++i)
        if (tu_pool_alloc(&owner, pool[i], TU_POOL_BLOCK_BYTES, &block[i],
                          &bo[i], &offset[i], &va[i]) != TU_UAPI_OK)
            goto done;
    if (bo[0] == bo[1])
        goto done;
    if (tu_bo_transfer_begin(&owner, context, bo[0], offset[0],
                             page.phys_addr, TU_DMA_PAGE_BYTES, false,
                             &transfer) != TU_UAPI_OK)
        goto done;
    free_request.context = context;
    free_request.stream = stream;
    free_request.pool = pool[0];
    free_request.block = block[0];
    if (tu_stream_pool_free_async(&owner, &free_request) != TU_UAPI_OK)
        goto done;
    free_request.pool = pool[1];
    free_request.block = block[1];
    if (tu_stream_pool_free_async(&owner, &free_request) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK ||
        tu_stream_query(&owner, stream) != TU_UAPI_NOT_READY ||
        tu_stream_free_retire_count() != retired ||
        tu_pool_alloc(&owner, pool[0], TU_POOL_BLOCK_BYTES, &recycled,
                      &recycled_bo, &recycled_offset,
                      &recycled_va) != TU_UAPI_BUSY ||
        tu_stream_destroy(&owner, stream) != TU_UAPI_BUSY)
        goto done;

    /* Even a completed DMA cannot release either block until its BO ref ends. */
    if (tu_bo_transfer_wait(&transfer) != TU_UAPI_OK || !transfer.quiet ||
        tu_stream_progress() != TU_UAPI_OK ||
        tu_stream_free_retire_count() != retired ||
        tu_stream_query(&owner, stream) != TU_UAPI_NOT_READY)
        goto done;
    tu_bo_transfer_end(&transfer);
    if (tu_stream_progress() != TU_UAPI_OK ||
        tu_stream_query(&owner, stream) != TU_UAPI_OK ||
        tu_stream_free_retire_count() != retired + 2U ||
        tu_pool_alloc(&owner, pool[0], TU_POOL_BLOCK_BYTES, &recycled,
                      &recycled_bo, &recycled_offset,
                      &recycled_va) != TU_UAPI_OK ||
        recycled_bo != bo[0] || recycled_offset != offset[0] ||
        recycled == block[0] ||
        tu_pool_free(&owner, pool[0], block[0]) != TU_UAPI_STALE ||
        tu_pool_free(&owner, pool[1], block[1]) != TU_UAPI_STALE ||
        tu_pool_free(&owner, pool[0], recycled) != TU_UAPI_OK ||
        tu_stream_destroy(&owner, stream) != TU_UAPI_OK)
        goto done;
    stream = 0;
    if (tu_pool_destroy(&owner, pool[0]) != TU_UAPI_OK ||
        tu_pool_destroy(&owner, pool[1]) != TU_UAPI_OK)
        goto done;
    pool[0] = pool[1] = 0;
    if (tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    context = 0;
    tu_puts("TU U18 BASE CHECK real DMA hold, FIFO, retirement, token reuse\n");
    result = 0;
done:
    if (transfer.submitted) {
        if (!transfer.quiet)
            (void)tu_bo_transfer_wait(&transfer);
        if (!transfer.quiet)
            panic("tutorial U18 DMA backing not quiet");
        tu_bo_transfer_end(&transfer);
    }
    if (page.cpu_addr)
        dma_free_pages(&page);
    if (result)
        tu_puts("TU U18 BASE CHECK FAIL\n");
    return result;
}

/* A canceled suffix must not poison an already retired prefix or free its BO. */
static int tu_free_cancel_prefix_card(u32 device)
{
    TuTask owner = {0};
    TuContext *held_context = NULL;
    TuPoolFreeAsync request = {0};
    u64 context = 0, pool = 0, stream[2] = {0};
    u64 block[2] = {0}, bo[2] = {0}, offset[2] = {0}, va[2] = {0};
    u64 canceled = tu_stream_exit_cancel_free_count();
    int result = -1;

    owner.slot = 5U;
    owner.generation = 0x3202U;
    if (tu_context_create(&owner, device, &context) != TU_UAPI_OK ||
        tu_pool_create(&owner, context, 2U * TU_POOL_BLOCK_BYTES,
                       &pool) != TU_UAPI_OK ||
        tu_stream_create(&owner, context, &stream[0]) != TU_UAPI_OK)
        goto done;
    for (u32 i = 0; i < 2U; ++i)
        if (tu_pool_alloc(&owner, pool, TU_POOL_BLOCK_BYTES, &block[i],
                          &bo[i], &offset[i], &va[i]) != TU_UAPI_OK)
            goto done;
    request.context = context;
    request.pool = pool;
    request.stream = stream[0];
    request.block = block[0];
    if (tu_stream_pool_free_async(&owner, &request) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK ||
        tu_stream_wait_result(&owner, stream[0], 1U) != TU_UAPI_OK)
        goto done;
    request.block = block[1];
    if (tu_stream_pool_free_async(&owner, &request) != TU_UAPI_OK ||
        tu_context_acquire(&owner, context, &held_context) != TU_UAPI_OK)
        goto done;
    if (tu_pool_scope_preflight(held_context) != TU_UAPI_BUSY)
        goto done;
    tu_context_put(held_context);
    held_context = NULL;
    if (tu_stream_cancel_queued(&owner, stream[0]) != TU_UAPI_OK ||
        tu_stream_wait_result(&owner, stream[0], 1U) != TU_UAPI_OK ||
        tu_stream_wait_result(&owner, stream[0], 2U) != TU_UAPI_CANCELLED ||
        tu_stream_query(&owner, stream[0]) != TU_UAPI_CANCELLED ||
        tu_stream_sync(&owner, stream[0]) != TU_UAPI_CANCELLED ||
        tu_stream_cancel_queued(&owner, stream[0]) != TU_UAPI_OK ||
        tu_stream_pool_free_async(&owner, &request) != TU_UAPI_BUSY ||
        tu_stream_exit_cancel_free_count() != canceled)
        goto done;

    /* Owner exit cancels this still-live block once, never retiring it. */
    if (tu_stream_create(&owner, context, &stream[1]) != TU_UAPI_OK)
        goto done;
    request.stream = stream[1];
    if (tu_stream_pool_free_async(&owner, &request) != TU_UAPI_OK ||
        tu_stream_cancel_owner(&owner) != TU_UAPI_OK ||
        tu_stream_exit_cancel_free_count() != canceled + 1U ||
        tu_stream_cancel_owner(&owner) != TU_UAPI_OK ||
        tu_stream_exit_cancel_free_count() != canceled + 1U ||
        tu_stream_wait_result(&owner, stream[1], 1U) != TU_UAPI_CANCELLED ||
        !tu_stream_owner_quiet(&owner) ||
        tu_pool_free(&owner, pool, block[1]) != TU_UAPI_OK ||
        tu_stream_destroy(&owner, stream[1]) != TU_UAPI_OK ||
        tu_stream_destroy(&owner, stream[0]) != TU_UAPI_OK)
        goto done;
    stream[0] = stream[1] = 0;
    if (tu_pool_destroy(&owner, pool) != TU_UAPI_OK)
        goto done;
    pool = 0;
    if (tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    context = 0;
    tu_puts("TU U18 BASE CHECK prefix success, cancelled suffix, owner exit\n");
    result = 0;
done:
    if (held_context)
        tu_context_put(held_context);
    if (result)
        tu_puts("TU U18 BASE PREFIX CHECK FAIL\n");
    return result;
}

/* Reset cancels the whole suffix without treating a completed DMA as unheld. */
static int tu_free_reset_suffix_card(u32 device)
{
    TuTask owner = {0};
    TuContext *held_context = NULL;
    TuContext *stale_context = NULL;
    TuRing *ring = tu_bo_device_ring(device);
    DmaBuffer page = {0};
    TuBoTransfer transfer = {0};
    TuPoolFreeAsync request = {0};
    u64 context = 0, pool[2] = {0}, stream = 0;
    u64 block[2] = {0}, bo[2] = {0}, offset[2] = {0}, va[2] = {0};
    u64 retired = tu_stream_free_retire_count();
    const char *phase = "setup";
    int result = -1;

    owner.slot = 6U;
    owner.generation = 0x3203U;
    if (!ring ||
        tu_context_create(&owner, device, &context) != TU_UAPI_OK ||
        tu_pool_create(&owner, context, TU_POOL_BLOCK_BYTES,
                       &pool[0]) != TU_UAPI_OK ||
        tu_pool_create(&owner, context, TU_POOL_BLOCK_BYTES,
                       &pool[1]) != TU_UAPI_OK ||
        tu_stream_create(&owner, context, &stream) != TU_UAPI_OK ||
        dma_alloc_pages(0, &page) != 0)
        goto done;
    phase = "alloc";
    for (u32 i = 0; i < 2U; ++i)
        if (tu_pool_alloc(&owner, pool[i], TU_POOL_BLOCK_BYTES, &block[i],
                          &bo[i], &offset[i], &va[i]) != TU_UAPI_OK)
            goto done;
    if (bo[0] == bo[1] ||
        tu_bo_transfer_begin(&owner, context, bo[1], offset[1],
                             page.phys_addr, TU_DMA_PAGE_BYTES, false,
                             &transfer) != TU_UAPI_OK ||
        tu_bo_transfer_wait(&transfer) != TU_UAPI_OK || !transfer.quiet)
        goto done;
    phase = "enqueue-head";
    request.context = context;
    request.stream = stream;
    request.pool = pool[0];
    request.block = block[0];
    if (tu_stream_pool_free_async(&owner, &request) != TU_UAPI_OK)
        goto done;
    phase = "enqueue-suffix";
    request.pool = pool[1];
    request.block = block[1];
    if (tu_stream_pool_free_async(&owner, &request) != TU_UAPI_OK)
        goto done;
    phase = "retain-context";
    if (tu_context_acquire(&owner, context, &held_context) != TU_UAPI_OK)
        goto done;
    phase = "ring-reset";
    if (tu_ring_init(ring, ring->card, ring->offset, ring->entries) != 0)
        goto done;
    phase = "progress";
    if (tu_stream_progress() != TU_UAPI_OK)
        goto done;
    phase = "tail1";
    if (tu_stream_wait_result(&owner, stream, 1U) != TU_UAPI_STALE)
        goto done;
    phase = "tail2";
    if (tu_stream_wait_result(&owner, stream, 2U) != TU_UAPI_STALE)
        goto done;
    phase = "retire-quiet";
    if (tu_stream_free_retire_count() != retired ||
        !tu_stream_owner_quiet(&owner))
        goto done;
    phase = "stale-reacquire";
    if (tu_context_acquire(&owner, context, &stale_context) != TU_UAPI_STALE ||
        stale_context)
        goto done;
    phase = "scope-held";
    if (tu_pool_scope_preflight(held_context) != TU_UAPI_BUSY)
        goto done;
    tu_context_put(held_context);
    held_context = NULL;
    phase = "stale-destroy";
    if (tu_stream_destroy(&owner, stream) != TU_UAPI_OK)
        goto done;
    stream = 0;
    tu_bo_transfer_end(&transfer);
    phase = "pool-drop";
    if (tu_pool_drop_owner(&owner) != TU_UAPI_OK)
        goto done;
    phase = "context-destroy";
    if (tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    pool[0] = pool[1] = context = 0;
    tu_puts("TU U18 BASE CHECK reset suffix, retained DMA, stale destroy\n");
    result = 0;
done:
    if (stale_context)
        tu_context_put(stale_context);
    if (held_context)
        tu_context_put(held_context);
    if (transfer.submitted) {
        if (!transfer.quiet)
            (void)tu_bo_transfer_wait(&transfer);
        if (!transfer.quiet)
            panic("tutorial U18 reset DMA backing not quiet");
        tu_bo_transfer_end(&transfer);
    }
    if (page.cpu_addr)
        dma_free_pages(&page);
    if (result) {
        tu_puts("TU U18 BASE RESET phase=");
        tu_puts(phase);
        tu_puts("\n");
        tu_puts("TU U18 BASE RESET CHECK FAIL\n");
    }
    return result;
}

int tu_test_free_base(void)
{
    for (u32 device = 0; device < tu_device_count; ++device)
        if (tu_free_base_card(device) || tu_free_cancel_prefix_card(device) ||
            tu_free_reset_suffix_card(device))
            return -1;
    return 0;
}
