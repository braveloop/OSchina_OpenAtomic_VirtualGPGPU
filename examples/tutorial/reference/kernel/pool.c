#include "pool.h"
#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#if TU_HAS_UNIT_18
#include <rvos/mmio.h>
#endif

typedef struct TuPoolBlock {
    u32 generation;
    bool active;
#if TU_HAS_UNIT_18
    bool closing;
#endif
} TuPoolBlock;

struct TuPool {
    TuTask *owner;
    TuContext *context;
    u64 context_handle;
    u64 resource_epoch;
    u64 bo;
    u64 gpu_va;
    u64 capacity_bytes;
    u32 device_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 generation;
    u32 block_count;
#if TU_HAS_UNIT_18
    u32 pending_free;
#endif
    bool active;
    bool bo_created;
    bool va_reserved;
    bool mapped;
    bool poisoned;
    TuPoolBlock blocks[TU_POOL_BLOCK_CAPACITY];
};

static TuPool tu_pools[TU_POOL_CAPACITY];

static u64 tu_pool_handle(const TuPool *pool)
{
    return ((u64)pool->generation << 32) |
           (u32)(pool - tu_pools + 1U);
}

static int tu_pool_epoch(const TuPool *pool)
{
    TuRing *ring;

    if (!pool || !pool->context)
        return TU_UAPI_STALE;
    ring = tu_bo_device_ring(tu_context_device(pool->context));
    if (!ring ||
        tu_context_validate_identity(pool->owner, pool->context_handle,
                                      NULL) != TU_UAPI_OK ||
        ring->generation != pool->device_generation ||
        tu_context_resource_epoch(pool->context) != pool->resource_epoch)
        return TU_UAPI_STALE;
    return TU_UAPI_OK;
}

static TuPool *tu_pool_owned(TuTask *owner, u64 handle)
{
    u32 slot = (u32)handle;
    TuPool *pool;

    if (!owner || !slot || slot > TU_POOL_CAPACITY)
        return NULL;
    pool = &tu_pools[slot - 1U];
    if (!pool->active || pool->generation != (u32)(handle >> 32) ||
        pool->owner_slot != owner->slot ||
        pool->owner_generation != owner->generation)
        return NULL;
    return pool;
}

static int tu_pool_quiet(TuPool *pool)
{
    int status;

    if (pool->poisoned)
        return TU_UAPI_EXECUTION;
    if (tu_gpu_vm_external_busy(pool->context))
        return TU_UAPI_BUSY;
    if (pool->bo_created) {
        status = tu_bo_pool_quiet(pool->owner, pool->context, pool->bo,
                                   pool);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}

/* Only safe, quiet teardown may release a retained private token. */
static int tu_pool_retire(TuPool *pool)
{
    int status;

#if TU_HAS_UNIT_18
    if (pool->pending_free)
        return TU_UAPI_BUSY;
#endif
    if (pool->poisoned)
        return TU_UAPI_EXECUTION;
    if ((!pool->bo_created && tu_bo_pool_retained(pool)) ||
        (!pool->mapped && tu_gpu_vm_pool_retained(pool))) {
        pool->poisoned = true;
        return TU_UAPI_EXECUTION;
    }
    status = tu_pool_quiet(pool);
    if (status != TU_UAPI_OK)
        return status;
    if (pool->mapped) {
        status = tu_gpu_vm_pool_unmap(pool->owner, pool->context_handle,
                                       pool->gpu_va, pool->capacity_bytes,
                                       pool);
        if (status != TU_UAPI_OK)
            return status;
        pool->mapped = false;
    }
    if (pool->va_reserved) {
        status = tu_gpuva_pool_release(pool->owner, pool->context_handle,
                                        pool->gpu_va, pool->capacity_bytes,
                                        pool);
        if (status != TU_UAPI_OK)
            return status;
        pool->va_reserved = false;
    }
    if (pool->bo_created) {
        status = tu_bo_pool_destroy(pool->owner, pool->context_handle,
                                     pool->bo, pool);
        if (status != TU_UAPI_OK)
            return status;
        pool->bo_created = false;
    }
    if (tu_bo_pool_retained(pool) || tu_gpu_vm_pool_retained(pool)) {
        pool->poisoned = true;
        return TU_UAPI_EXECUTION;
    }
    tu_context_put(pool->context);
    pool->context = NULL;
    pool->active = false;
    return TU_UAPI_OK;
}

int tu_pool_create(TuTask *owner, u64 context_handle, u64 capacity_bytes,
                   u64 *out_pool)
{
    TuPool *pool = NULL;
    TuContext *context;
    TuRing *ring;
    int status;

    if (!owner || !out_pool || !capacity_bytes ||
        (capacity_bytes & (TU_POOL_BLOCK_BYTES - 1U)) ||
        capacity_bytes > TU_POOL_BLOCK_CAPACITY * TU_POOL_BLOCK_BYTES)
        return TU_UAPI_INVALID;
    *out_pool = 0;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    ring = tu_bo_device_ring(tu_context_device(context));
    if (!ring) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i)
        if (!tu_pools[i].active && tu_pools[i].generation != ~0U) {
            pool = &tu_pools[i];
            break;
        }
    if (!pool) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    ++pool->generation;
    pool->owner = owner;
    pool->context = context;
    pool->context_handle = context_handle;
    pool->resource_epoch = tu_context_resource_epoch(context);
    pool->device_generation = ring->generation;
    pool->owner_slot = owner->slot;
    pool->owner_generation = owner->generation;
    pool->capacity_bytes = capacity_bytes;
    pool->block_count = (u32)(capacity_bytes / TU_POOL_BLOCK_BYTES);
#if TU_HAS_UNIT_18
    pool->pending_free = 0;
#endif
    pool->bo = 0;
    pool->gpu_va = 0;
    pool->active = true;
    pool->poisoned = false;
    pool->bo_created = false;
    pool->va_reserved = false;
    pool->mapped = false;
    for (u32 i = 0; i < TU_POOL_BLOCK_CAPACITY; ++i)
        pool->blocks[i].active = false;
#if TU_HAS_UNIT_18
    for (u32 i = 0; i < TU_POOL_BLOCK_CAPACITY; ++i)
        pool->blocks[i].closing = false;
#endif
    status = tu_bo_pool_create(owner, context_handle, capacity_bytes, pool,
                                &pool->bo);
    if (status == TU_UAPI_OK) {
        pool->bo_created = true;
        status = tu_gpuva_pool_reserve(owner, context_handle, capacity_bytes,
                                       pool, &pool->gpu_va);
    }
    if (status == TU_UAPI_OK) {
        pool->va_reserved = true;
        status = tu_gpu_vm_pool_map(owner, context_handle, pool->gpu_va,
                                    pool->bo, capacity_bytes, pool);
    }
    if (status == TU_UAPI_OK) {
        pool->mapped = true;
        *out_pool = tu_pool_handle(pool);
        return TU_UAPI_OK;
    }
    if (tu_pool_retire(pool) != TU_UAPI_OK)
        pool->poisoned = true;
    return status;
}

int tu_pool_destroy(TuTask *owner, u64 handle)
{
    TuPool *pool = tu_pool_owned(owner, handle);

    if (!pool || tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
#if TU_HAS_UNIT_18
    if (pool->pending_free)
        return TU_UAPI_BUSY;
#endif
    for (u32 i = 0; i < pool->block_count; ++i)
        if (pool->blocks[i].active)
            return TU_UAPI_BUSY;
    return tu_pool_retire(pool);
}

int tu_pool_alloc(TuTask *owner, u64 handle, u64 bytes, u64 *block,
                  u64 *bo, u64 *bo_offset, u64 *gpu_va)
{
    TuPool *pool = tu_pool_owned(owner, handle);
    int status;

    if (!block || !bo || !bo_offset || !gpu_va || bytes != TU_POOL_BLOCK_BYTES)
        return TU_UAPI_INVALID;
    *block = *bo = *bo_offset = *gpu_va = 0;
    if (!pool || tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
#if TU_HAS_UNIT_18
    if (pool->pending_free)
        return TU_UAPI_BUSY;
#endif
    status = tu_pool_quiet(pool);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < pool->block_count; ++i) {
        TuPoolBlock *entry = &pool->blocks[i];

        if (entry->active || entry->generation == ~0U)
            continue;
        ++entry->generation;
        entry->active = true;
        *block = ((u64)entry->generation << 32) |
                 ((u32)(pool - tu_pools) * TU_POOL_BLOCK_CAPACITY +
                  i + 1U);
        *bo = pool->bo;
        *bo_offset = (u64)i * TU_POOL_BLOCK_BYTES;
        *gpu_va = pool->gpu_va + *bo_offset;
        return TU_UAPI_OK;
    }
    return TU_UAPI_NO_MEMORY;
}

int tu_pool_free(TuTask *owner, u64 handle, u64 block)
{
    TuPool *pool = tu_pool_owned(owner, handle);
    TuPoolBlock *entry;
    u32 slot = (u32)block;
    u32 pool_slot;
    u32 local_slot;
    int status;

    if (!pool || tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    if (!slot || slot > TU_POOL_CAPACITY * TU_POOL_BLOCK_CAPACITY)
        return TU_UAPI_STALE;
    --slot;
    pool_slot = slot / TU_POOL_BLOCK_CAPACITY;
    local_slot = slot % TU_POOL_BLOCK_CAPACITY;
    if (pool_slot != (u32)(pool - tu_pools) ||
        local_slot >= pool->block_count)
        return TU_UAPI_STALE;
    entry = &pool->blocks[local_slot];
    if (!entry->active || entry->generation != (u32)(block >> 32))
        return TU_UAPI_STALE;
#if TU_HAS_UNIT_18
    if (pool->pending_free || entry->closing)
        return TU_UAPI_BUSY;
#endif
    status = tu_pool_quiet(pool);
    if (status != TU_UAPI_OK)
        return status;
    entry->active = false;
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_18
/* Closing is a producer gate, not an execution hold or a quiet verdict. */
bool tu_pool_context_closing(const TuContext *context)
{
    if (!context)
        return false;
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i)
        if (tu_pools[i].active && tu_pools[i].context == context &&
            tu_pools[i].pending_free)
            return true;
    return false;
}

int tu_pool_free_async_prepare(TuTask *owner, u64 context_handle,
                                u64 pool_handle, u64 block_handle,
                                TuPoolFreeToken *token)
{
    TuPool *pool = tu_pool_owned(owner, pool_handle);
    TuPoolBlock *entry;
    TuContext *context;
    u32 slot = (u32)block_handle;
    u32 index;
    int status;

    if (!token)
        return TU_UAPI_INVALID;
    *token = (TuPoolFreeToken){0};
    if (!pool || pool->context_handle != context_handle ||
        tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    if (pool->poisoned)
        return TU_UAPI_EXECUTION;
    if (!slot || slot > TU_POOL_CAPACITY * TU_POOL_BLOCK_CAPACITY)
        return TU_UAPI_STALE;
    --slot;
    if (slot / TU_POOL_BLOCK_CAPACITY != (u32)(pool - tu_pools))
        return TU_UAPI_STALE;
    index = slot % TU_POOL_BLOCK_CAPACITY;
    if (index >= pool->block_count)
        return TU_UAPI_STALE;
    entry = &pool->blocks[index];
    if (!entry->active || entry->generation != (u32)(block_handle >> 32))
        return TU_UAPI_STALE;
    if (entry->closing)
        return TU_UAPI_BUSY;
    if (pool->pending_free == ~0U)
        return TU_UAPI_NO_MEMORY;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context != pool->context ||
        tu_context_resource_epoch(context) != pool->resource_epoch) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    ++pool->pending_free;
    entry->closing = true;
    *token = (TuPoolFreeToken){pool, context, owner, pool_handle,
                               block_handle, pool->resource_epoch,
                               pool->device_generation, index, true};
    return TU_UAPI_OK;
}

void tu_pool_free_async_cancel(TuPoolFreeToken *token)
{
    TuPool *pool;

    if (!token || !token->active)
        return;
    pool = token->pool;
    if (!pool || !pool->pending_free ||
        token->block_index >= pool->block_count ||
        !pool->blocks[token->block_index].closing)
        panic("tutorial Pool FREE token underflow");
    pool->blocks[token->block_index].closing = false;
    --pool->pending_free;
    tu_context_put(token->context);
    *token = (TuPoolFreeToken){0};
}

static bool tu_pool_ring_quiet(const TuPool *pool, bool new_generation)
{
    u32 device = tu_context_device(pool->context);
    TuRing *ring = tu_bo_device_ring(device);
    volatile u32 *regs;

    if (!ring || device >= tu_device_count ||
        ring->card != &tu_devices[device] ||
        (ring->generation != pool->device_generation) != new_generation)
        return false;
    regs = (volatile u32 *)ring->card->bar[0].addr;
    if (!regs || regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
                     ring->generation ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] ||
        regs[GPGPU_REG_RING_HEAD / sizeof(u32)] !=
            regs[GPGPU_REG_RING_TAIL / sizeof(u32)] ||
        (regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
         (GPGPU_STATUS_BUSY | GPGPU_STATUS_ERROR)))
        return false;
    mmio_acquire();
    return true;
}

int tu_pool_free_async_poll(TuPoolFreeToken *token)
{
    TuPool *pool;
    TuPoolBlock *entry;

    if (!token || !token->active || !token->pool)
        return TU_UAPI_INVALID;
    pool = token->pool;
    if (!pool->active || tu_pool_handle(pool) != token->pool_handle ||
        pool->context != token->context || pool->owner != token->owner ||
        token->block_index >= pool->block_count || !pool->pending_free)
        return TU_UAPI_NOT_READY;
    entry = &pool->blocks[token->block_index];
    if (!entry->active || !entry->closing ||
        entry->generation != (u32)(token->block_handle >> 32))
        return TU_UAPI_NOT_READY;
    if (tu_pool_ring_quiet(pool, true) &&
        !tu_gpu_vm_external_busy(pool->context) &&
        tu_bo_pool_quiet(pool->owner, pool->context, pool->bo,
                          pool) == TU_UAPI_OK) {
        tu_pool_free_async_cancel(token);
        return TU_UAPI_STALE; /* Reset retired only this FREE intent. */
    }
    if (pool->poisoned || tu_pool_epoch(pool) != TU_UAPI_OK ||
        pool->resource_epoch != token->resource_epoch ||
        !tu_pool_ring_quiet(pool, false) ||
        tu_pool_quiet(pool) != TU_UAPI_OK)
        return TU_UAPI_NOT_READY;
    entry->active = false;
    tu_pool_free_async_cancel(token);
    return TU_UAPI_OK;
}
#endif

int tu_pool_span_check(const TuPool *pool, const TuContext *context,
                       u64 offset, u64 bytes)
{
    u32 slot;

#if TU_HAS_UNIT_18
    if (tu_pool_context_closing(context))
        return TU_UAPI_BUSY;
#endif
    if (!pool || !context || !pool->active || pool->poisoned ||
        pool->context != context || !bytes ||
        offset >= pool->capacity_bytes ||
        bytes > pool->capacity_bytes - offset)
        return TU_UAPI_INVALID;
    if (tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    slot = (u32)(offset / TU_POOL_BLOCK_BYTES);
    if (!pool->blocks[slot].active ||
        bytes > TU_POOL_BLOCK_BYTES - (offset % TU_POOL_BLOCK_BYTES))
        return TU_UAPI_INVALID;
    return TU_UAPI_OK;
}

int tu_pool_scope_preflight(TuContext *context)
{
    if (!context)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i) {
        TuPool *pool = &tu_pools[i];
        int status;

        if (!pool->active || pool->context != context)
            continue;
#if TU_HAS_UNIT_18
        if (pool->pending_free)
            return TU_UAPI_BUSY;
#endif
        if (pool->poisoned)
            return TU_UAPI_EXECUTION;
        status = tu_pool_quiet(pool);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}

int tu_pool_scope_drop(TuContext *context)
{
    int status = tu_pool_scope_preflight(context);

    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i)
        if (tu_pools[i].active && tu_pools[i].context == context &&
            tu_pool_retire(&tu_pools[i]) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    return TU_UAPI_OK;
}

int tu_pool_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i) {
        TuPool *pool = &tu_pools[i];

        if (!pool->active || pool->owner_slot != owner->slot ||
            pool->owner_generation != owner->generation)
            continue;
#if TU_HAS_UNIT_18
        if (pool->pending_free)
            return TU_UAPI_BUSY;
#endif
        if (tu_pool_retire(pool) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_OK;
}
