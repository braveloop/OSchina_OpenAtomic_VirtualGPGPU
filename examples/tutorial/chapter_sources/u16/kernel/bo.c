#include "bo.h"
#include "usercopy.h"

struct TuBo {
    u32 slot_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 references;
    u64 arena_offset;
    u64 bytes;
    TuContext *context;
    DmaBuffer held_page;
    bool active;
    bool quarantined;
};

static TuBo tu_bos[TU_BO_CAPACITY];
static TuVram tu_bo_arenas[TU_CARD_COUNT];
static TuRing tu_bo_rings[TU_CARD_COUNT];
static bool tu_bo_ready;

static TuBo *tu_bo_owned(TuTask *owner, TuContext *context, u64 handle)
{
    u32 lower = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuBo *bo;

    if (!owner || !context || !lower || lower > TU_BO_CAPACITY ||
        !generation)
        return NULL;
    bo = &tu_bos[lower - 1U];
    if (!bo->active || bo->slot_generation != generation ||
        bo->owner_slot != owner->slot ||
        bo->owner_generation != owner->generation ||
        bo->context != context)
        return NULL;
    return bo;
}

int tu_bo_init(void)
{
    if (tu_bo_ready)
        return TU_UAPI_OK;
    if (!tu_device_count || tu_device_count > TU_CARD_COUNT)
        return TU_UAPI_NOT_READY;
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (tu_vram_init(&tu_bo_arenas[card],
                         TU_VRAM_SIZE - TU_BO_RESERVED_BYTES) != 0 ||
            tu_ring_init(&tu_bo_rings[card], &tu_devices[card],
                         TU_RING_OFFSET, TU_RING_ENTRIES) != 0)
            return TU_UAPI_EXECUTION;
    }
    tu_bo_ready = true;
    return TU_UAPI_OK;
}

static int tu_bo_zero(TuBo *bo, u32 card)
{
    DmaBuffer page = {0};
    u64 done = 0;

    if (dma_alloc_pages(0, &page) != 0)
        return TU_UAPI_NO_MEMORY;
    memset(page.cpu_addr, 0, TU_DMA_PAGE_BYTES);
    while (done < bo->bytes) {
        u32 bytes = bo->bytes - done < TU_DMA_PAGE_BYTES ?
                    (u32)(bo->bytes - done) : TU_DMA_PAGE_BYTES;

        if (tu_dma_transfer(&tu_bo_rings[card], page.phys_addr,
                            TU_BO_RESERVED_BYTES + bo->arena_offset + done,
                            bytes, false) != 0) {
            if (tu_ring_init(&tu_bo_rings[card], &tu_devices[card],
                             TU_RING_OFFSET, TU_RING_ENTRIES) != 0) {
                bo->held_page = page;
                bo->quarantined = true;
                tu_puts("TU BO CLEANUP FAIL: DMA page retained\n");
                return TU_UAPI_EXECUTION;
            }
            dma_free_pages(&page);
            return TU_UAPI_EXECUTION;
        }
        done += bytes;
    }
    dma_free_pages(&page);
    return TU_UAPI_OK;
}

int tu_bo_create(TuTask *owner, u64 context_handle, u64 bytes, u64 *handle)
{
    TuContext *context;
    TuBo *bo = NULL;
    u32 device;
    u64 arena_offset;
    int status;

    if (!owner || !handle || !bytes ||
        (bytes & (TU_BO_GRANULARITY - 1U)) ||
        bytes > TU_VRAM_SIZE - TU_BO_RESERVED_BYTES)
        return TU_UAPI_INVALID;
    if (!tu_bo_ready)
        return TU_UAPI_NOT_READY;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    device = tu_context_device(context);
    for (u32 slot = 0; slot < TU_BO_CAPACITY; ++slot) {
        if (!tu_bos[slot].active && !tu_bos[slot].quarantined &&
            tu_bos[slot].slot_generation != ~0U) {
            bo = &tu_bos[slot];
            break;
        }
    }
    if (!bo || tu_vram_alloc(&tu_bo_arenas[device], bytes,
                             TU_BO_GRANULARITY, &arena_offset) != 0) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    bo->arena_offset = arena_offset;
    bo->bytes = bytes;
    bo->owner_slot = owner->slot;
    bo->owner_generation = owner->generation;
    bo->context = context;
    bo->device = device;
    status = tu_bo_zero(bo, device);
    if (status != TU_UAPI_OK) {
        if (!bo->quarantined) {
            tu_vram_free(&tu_bo_arenas[device], arena_offset, bytes);
            tu_context_put(context);
            bo->context = NULL;
        }
        return status;
    }
    ++bo->slot_generation;
    /* The live BO retains the Context reference acquired before zeroing. */
    bo->references = 0;
    bo->active = true;
    *handle = ((u64)bo->slot_generation << 32) |
              (u32)(bo - tu_bos + 1U);
    return TU_UAPI_OK;
}

int tu_bo_destroy(TuTask *owner, u64 context_handle, u64 handle)
{
    TuContext *context;
    TuBo *bo;
    int status = tu_context_resolve(owner, context_handle, &context);

    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->references || bo->quarantined)
        return TU_UAPI_BUSY;
    if (tu_vram_free(&tu_bo_arenas[bo->device], bo->arena_offset,
                     bo->bytes) != 0)
        return TU_UAPI_EXECUTION;
    bo->active = false;
    tu_context_put(bo->context);
    bo->context = NULL;
    return TU_UAPI_OK;
}

int tu_bo_transfer_begin(TuTask *owner, u64 context_handle, u64 handle,
                         u64 offset, u64 guest_phys, u32 bytes,
                         bool from_vram, TuBoTransfer *transfer)
{
    TuContext *context;
    TuBo *bo;
    GPGPUCommand command = {0};
    u64 seqno;
    int status;

    if (!transfer || !bytes || bytes > TU_DMA_PAGE_BYTES ||
        guest_phys < KERNBASE || guest_phys >= PHYSTOP ||
        bytes > PHYSTOP - guest_phys ||
        bytes > TU_DMA_PAGE_BYTES - (guest_phys & (TU_DMA_PAGE_BYTES - 1U)))
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    if (bo->quarantined) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    if (offset > bo->bytes || bytes > bo->bytes - offset) {
        tu_context_put(context);
        return TU_UAPI_INVALID;
    }
    if (bo->references == ~0U) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    ++bo->references;
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = guest_phys;
    command.kernel_args = TU_BO_RESERVED_BYTES + bo->arena_offset + offset;
    command.grid_dim[0] = bytes;
    command.flags = from_vram ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0U;
    status = tu_ring_submit(&tu_bo_rings[bo->device], &command, &seqno);
    tu_context_put(context);
    if (status != 0) {
        --bo->references;
        return TU_UAPI_EXECUTION;
    }
    *transfer = (TuBoTransfer){bo, &tu_bo_rings[bo->device], seqno,
                               true, false};
    return TU_UAPI_OK;
}

int tu_bo_transfer_wait(TuBoTransfer *transfer)
{
    if (!transfer || !transfer->submitted || !transfer->bo)
        return TU_UAPI_INVALID;
    if (tu_ring_wait(transfer->ring, transfer->seqno) == 0) {
        transfer->quiet = true;
        return TU_UAPI_OK;
    }
    if (tu_ring_init(transfer->ring, transfer->ring->card,
                     transfer->ring->offset,
                     transfer->ring->entries) == 0)
        transfer->quiet = true;
    return TU_UAPI_EXECUTION;
}

void tu_bo_transfer_end(TuBoTransfer *transfer)
{
    if (!transfer || !transfer->submitted || !transfer->quiet ||
        !transfer->bo || !transfer->bo->references)
        panic("tutorial BO transfer not quiet");
    --transfer->bo->references;
    transfer->submitted = false;
    transfer->bo = NULL;
}

int tu_bo_copy_user(TuTask *owner, u64 context_handle, u64 handle,
                    u64 offset, u64 user_va, u64 bytes, u32 direction)
{
    TuContext *context;
    TuBo *bo;
    u64 done = 0;
    int status;

    if (!owner || !bytes || (direction != TU_BO_COPY_H2D &&
                             direction != TU_BO_COPY_D2H))
        return TU_UAPI_INVALID;
    if (user_va > ~0ULL - bytes)
        return TU_UAPI_FAULT;
    if (tu_user_access(&owner->user_table, user_va, bytes,
                       direction == TU_BO_COPY_H2D ? PTE_R : PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    if (offset > bo->bytes || bytes > bo->bytes - offset) {
        tu_context_put(context);
        return TU_UAPI_INVALID;
    }
    tu_context_put(context);
    while (done < bytes) {
        DmaBuffer page = {0};
        TuBoTransfer transfer = {0};
        u32 chunk = bytes - done < TU_DMA_PAGE_BYTES ?
                    (u32)(bytes - done) : TU_DMA_PAGE_BYTES;

        if (dma_alloc_pages(0, &page) != 0)
            return TU_UAPI_NO_MEMORY;
        if (direction == TU_BO_COPY_H2D &&
            tu_copy_from_user(&owner->user_table, page.cpu_addr,
                              user_va + done, chunk) != 0) {
            dma_free_pages(&page);
            return TU_UAPI_FAULT;
        }
        status = tu_bo_transfer_begin(owner, context_handle, handle,
                                      offset + done, page.phys_addr, chunk,
                                      direction == TU_BO_COPY_D2H,
                                      &transfer);
        if (status != TU_UAPI_OK) {
            dma_free_pages(&page);
            return status;
        }
        status = tu_bo_transfer_wait(&transfer);
        if (!transfer.quiet) {
            transfer.bo->held_page = page;
            transfer.bo->quarantined = true;
            tu_puts("TU BO CLEANUP FAIL: DMA page retained\n");
            return TU_UAPI_EXECUTION;
        }
        if (status == TU_UAPI_OK && direction == TU_BO_COPY_D2H &&
            tu_copy_to_user(&owner->user_table, user_va + done,
                            page.cpu_addr, chunk) != 0)
            status = TU_UAPI_FAULT;
        tu_bo_transfer_end(&transfer);
        dma_free_pages(&page);
        if (status != TU_UAPI_OK)
            return status;
        done += chunk;
    }
    return TU_UAPI_OK;
}

int tu_bo_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 slot = 0; slot < TU_BO_CAPACITY; ++slot) {
        TuBo *bo = &tu_bos[slot];

        if ((!bo->active && !bo->quarantined) ||
            bo->owner_slot != owner->slot ||
            bo->owner_generation != owner->generation)
            continue;
        if (bo->references || bo->quarantined ||
            tu_vram_free(&tu_bo_arenas[bo->device], bo->arena_offset,
                         bo->bytes) != 0)
            return TU_UAPI_EXECUTION;
        bo->active = false;
        tu_context_put(bo->context);
        bo->context = NULL;
    }
    return TU_UAPI_OK;
}

u64 tu_bo_free_bytes(u32 device)
{
    u64 free = 0;
    TuVram *arena;

    if (!tu_bo_ready || device >= tu_device_count)
        return ~(u64)0;
    arena = &tu_bo_arenas[device];
    for (u32 i = 0; i < arena->free_count; ++i)
        free += arena->free_extents[i].size;
    return free;
}

int tu_bo_backing_alloc(u32 device, u64 bytes, u64 *vram_offset)
{
    u64 relative;

    if (!tu_bo_ready || device >= tu_device_count || !vram_offset ||
        !bytes || (bytes & (TU_BO_GRANULARITY - 1U)))
        return TU_UAPI_INVALID;
    if (tu_vram_alloc(&tu_bo_arenas[device], bytes, TU_BO_GRANULARITY,
                      &relative) != 0)
        return TU_UAPI_NO_MEMORY;
    *vram_offset = TU_BO_RESERVED_BYTES + relative;
    return TU_UAPI_OK;
}

int tu_bo_backing_free(u32 device, u64 vram_offset, u64 bytes)
{
    if (!tu_bo_ready || device >= tu_device_count ||
        vram_offset < TU_BO_RESERVED_BYTES || !bytes ||
        (bytes & (TU_BO_GRANULARITY - 1U)))
        return TU_UAPI_INVALID;
    return tu_vram_free(&tu_bo_arenas[device],
                        vram_offset - TU_BO_RESERVED_BYTES,
                        bytes) == 0 ? TU_UAPI_OK : TU_UAPI_EXECUTION;
}

TuRing *tu_bo_device_ring(u32 device)
{
    return tu_bo_ready && device < tu_device_count ?
           &tu_bo_rings[device] : NULL;
}

int tu_bo_map_acquire(TuTask *owner, u64 context_handle, u64 handle,
                      u64 offset, u64 bytes, TuBo **token,
                      u64 *vram_offset)
{
    TuContext *context;
    TuBo *bo;
    int status;

    if (!token || !vram_offset || !bytes ||
        (offset & (TU_BO_GRANULARITY - 1U)) ||
        (bytes & (TU_BO_GRANULARITY - 1U)))
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    if (bo->quarantined || bo->references == ~0U) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    if (offset > bo->bytes || bytes > bo->bytes - offset) {
        tu_context_put(context);
        return TU_UAPI_INVALID;
    }
    ++bo->references;
    *vram_offset = TU_BO_RESERVED_BYTES + bo->arena_offset + offset;
    *token = bo;
    tu_context_put(context);
    return TU_UAPI_OK;
}

void tu_bo_map_release(TuBo *token)
{
    if (!token || !token->active || !token->references)
        panic("tutorial BO mapping reference underflow");
    --token->references;
}
