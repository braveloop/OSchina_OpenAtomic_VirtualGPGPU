#include "bo.h"

/* U14: fill in owner-bound backing, DMA lifetime and exact release. */
int tu_bo_init(void)
{
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_create(TuTask *owner, u64 context_handle, u64 bytes, u64 *handle)
{
    (void)owner; (void)context_handle; (void)bytes; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_destroy(TuTask *owner, u64 context_handle, u64 handle)
{
    (void)owner; (void)context_handle; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_transfer_begin(TuTask *owner, u64 context_handle, u64 handle,
                         u64 offset, u64 guest_phys, u32 bytes,
                         bool from_vram, TuBoTransfer *transfer)
{
    (void)owner; (void)context_handle; (void)handle; (void)offset;
    (void)guest_phys; (void)bytes; (void)from_vram; (void)transfer;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_transfer_wait(TuBoTransfer *transfer)
{
    (void)transfer;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_bo_transfer_end(TuBoTransfer *transfer)
{
    (void)transfer;
}

int tu_bo_copy_user(TuTask *owner, u64 context_handle, u64 handle,
                    u64 offset, u64 user_va, u64 bytes, u32 direction)
{
    (void)owner; (void)context_handle; (void)handle; (void)offset;
    (void)user_va; (void)bytes; (void)direction;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_drop_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}

u64 tu_bo_free_bytes(u32 device)
{
    (void)device;
    return ~(u64)0;
}

#if TU_UNIT >= 16
int tu_bo_backing_alloc(u32 device, u64 bytes, u64 *vram_offset)
{
    (void)device; (void)bytes; (void)vram_offset;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_backing_free(u32 device, u64 vram_offset, u64 bytes)
{
    (void)device; (void)vram_offset; (void)bytes;
    return TU_UAPI_NOT_SUPPORTED;
}

TuRing *tu_bo_device_ring(u32 device)
{
    (void)device;
    return NULL;
}

int tu_bo_map_acquire(TuTask *owner, u64 context_handle, u64 handle,
                      u64 offset, u64 bytes, TuBo **token,
                      u64 *vram_offset)
{
    (void)owner; (void)context_handle; (void)handle; (void)offset;
    (void)bytes; (void)token; (void)vram_offset;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_bo_map_release(TuBo *token)
{
    (void)token;
}
#endif

#if TU_UNIT >= 29
int tu_bo_module_create(TuTask *owner, u64 context_handle, u64 bytes,
                        u64 *handle)
{
    (void)owner; (void)context_handle; (void)bytes; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_module_mark(TuTask *owner, u64 context_handle, u64 handle,
                      u32 role)
{
    (void)owner; (void)context_handle; (void)handle; (void)role;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_module_destroy(TuTask *owner, u64 context_handle, u64 handle,
                         u32 role)
{
    (void)owner; (void)context_handle; (void)handle; (void)role;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_owner_preflight(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

#if TU_UNIT >= 33
int tu_bo_copy_acquire(TuTask *owner, TuContext *context, u64 handle,
                       u64 offset, u64 bytes, TuBoCopyLease *lease)
{
    (void)owner; (void)context; (void)handle; (void)offset;
    (void)bytes; (void)lease;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_copy_submit(TuBoCopyLease *lease, u64 relative_offset,
                      u64 guest_phys, u32 bytes, bool from_vram,
                      TuBoTransfer *transfer)
{
    (void)lease; (void)relative_offset; (void)guest_phys;
    (void)bytes; (void)from_vram; (void)transfer;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_bo_copy_release(TuBoCopyLease *lease)
{
    (void)lease;
}
#if TU_UNIT >= 35
int tu_bo_copy_acquire_mapped(TuTask *owner, TuContext *context, TuBo *bo,
                              u64 physical, u64 bytes, TuBoCopyLease *lease)
{
    (void)owner; (void)context; (void)bo; (void)physical;
    (void)bytes; (void)lease;
    return TU_UAPI_NOT_SUPPORTED; /* U35: retain the mapped BO separately. */
}

int tu_bo_copy_submit_d2d(TuBoCopyLease *source, TuBoCopyLease *destination,
                            u64 source_va, u64 destination_va, u32 bytes,
                            u32 context_slot, TuBoTransfer *transfer)
{
    (void)source; (void)destination; (void)source_va;
    (void)destination_va; (void)bytes; (void)context_slot; (void)transfer;
    return TU_UAPI_NOT_SUPPORTED; /* U35: publish a VM D2D descriptor. */
}
#endif
#endif

#if TU_UNIT >= 17
int tu_bo_pool_create(TuTask *owner, u64 context_handle, u64 bytes,
                       TuPool *pool, u64 *handle)
{
    (void)owner; (void)context_handle; (void)bytes;
    (void)pool; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_pool_destroy(TuTask *owner, u64 context_handle, u64 handle,
                        TuPool *pool)
{
    (void)owner; (void)context_handle; (void)handle; (void)pool;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_bo_pool_quiet(TuTask *owner, TuContext *context, u64 handle,
                      TuPool *pool)
{
    (void)owner; (void)context; (void)handle; (void)pool;
    return TU_UAPI_NOT_SUPPORTED;
}

bool tu_bo_pool_retained(const TuPool *pool)
{
    (void)pool;
    return false;
}

int tu_bo_pool_map_acquire(TuTask *owner, u64 context_handle, u64 handle,
                            u64 offset, u64 bytes, TuPool *pool,
                            TuBo **token, u64 *vram_offset)
{
    (void)owner; (void)context_handle; (void)handle;
    (void)offset; (void)bytes; (void)pool;
    (void)token; (void)vram_offset;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif
#if TU_UNIT >= 53
int tu_bo_rebase_idle_card(u32 device)
{
    (void)device;
    /* TODO U53: restore the BO Ring generation before a new Context. */
    return -1;
}
#endif
