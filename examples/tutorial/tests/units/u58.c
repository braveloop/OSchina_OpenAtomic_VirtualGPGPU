#include "tu_contract.h"
#include "bo.h"

static int copy_reset(void)
{
    TuTask owner = {.slot = 0U, .generation = 0x5600U};
    TuBoTransfer transfer = {0};
    DmaBuffer page = {0};
    u64 context = 0, bo = 0, old_seq = 0;
    u32 peer_generation = 0;
    volatile u32 *peer = NULL;
    int result = -1;

    if (tu_device_count > 1U) {
        peer = (volatile u32 *)tu_devices[1].bar[0].addr;
        peer_generation = peer[GPGPU_REG_RESET_GENERATION / 4U];
    }
    if (tu_bo_rebase_idle_card(0U) ||
        tu_context_create(&owner, 0U, &context) != TU_UAPI_OK ||
        tu_bo_create(&owner, context, TU_BO_GRANULARITY, &bo) != TU_UAPI_OK ||
        dma_alloc_pages(0, &page) != 0)
        goto done;
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i)
        ((u8 *)page.cpu_addr)[i] = 0x3cU;
    if (tu_bo_transfer_begin(&owner, context, bo, 0U, page.phys_addr,
                             TU_DMA_PAGE_BYTES, false, &transfer) != TU_UAPI_OK ||
        tu_bo_transfer_wait(&transfer) != TU_UAPI_OK || !transfer.quiet)
        goto done;
    tu_bo_transfer_end(&transfer);
    memset(page.cpu_addr, 0xa5, TU_DMA_PAGE_BYTES);
    if (tu_bo_transfer_begin(&owner, context, bo, 0U, page.phys_addr,
                             TU_DMA_PAGE_BYTES, true, &transfer) != TU_UAPI_OK)
        goto done;
    old_seq = transfer.seqno;
    if (tu_ring_reset(transfer.ring) != 0 ||
        tu_bo_transfer_wait(&transfer) != TU_UAPI_EXECUTION ||
        !transfer.quiet ||
        tu_ring_wait(transfer.ring, old_seq) == 0 ||
        tu_ring_wait(transfer.ring, old_seq) == 0)
        goto done;
    tu_bo_transfer_end(&transfer);
    /* A reset may preserve a copied prefix.  It may not expose bytes from
     * any unrelated command, nor append to the prefix after quiet ACK. */
    bool poison_seen = false;
    for (u32 i = 0; i < TU_DMA_PAGE_BYTES; ++i) {
        u8 value = ((u8 *)page.cpu_addr)[i];
        if (value == 0xa5U)
            poison_seen = true;
        else if (poison_seen || value != 0x3cU)
            goto done;
    }
    if (peer && peer[GPGPU_REG_RESET_GENERATION / 4U] != peer_generation)
        goto done;
    if (tu_bo_destroy(&owner, context, bo) != TU_UAPI_OK ||
        tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    bo = context = 0;
    result = 0;
done:
    if (transfer.submitted && transfer.quiet)
        tu_bo_transfer_end(&transfer);
    if (bo)
        (void)tu_bo_destroy(&owner, context, bo);
    if (context)
        (void)tu_context_destroy(&owner, context);
    if (page.cpu_addr)
        dma_free_pages(&page);
    tu_task_release(&owner);
    return result;
}

/* Each existing probe owns its resources and proves a different reset edge.
 * Replaying them in one boot also tests that their retired handles and
 * generations cannot poison the next owner. */
int tu_test_unit58(void)
{
    if (tu_test_unit11() != 0) {
        tu_puts("TU U58 FAIL phase=running-simt\n");
        return -1;
    }
    if (copy_reset() != 0) {
        tu_puts("TU U58 FAIL phase=copy-terminal\n");
        return -1;
    }
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card))
            return -1;
    if (tu_test_unit44() != 0) {
        tu_puts("TU U58 FAIL phase=host-staged-abort\n");
        return -1;
    }
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card))
            return -1;
    if (tu_test_unit42() != 0) {
        tu_puts("TU U58 FAIL phase=queued-graph\n");
        return -1;
    }
    if (tu_test_unit56() != 0) {
        tu_puts("TU U58 FAIL phase=fast-reuse\n");
        return -1;
    }
    tu_puts("TU U58 CHECK simt=reset-observed copy=prefix-terminal host-staged=abort graph=queued fast=prepared-reset-replay fresh=pass\n");
    return 0;
}
