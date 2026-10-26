#include "bo.h"
#include "usercopy.h"
#if TU_HAS_UNIT_26 || TU_HAS_UNIT_17
#include "gpu_vm.h"
#endif
#if TU_HAS_UNIT_29
#include "module.h"
#include <rvos/mmio.h>
#endif
#if TU_HAS_UNIT_30
#include "stream.h"
#endif

struct TuBo {
    u32 slot_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 references;
#if TU_HAS_UNIT_17
    u32 transfer_refs;
#endif
#if TU_HAS_UNIT_17
    u32 role;
#endif
#if TU_HAS_UNIT_17
    TuPool *pool;
#endif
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

static int tu_bo_zero(TuBo *bo, u32 card, bool recover)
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
            if (!recover ||
#if TU_HAS_UNIT_35
                tu_ring_recover(&tu_bo_rings[card]) != 0) {
#else
                tu_ring_init(&tu_bo_rings[card], &tu_devices[card],
                             TU_RING_OFFSET, TU_RING_ENTRIES) != 0) {
#endif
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

static int tu_bo_create_inner(TuTask *owner, u64 context_handle,
                               u64 bytes, u64 *handle, bool recover,
                               void *pool_token)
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
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_external_busy(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    device = tu_context_device(context);
#if TU_HAS_UNIT_30
    if (tu_stream_device_busy(device)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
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
#if TU_HAS_UNIT_17
    bo->pool = pool_token; /* Set before zeroing can retain this BO. */
#else
    (void)pool_token;
#endif
    status = tu_bo_zero(bo, device, recover);
    if (status != TU_UAPI_OK) {
        if (!bo->quarantined) {
            tu_vram_free(&tu_bo_arenas[device], arena_offset, bytes);
            tu_context_put(context);
            bo->context = NULL;
#if TU_HAS_UNIT_17
            bo->pool = NULL;
#endif
        }
        return status;
    }
    ++bo->slot_generation;
    /* The live BO retains the Context reference acquired before zeroing. */
    bo->references = 0;
#if TU_HAS_UNIT_17
    bo->transfer_refs = 0;
#endif
#if TU_HAS_UNIT_17
    bo->role = TU_BO_ROLE_PUBLIC;
    if (pool_token)
        bo->role = TU_BO_ROLE_POOL;
#endif
    bo->active = true;
    *handle = ((u64)bo->slot_generation << 32) |
              (u32)(bo - tu_bos + 1U);
    return TU_UAPI_OK;
}

int tu_bo_create(TuTask *owner, u64 context_handle, u64 bytes, u64 *handle)
{
    return tu_bo_create_inner(owner, context_handle, bytes, handle, true,
                               NULL);
}
#if TU_HAS_UNIT_53
int tu_bo_rebase_idle_card(u32 device)
{
    if (!tu_bo_ready || device >= tu_device_count)
        return -1;
    return tu_ring_rebase_if_idle(&tu_bo_rings[device]);
}
#endif

#if TU_HAS_UNIT_29
int tu_bo_module_create(TuTask *owner, u64 context_handle, u64 bytes,
                        u64 *handle)
{
    return tu_bo_create_inner(owner, context_handle, bytes, handle, false,
                               NULL);
}
#endif

#if TU_HAS_UNIT_17
int tu_bo_pool_create(TuTask *owner, u64 context_handle, u64 bytes,
                       TuPool *pool, u64 *handle)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_bo_create_inner(owner, context_handle, bytes, handle, false,
                               pool);
}
#endif

static int tu_bo_destroy_inner(TuTask *owner, u64 context_handle,
                                u64 handle, u32 role, void *pool_token)
{
    TuContext *context;
    TuBo *bo;
    int status = tu_context_resolve(owner, context_handle, &context);

    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
#if TU_HAS_UNIT_29
    if (bo->role != role)
        return TU_UAPI_BUSY;
#else
    (void)role;
#endif
#if TU_HAS_UNIT_17
    if (bo->pool != pool_token)
        return TU_UAPI_BUSY;
#else
    (void)pool_token;
#endif
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_external_busy(context))
        return TU_UAPI_BUSY;
#endif
    if (bo->references || bo->quarantined)
        return TU_UAPI_BUSY;
    if (tu_vram_free(&tu_bo_arenas[bo->device], bo->arena_offset,
                     bo->bytes) != 0)
        return TU_UAPI_EXECUTION;
    bo->active = false;
    tu_context_put(bo->context);
    bo->context = NULL;
#if TU_HAS_UNIT_17
    bo->pool = NULL;
#endif
    return TU_UAPI_OK;
}

int tu_bo_destroy(TuTask *owner, u64 context_handle, u64 handle)
{
    return tu_bo_destroy_inner(owner, context_handle, handle,
                                TU_BO_ROLE_PUBLIC, NULL);
}

#if TU_HAS_UNIT_17
int tu_bo_pool_destroy(TuTask *owner, u64 context_handle, u64 handle,
                        TuPool *pool)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_bo_destroy_inner(owner, context_handle, handle,
                                TU_BO_ROLE_POOL, pool);
}

int tu_bo_pool_quiet(TuTask *owner, TuContext *context, u64 handle,
                      TuPool *pool)
{
    TuBo *bo = tu_bo_owned(owner, context, handle);

    if (!pool || !bo)
        return TU_UAPI_STALE;
    if (bo->pool != pool || bo->role != TU_BO_ROLE_POOL)
        return TU_UAPI_BUSY;
    return bo->quarantined ? TU_UAPI_EXECUTION :
           bo->transfer_refs ? TU_UAPI_BUSY : TU_UAPI_OK;
}

bool tu_bo_pool_retained(const TuPool *pool)
{
    if (!pool)
        return false;
    for (u32 i = 0; i < TU_BO_CAPACITY; ++i) {
        const TuBo *bo = &tu_bos[i];

        if (bo->pool == pool &&
            (bo->active || bo->quarantined || bo->held_page.cpu_addr))
            return true;
    }
    return false;
}
#endif

static int tu_bo_submit_dma(TuBo *bo, u64 offset, u64 guest_phys,
                            u32 bytes, bool from_vram, u64 *seqno)
{
    GPGPUCommand command = {0};

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = guest_phys;
    command.kernel_args = TU_BO_RESERVED_BYTES + bo->arena_offset + offset;
    command.grid_dim[0] = bytes;
    command.flags = from_vram ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0U;
    return tu_ring_submit(&tu_bo_rings[bo->device], &command, seqno) == 0 ?
           TU_UAPI_OK : TU_UAPI_EXECUTION;
}

#if TU_HAS_UNIT_36
static int tu_bo_submit_dma_engine(TuBo *bo, u64 offset, u64 guest_phys,
                                    u32 bytes, bool from_vram,
                                    TuEngineTicket *ticket)
{
    GPGPUCommand command = {0};
    int status;

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = guest_phys;
    command.kernel_args = TU_BO_RESERVED_BYTES + bo->arena_offset + offset;
    command.grid_dim[0] = bytes;
    command.flags = from_vram ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0U;
    status = tu_ring_submit_engine(&tu_bo_rings[bo->device], &command, ticket);
    return status == TU_UAPI_OK || status == TU_UAPI_BUSY ?
           status : TU_UAPI_EXECUTION;
}
#endif

#if TU_HAS_UNIT_33
static int tu_bo_dma_span_check(TuBo *bo, u64 offset, u64 bytes)
{
    if (bo->quarantined)
        return TU_UAPI_BUSY;
    if (offset > bo->bytes || bytes > bo->bytes - offset)
        return TU_UAPI_INVALID;
    return TU_UAPI_OK;
}

static int tu_bo_dma_ref_get(TuBo *bo)
{
    if (bo->references == ~0U || bo->transfer_refs == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++bo->references;
    ++bo->transfer_refs;
    return TU_UAPI_OK;
}
#endif

static int tu_bo_transfer_begin_inner(TuTask *owner, u64 context_handle,
                                       u64 handle, u64 offset,
                                       u64 guest_phys, u32 bytes,
                                       bool from_vram,
                                       TuBoTransfer *transfer,
                                       bool module_params)
{
    TuContext *context;
    TuBo *bo;
    u64 seqno;
#if TU_HAS_UNIT_36
    TuEngineTicket engine_ticket = {0};
#endif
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
#if TU_HAS_UNIT_29 || TU_HAS_UNIT_17
    if ((bo->role != (module_params ? TU_BO_ROLE_MODULE_PARAMS :
                                      TU_BO_ROLE_PUBLIC)
#if TU_HAS_UNIT_17
         && (module_params || bo->role != TU_BO_ROLE_POOL)
#endif
         ) ||
        (module_params && !tu_gpu_vm_external_busy(context))) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#else
    (void)module_params;
#endif
#if TU_HAS_UNIT_17
    if (bo->role == TU_BO_ROLE_POOL) {
        status = tu_pool_span_check(bo->pool, context, offset, bytes);
        if (status != TU_UAPI_OK) {
            tu_context_put(context);
            return status;
        }
    }
#endif
#if TU_HAS_UNIT_26
    if (!module_params && tu_gpu_vm_external_busy(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
#if TU_HAS_UNIT_33
    status = tu_bo_dma_span_check(bo, offset, bytes);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
#else
    if (bo->quarantined) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    if (offset > bo->bytes || bytes > bo->bytes - offset) {
        tu_context_put(context);
        return TU_UAPI_INVALID;
    }
#endif
#if TU_HAS_UNIT_30
    if (!module_params && tu_stream_device_busy(bo->device)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
#if TU_HAS_UNIT_33
    status = tu_bo_dma_ref_get(bo);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
#else
    if (bo->references == ~0U
#if TU_HAS_UNIT_17
        || bo->transfer_refs == ~0U
#endif
        ) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    ++bo->references;
#if TU_HAS_UNIT_17
    ++bo->transfer_refs;
#endif
#endif
#if TU_HAS_UNIT_36
    if (module_params) {
        status = tu_bo_submit_dma_engine(bo, offset, guest_phys, bytes,
                                         from_vram, &engine_ticket);
        seqno = engine_ticket.global_seq;
    } else
#endif
        status = tu_bo_submit_dma(bo, offset, guest_phys, bytes, from_vram,
                                  &seqno);
    tu_context_put(context);
    if (status != TU_UAPI_OK) {
        --bo->references;
#if TU_HAS_UNIT_17
        --bo->transfer_refs;
#endif
#if TU_HAS_UNIT_36
        return status == TU_UAPI_BUSY ? TU_UAPI_BUSY : TU_UAPI_EXECUTION;
#else
        return TU_UAPI_EXECUTION;
#endif
    }
    *transfer = (TuBoTransfer){.bo = bo,
                               .ring = &tu_bo_rings[bo->device],
                               .seqno = seqno,
                               .submitted = true};
#if TU_HAS_UNIT_36
    if (module_params) {
        transfer->engine_ticket = engine_ticket;
    }
#endif
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_33
static int tu_bo_copy_lease_get(TuBo *bo, u64 offset, u64 bytes,
                                TuBoCopyLease *lease)
{
    int status = tu_bo_dma_span_check(bo, offset, bytes);

    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_dma_ref_get(bo);
    if (status != TU_UAPI_OK)
        return status;
    *lease = (TuBoCopyLease){bo, &tu_bo_rings[bo->device], offset,
                             bytes, true};
    return TU_UAPI_OK;
}

int tu_bo_copy_acquire(TuTask *owner, TuContext *context, u64 handle,
                       u64 offset, u64 bytes, TuBoCopyLease *lease)
{
    TuBo *bo;
#if TU_HAS_UNIT_17
    int status;
#endif

    if (!owner || !context || !lease || !bytes)
        return TU_UAPI_INVALID;
    *lease = (TuBoCopyLease){0};
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->role != TU_BO_ROLE_PUBLIC
#if TU_HAS_UNIT_17
        && bo->role != TU_BO_ROLE_POOL
#endif
        )
        return TU_UAPI_BUSY;
#if TU_HAS_UNIT_17
    if (bo->role == TU_BO_ROLE_POOL) {
        status = tu_pool_span_check(bo->pool, context, offset, bytes);
        if (status != TU_UAPI_OK)
            return status;
    }
#endif
    return tu_bo_copy_lease_get(bo, offset, bytes, lease);
}

#if TU_HAS_UNIT_38
int tu_bo_graph_copy_acquire(TuTask *owner, TuContext *context,
                              u64 handle, u64 offset, u64 bytes,
                              TuBoCopyLease *lease)
{
    TuBo *bo;

    if (!owner || !context || !lease || !bytes)
        return TU_UAPI_INVALID;
    *lease = (TuBoCopyLease){0};
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->role != TU_BO_ROLE_PUBLIC)
        return TU_UAPI_NOT_SUPPORTED;
    return tu_bo_copy_lease_get(bo, offset, bytes, lease);
}

u64 tu_bo_graph_copy_physical(const TuBoCopyLease *lease,
                              u64 relative_offset)
{
    if (!lease || !lease->active || !lease->bo ||
        relative_offset >= lease->bytes)
        return 0;
    return TU_BO_RESERVED_BYTES + lease->bo->arena_offset +
           lease->offset + relative_offset;
}
#endif

#if TU_HAS_UNIT_35
int tu_bo_copy_acquire_mapped(TuTask *owner, TuContext *context, TuBo *bo,
                              u64 physical, u64 bytes, TuBoCopyLease *lease)
{
    u64 base;
#if TU_HAS_UNIT_17
    int status;
#endif

    if (!owner || !context || !bo || !lease || !bytes)
        return TU_UAPI_INVALID;
    *lease = (TuBoCopyLease){0};
    if (!bo->active || bo->context != context ||
        bo->owner_slot != owner->slot ||
        bo->owner_generation != owner->generation)
        return TU_UAPI_STALE;
    base = TU_BO_RESERVED_BYTES + bo->arena_offset;
    if (physical < base || physical - base > bo->bytes ||
        bytes > bo->bytes - (physical - base))
        return TU_UAPI_INVALID;
    if (bo->role != TU_BO_ROLE_PUBLIC
#if TU_HAS_UNIT_17
        && bo->role != TU_BO_ROLE_POOL
#endif
        )
        return TU_UAPI_BUSY;
#if TU_HAS_UNIT_17
    if (bo->role == TU_BO_ROLE_POOL) {
        status = tu_pool_span_check(bo->pool, context,
                                     physical - base, bytes);
        if (status != TU_UAPI_OK)
            return status;
    }
#endif
    return tu_bo_copy_lease_get(bo, physical - base, bytes, lease);
}

int tu_bo_copy_submit_d2d(TuBoCopyLease *source, TuBoCopyLease *destination,
                            u64 source_va, u64 destination_va, u32 bytes,
                            u32 context_slot, TuBoTransfer *transfer)
{
    GPGPUCommand command = {0};
    u64 seqno;
#if TU_HAS_UNIT_36
    TuEngineTicket ticket = {0};
    int status;
#endif

    if (!source || !destination || !source->active ||
        !destination->active || !source->bo || !destination->bo ||
        source->ring != destination->ring || !transfer || !bytes ||
        bytes > TU_DMA_PAGE_BYTES || context_slot >= TU_VM_MAX_CONTEXTS ||
        source_va < TU_GPUVA_FIRST || destination_va < TU_GPUVA_FIRST ||
        source_va >= TU_GPUVA_LIMIT || destination_va >= TU_GPUVA_LIMIT ||
        bytes > TU_GPUVA_LIMIT - source_va ||
        bytes > TU_GPUVA_LIMIT - destination_va)
        return TU_UAPI_INVALID;
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_D2D;
    command.kernel_addr = source_va;
    command.kernel_args = destination_va;
    command.grid_dim[0] = bytes;
    command.flags = GPGPU_CMD_FLAG_VM | context_slot;
#if TU_HAS_UNIT_36
    status = tu_ring_submit_engine(source->ring, &command, &ticket);
    if (status != TU_UAPI_OK)
        return status == TU_UAPI_BUSY ? status : TU_UAPI_EXECUTION;
    seqno = ticket.global_seq;
#else
    if (tu_ring_submit(source->ring, &command, &seqno) != 0)
        return TU_UAPI_EXECUTION;
#endif
    *transfer = (TuBoTransfer){.bo = destination->bo,
                               .ring = source->ring,
                               .seqno = seqno,
                               .submitted = true};
#if TU_HAS_UNIT_36
    transfer->engine_ticket = ticket;
#endif
    return TU_UAPI_OK;
}
#endif

int tu_bo_copy_submit(TuBoCopyLease *lease, u64 relative_offset,
                      u64 guest_phys, u32 bytes, bool from_vram,
                      TuBoTransfer *transfer)
{
    u64 seqno;
    int status;
#if TU_HAS_UNIT_36
    TuEngineTicket ticket = {0};
#endif

    if (!lease || !lease->active || !lease->bo || !transfer || !bytes ||
        bytes > TU_DMA_PAGE_BYTES || relative_offset > lease->bytes ||
        bytes > lease->bytes - relative_offset ||
        guest_phys < KERNBASE || guest_phys >= PHYSTOP ||
        bytes > PHYSTOP - guest_phys ||
        bytes > TU_DMA_PAGE_BYTES - (guest_phys & (TU_DMA_PAGE_BYTES - 1U)))
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_36
    status = tu_bo_submit_dma_engine(lease->bo,
                                     lease->offset + relative_offset,
                                     guest_phys, bytes, from_vram, &ticket);
    seqno = ticket.global_seq;
#else
    status = tu_bo_submit_dma(lease->bo, lease->offset + relative_offset,
                              guest_phys, bytes, from_vram, &seqno);
#endif
    if (status != TU_UAPI_OK)
        return status;
    *transfer = (TuBoTransfer){.bo = lease->bo,
                               .ring = lease->ring,
                               .seqno = seqno,
                               .submitted = true};
#if TU_HAS_UNIT_36
    transfer->engine_ticket = ticket;
#endif
    return TU_UAPI_OK;
}

void tu_bo_copy_release(TuBoCopyLease *lease)
{
    if (!lease || !lease->active || !lease->bo ||
        !lease->bo->references || !lease->bo->transfer_refs)
        panic("tutorial BO Copy lease underflow");
    --lease->bo->references;
    --lease->bo->transfer_refs;
    *lease = (TuBoCopyLease){0};
}
#endif

int tu_bo_transfer_begin(TuTask *owner, u64 context_handle, u64 handle,
                         u64 offset, u64 guest_phys, u32 bytes,
                         bool from_vram, TuBoTransfer *transfer)
{
    return tu_bo_transfer_begin_inner(owner, context_handle, handle,
                                       offset, guest_phys, bytes, from_vram,
                                       transfer, false);
}

int tu_bo_transfer_wait(TuBoTransfer *transfer)
{
    if (!transfer || !transfer->submitted || !transfer->bo)
        return TU_UAPI_INVALID;
    if (tu_ring_wait(transfer->ring, transfer->seqno) == 0) {
        transfer->quiet = true;
        return TU_UAPI_OK;
    }
#if TU_HAS_UNIT_35
    if (tu_ring_recover(transfer->ring) == 0)
#else
    if (tu_ring_init(transfer->ring, transfer->ring->card,
                     transfer->ring->offset,
                     transfer->ring->entries) == 0)
#endif
        transfer->quiet = true;
    return TU_UAPI_EXECUTION;
}

void tu_bo_transfer_end(TuBoTransfer *transfer)
{
    if (!transfer || !transfer->submitted || !transfer->quiet ||
        !transfer->bo || !transfer->bo->references
#if TU_HAS_UNIT_17
        || !transfer->bo->transfer_refs
#endif
        )
        panic("tutorial BO transfer not quiet");
    --transfer->bo->references;
#if TU_HAS_UNIT_17
    --transfer->bo->transfer_refs;
#endif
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
#if TU_HAS_UNIT_29
    if (bo->role != TU_BO_ROLE_PUBLIC
#if TU_HAS_UNIT_17
        && bo->role != TU_BO_ROLE_POOL
#endif
        ) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
#if TU_HAS_UNIT_17
    if (bo->role == TU_BO_ROLE_POOL) {
        status = tu_pool_span_check(bo->pool, context, offset, bytes);
        if (status != TU_UAPI_OK) {
            tu_context_put(context);
            return status;
        }
    }
#endif
    if (offset > bo->bytes || bytes > bo->bytes - offset) {
        tu_context_put(context);
        return TU_UAPI_INVALID;
    }
#if TU_HAS_UNIT_18
    if (tu_pool_context_closing(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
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
#if TU_HAS_UNIT_17
        if (bo->pool)
            return TU_UAPI_EXECUTION;
#endif
#if TU_HAS_UNIT_26
        if (tu_gpu_vm_external_busy(bo->context))
            return TU_UAPI_EXECUTION;
#endif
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

#if TU_HAS_UNIT_28
int tu_bo_scope_preflight(TuContext *context)
{
    if (!context)
        return TU_UAPI_INVALID;
    for (u32 slot = 0; slot < TU_BO_CAPACITY; ++slot) {
        const TuBo *bo = &tu_bos[slot];

        if ((!bo->active && !bo->quarantined) || bo->context != context)
            continue;
#if TU_HAS_UNIT_17
        if (bo->pool) {
            if (bo->quarantined)
                return TU_UAPI_EXECUTION;
            continue; /* Pool preflight owns this private BO. */
        }
#endif
        if (bo->quarantined)
            return TU_UAPI_EXECUTION;
        if (bo->transfer_refs)
            return TU_UAPI_BUSY;
    }
    return TU_UAPI_OK;
}

int tu_bo_scope_drop(TuContext *context)
{
    if (!context)
        return TU_UAPI_INVALID;
    for (u32 slot = 0; slot < TU_BO_CAPACITY; ++slot) {
        TuBo *bo = &tu_bos[slot];

        if (!bo->active || bo->context != context)
            continue;
#if TU_HAS_UNIT_17
        if (bo->pool)
            return TU_UAPI_EXECUTION;
#endif
        if (bo->quarantined || bo->transfer_refs || bo->references)
            return TU_UAPI_EXECUTION;
        if (tu_vram_free(&tu_bo_arenas[bo->device], bo->arena_offset,
                         bo->bytes) != 0)
            return TU_UAPI_EXECUTION;
        bo->active = false;
        tu_context_put(bo->context);
        bo->context = NULL;
    }
    return TU_UAPI_OK;
}
#endif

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

#if TU_HAS_UNIT_16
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

static int tu_bo_map_acquire_inner(TuTask *owner, u64 context_handle,
                                   u64 handle, u64 offset, u64 bytes,
                                   TuBo **token, u64 *vram_offset,
                                   void *pool_token)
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
#if TU_HAS_UNIT_17
    if (bo->role != (pool_token ? TU_BO_ROLE_POOL : TU_BO_ROLE_PUBLIC)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#elif TU_HAS_UNIT_29
    if (bo->role != TU_BO_ROLE_PUBLIC) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
#if TU_HAS_UNIT_17
    if (bo->pool != pool_token) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#else
    (void)pool_token;
#endif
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

int tu_bo_map_acquire(TuTask *owner, u64 context_handle, u64 handle,
                      u64 offset, u64 bytes, TuBo **token,
                      u64 *vram_offset)
{
    return tu_bo_map_acquire_inner(owner, context_handle, handle, offset,
                                    bytes, token, vram_offset, NULL);
}

#if TU_HAS_UNIT_17
int tu_bo_pool_map_acquire(TuTask *owner, u64 context_handle, u64 handle,
                            u64 offset, u64 bytes, TuPool *pool,
                            TuBo **token, u64 *vram_offset)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_bo_map_acquire_inner(owner, context_handle, handle, offset,
                                    bytes, token, vram_offset, pool);
}
#endif

void tu_bo_map_release(TuBo *token)
{
    if (!token || !token->active || !token->references)
        panic("tutorial BO mapping reference underflow");
    --token->references;
}
#endif

#if TU_HAS_UNIT_29
int tu_bo_module_mark(TuTask *owner, u64 context_handle, u64 handle,
                      u32 role)
{
    TuContext *context;
    TuBo *bo;

    if (role != TU_BO_ROLE_MODULE_CODE &&
        role != TU_BO_ROLE_MODULE_PARAMS)
        return TU_UAPI_INVALID;
    if (tu_context_resolve(owner, context_handle, &context) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->role != TU_BO_ROLE_PUBLIC || bo->quarantined)
        return TU_UAPI_BUSY;
    bo->role = role;
    return TU_UAPI_OK;
}

int tu_bo_module_destroy(TuTask *owner, u64 context_handle, u64 handle,
                         u32 role)
{
    if (role != TU_BO_ROLE_MODULE_CODE &&
        role != TU_BO_ROLE_MODULE_PARAMS)
        return TU_UAPI_INVALID;
    return tu_bo_destroy_inner(owner, context_handle, handle, role, NULL);
}

#if TU_HAS_UNIT_39
int tu_bo_graph_mark(TuTask *owner, u64 context_handle, u64 handle)
{
    TuContext *context;
    TuBo *bo;

    if (tu_context_resolve(owner, context_handle, &context) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->role != TU_BO_ROLE_PUBLIC || bo->quarantined)
        return TU_UAPI_BUSY;
    bo->role = TU_BO_ROLE_GRAPH_PARAMS;
    return TU_UAPI_OK;
}

int tu_bo_graph_write(TuTask *owner, u64 context_handle, u64 handle,
                       u64 offset, const void *bytes, u32 size)
{
    TuContext *context;
    TuBo *bo;
    volatile u8 *destination;
    const u8 *source = bytes;
    u64 physical;

    if ((!bytes && size) || size > 65536U)
        return TU_UAPI_INVALID;
    if (tu_context_resolve(owner, context_handle, &context) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->role != TU_BO_ROLE_GRAPH_PARAMS || bo->quarantined ||
        offset > bo->bytes || size > bo->bytes - offset)
        return TU_UAPI_BUSY;
    physical = TU_BO_RESERVED_BYTES + bo->arena_offset + offset;
    if (physical > TU_MAPPED_VRAM_SIZE ||
        size > TU_MAPPED_VRAM_SIZE - physical)
        return TU_UAPI_NO_MEMORY;
    destination = (volatile u8 *)tu_devices[bo->device].bar[2].addr +
                  physical;
    for (u32 i = 0; i < size; ++i)
        destination[i] = source[i];
    mmio_release();
    return TU_UAPI_OK;
}

int tu_bo_graph_destroy(TuTask *owner, u64 context_handle, u64 handle)
{
    return tu_bo_destroy_inner(owner, context_handle, handle,
                                TU_BO_ROLE_GRAPH_PARAMS, NULL);
}
#endif

static int tu_bo_module_upload_inner(TuTask *owner, u64 context_handle,
                                      u64 handle, const void *bytes,
                                      u32 size, bool params, bool *quiet)
{
    u32 done = 0;

    if (!owner || (!bytes && size) || (params && !quiet) ||
        size > (params ? TU_MODULE_PARAMS_MAX : TU_MODULE_IMAGE_MAX) ||
        (params && !tu_module_upload_authorized(owner, context_handle,
                                                 handle, size)))
        return TU_UAPI_INVALID;
    if (quiet)
        *quiet = true; /* No submitted DMA exists yet. */
    if (!size)
        return TU_UAPI_OK;
    while (done < size) {
        TuBoTransfer transfer = {0};
        DmaBuffer page = {0};
        u32 chunk = size - done < TU_DMA_PAGE_BYTES ?
                    size - done : TU_DMA_PAGE_BYTES;
        int status;

        if (dma_alloc_pages(0, &page) != 0)
            return TU_UAPI_NO_MEMORY;
        memcpy(page.cpu_addr, (const u8 *)bytes + done, chunk);
        status = tu_bo_transfer_begin_inner(owner, context_handle, handle,
                                            done, page.phys_addr, chunk,
                                            false, &transfer, params);
        if (status != TU_UAPI_OK) {
            dma_free_pages(&page);
            return status;
        }
        status = tu_ring_wait(transfer.ring, transfer.seqno);
        if (status == 0) {
            transfer.quiet = true;
        } else {
            volatile u32 *regs = (volatile u32 *)
                tu_devices[transfer.bo->device].bar[0].addr;

            if (regs &&
                !(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
                  GPGPU_STATUS_BUSY) &&
                regs[GPGPU_REG_RING_HEAD / sizeof(u32)] ==
                    regs[GPGPU_REG_RING_TAIL / sizeof(u32)]) {
                mmio_acquire();
                transfer.quiet = true;
            }
        }
        if (!transfer.quiet) {
            if (quiet)
                *quiet = false;
            transfer.bo->held_page = page;
            transfer.bo->quarantined = true;
            return TU_UAPI_EXECUTION;
        }
        tu_bo_transfer_end(&transfer);
        dma_free_pages(&page);
        if (status != 0)
            return TU_UAPI_EXECUTION;
        done += chunk;
    }
    return TU_UAPI_OK;
}

int tu_bo_module_code_upload(TuTask *owner, u64 context_handle, u64 handle,
                             const void *bytes, u32 size)
{
    return tu_bo_module_upload_inner(owner, context_handle, handle,
                                      bytes, size, false, NULL);
}

int tu_bo_module_upload(TuTask *owner, u64 context_handle, u64 handle,
                        const void *bytes, u32 size, bool *quiet)
{
    return tu_bo_module_upload_inner(owner, context_handle, handle,
                                      bytes, size, true, quiet);
}

int tu_bo_owner_preflight(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_BO_CAPACITY; ++i)
        if (tu_bos[i].quarantined &&
            tu_bos[i].owner_slot == owner->slot &&
            tu_bos[i].owner_generation == owner->generation)
            return TU_UAPI_EXECUTION;
    return TU_UAPI_OK;
}
#endif

#if TU_HAS_UNIT_30
int tu_bo_module_stage_start(TuTask *owner, u64 context_handle,
                            u64 handle, const void *bytes, u32 size,
                            TuBoModuleStage *stage)
{
    int status;

    if (!stage || (!bytes && size) || size > TU_MODULE_PARAMS_MAX ||
        !tu_module_upload_authorized(owner, context_handle, handle, size))
        return TU_UAPI_INVALID;
    *stage = (TuBoModuleStage){0};
    if (!size)
        return TU_UAPI_OK;
    if (dma_alloc_pages(0, &stage->page) != 0)
        return TU_UAPI_NO_MEMORY;
    stage->allocated = true;
    memcpy(stage->page.cpu_addr, bytes, size);
#if TU_HAS_UNIT_36
    stage->owner = owner;
    stage->context_handle = context_handle;
    stage->bo_handle = handle;
    stage->bytes = size;
#endif
    status = tu_bo_transfer_begin_inner(owner, context_handle, handle, 0,
                                        stage->page.phys_addr, size, false,
                                        &stage->transfer, true);
#if TU_HAS_UNIT_36
    if (status == TU_UAPI_BUSY)
        return TU_UAPI_OK; /* Keep immutable bounce and retry publication. */
#endif
    if (status != TU_UAPI_OK) {
        dma_free_pages(&stage->page);
        *stage = (TuBoModuleStage){0};
    }
    return status;
}

int tu_bo_module_stage_poll(TuBoModuleStage *stage)
{
    int status;

    if (!stage)
        return TU_UAPI_INVALID;
    if (!stage->allocated)
        return TU_UAPI_OK;
#if TU_HAS_UNIT_36
    if (!stage->transfer.submitted) {
        status = tu_bo_transfer_begin_inner(stage->owner,
                    stage->context_handle, stage->bo_handle, 0,
                    stage->page.phys_addr, stage->bytes, false,
                    &stage->transfer, true);
        if (status == TU_UAPI_BUSY)
            return TU_UAPI_NOT_READY;
        if (status != TU_UAPI_OK) {
            dma_free_pages(&stage->page);
            *stage = (TuBoModuleStage){0};
            return status;
        }
    }
    status = tu_ring_poll_engine(stage->transfer.ring,
                                 &stage->transfer.engine_ticket);
#else
    status = tu_ring_poll(stage->transfer.ring, stage->transfer.seqno);
#endif
    if (status == TU_UAPI_NOT_READY)
        return status;
    if (status != TU_UAPI_OK && status != TU_UAPI_EXECUTION &&
        status != TU_UAPI_STALE)
        return TU_UAPI_NOT_READY; /* Unknown quiet retains page and BO ref. */
    stage->transfer.quiet = true;
    tu_bo_transfer_end(&stage->transfer);
    dma_free_pages(&stage->page);
    *stage = (TuBoModuleStage){0};
    return status;
}
#endif
