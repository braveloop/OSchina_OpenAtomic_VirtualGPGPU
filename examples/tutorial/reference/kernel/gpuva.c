#include "gpuva.h"

typedef struct TuGpuVaRange {
    TuContext *context;
    u64 address;
    u64 bytes;
    u32 owner_slot;
    u32 owner_generation;
    u32 mapping_refs;
    bool active;
#if TU_HAS_UNIT_29
    bool module_private;
#endif
#if TU_HAS_UNIT_17
    TuPool *pool;
#endif
} TuGpuVaRange;

static TuGpuVaRange tu_gpuva_ranges[TU_GPUVA_CAPACITY];

static bool tu_gpuva_valid(u64 address, u64 bytes)
{
    return bytes && !(bytes & (TU_GPUVA_GRANULARITY - 1U)) &&
           address >= TU_GPUVA_FIRST &&
           !(address & (TU_GPUVA_GRANULARITY - 1U)) &&
           bytes <= TU_GPUVA_LIMIT - TU_GPUVA_FIRST &&
           address <= TU_GPUVA_LIMIT - bytes;
}

static bool tu_gpuva_intersects(const TuGpuVaRange *range,
                                u64 address, u64 bytes)
{
    return range->address < address + bytes &&
           address < range->address + range->bytes;
}

static int tu_gpuva_reserve_inner(TuTask *owner, u64 context_handle,
                                  u64 requested, u64 bytes, u64 *address
#if TU_HAS_UNIT_17
                                  , TuPool *pool
#endif
                                  )
{
    TuContext *context;
    TuGpuVaRange *free_slot = NULL;
    u64 candidate;
    int status;

    if (!owner || !address || !bytes ||
        (bytes & (TU_GPUVA_GRANULARITY - 1U)) ||
        bytes > TU_GPUVA_LIMIT - TU_GPUVA_FIRST ||
        (requested && !tu_gpuva_valid(requested, bytes)))
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        if (!tu_gpuva_ranges[slot].active) {
            free_slot = &tu_gpuva_ranges[slot];
            break;
        }
    }
    if (!free_slot) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    candidate = requested ? requested : TU_GPUVA_FIRST;
    for (;;) {
        bool conflict = false;
        u64 next = TU_GPUVA_LIMIT;

        if (!tu_gpuva_valid(candidate, bytes)) {
            tu_context_put(context);
            return TU_UAPI_NO_MEMORY;
        }
        for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
            const TuGpuVaRange *range = &tu_gpuva_ranges[slot];

            if (!range->active || range->context != context ||
                !tu_gpuva_intersects(range, candidate, bytes))
                continue;
            if (requested) {
                tu_context_put(context);
                return TU_UAPI_INVALID;
            }
            if (range->address + range->bytes < next)
                next = range->address + range->bytes;
            conflict = true;
        }
        if (!conflict)
            break;
        candidate = next;
    }
    *free_slot = (TuGpuVaRange){context, candidate, bytes,
                                owner->slot, owner->generation, 0, true};
#if TU_HAS_UNIT_17
    free_slot->pool = pool;
#endif
    *address = candidate;
    return TU_UAPI_OK; /* The reservation holds the acquired Context ref. */
}

int tu_gpuva_reserve(TuTask *owner, u64 context_handle, u64 requested,
                     u64 bytes, u64 *address)
{
    return tu_gpuva_reserve_inner(owner, context_handle, requested, bytes,
                                   address
#if TU_HAS_UNIT_17
                                   , NULL
#endif
                                   );
}

#if TU_HAS_UNIT_17
int tu_gpuva_pool_reserve(TuTask *owner, u64 context_handle, u64 bytes,
                          TuPool *pool, u64 *address)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_gpuva_reserve_inner(owner, context_handle, 0, bytes, address,
                                   pool);
}
#endif

static int tu_gpuva_release_inner(TuTask *owner, u64 context_handle,
                                   u64 address, u64 bytes,
                                   bool module_private
#if TU_HAS_UNIT_17
                                   , TuPool *pool
#endif
                                   )
{
    TuContext *context;
    int status;

    if (!tu_gpuva_valid(address, bytes))
        return TU_UAPI_INVALID;
    status = tu_context_resolve(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        TuGpuVaRange *range = &tu_gpuva_ranges[slot];

        if (!range->active || range->context != context ||
            range->address != address || range->bytes != bytes)
            continue;
#if TU_HAS_UNIT_29
        if (range->module_private != module_private)
            return TU_UAPI_BUSY;
#else
        (void)module_private;
#endif
#if TU_HAS_UNIT_17
        if (range->pool != pool)
            return TU_UAPI_BUSY;
#endif
        if (range->mapping_refs)
            return TU_UAPI_BUSY;
        range->active = false;
        tu_context_put(range->context);
        range->context = NULL;
        return TU_UAPI_OK;
    }
    return TU_UAPI_INVALID;
}

int tu_gpuva_release(TuTask *owner, u64 context_handle, u64 address,
                     u64 bytes)
{
    return tu_gpuva_release_inner(owner, context_handle, address, bytes,
                                   false
#if TU_HAS_UNIT_17
                                   , NULL
#endif
                                   );
}

#if TU_HAS_UNIT_17
int tu_gpuva_pool_release(TuTask *owner, u64 context_handle, u64 address,
                          u64 bytes, TuPool *pool)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_gpuva_release_inner(owner, context_handle, address, bytes,
                                   false, pool);
}
#endif

int tu_gpuva_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        TuGpuVaRange *range = &tu_gpuva_ranges[slot];

        if (!range->active || range->owner_slot != owner->slot ||
            range->owner_generation != owner->generation)
            continue;
#if TU_HAS_UNIT_17
        if (range->pool)
            return TU_UAPI_EXECUTION;
#endif
        if (range->mapping_refs)
            return TU_UAPI_EXECUTION;
        range->active = false;
        tu_context_put(range->context);
        range->context = NULL;
    }
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_28
int tu_gpuva_scope_drop(TuContext *context)
{
    if (!context)
        return TU_UAPI_INVALID;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        TuGpuVaRange *range = &tu_gpuva_ranges[slot];

        if (!range->active || range->context != context)
            continue;
#if TU_HAS_UNIT_17
        if (range->pool)
            return TU_UAPI_EXECUTION;
#endif
        if (range->mapping_refs)
            return TU_UAPI_EXECUTION;
        range->active = false;
        tu_context_put(range->context);
        range->context = NULL;
    }
    return TU_UAPI_OK;
}
#endif

#if TU_HAS_UNIT_16
static int tu_gpuva_map_acquire_inner(TuTask *owner, u64 context_handle,
                                      u64 address, u64 bytes,
                                      TuGpuVaRange **token
#if TU_HAS_UNIT_17
                                      , TuPool *pool
#endif
                                      )
{
    TuContext *context;
    int status;

    if (!token || !tu_gpuva_valid(address, bytes))
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        TuGpuVaRange *range = &tu_gpuva_ranges[slot];

        if (!range->active || range->context != context ||
            range->address != address || range->bytes != bytes)
            continue;
#if TU_HAS_UNIT_29
        if (range->module_private) {
            tu_context_put(context);
            return TU_UAPI_BUSY;
        }
#endif
#if TU_HAS_UNIT_17
        if (range->pool != pool) {
            tu_context_put(context);
            return TU_UAPI_BUSY;
        }
#endif
        if (range->mapping_refs) {
            tu_context_put(context);
            return TU_UAPI_BUSY;
        }
        ++range->mapping_refs;
        *token = range;
        tu_context_put(context);
        return TU_UAPI_OK;
    }
    tu_context_put(context);
    return TU_UAPI_INVALID;
}

int tu_gpuva_map_acquire(TuTask *owner, u64 context_handle,
                         u64 address, u64 bytes, TuGpuVaRange **token)
{
    return tu_gpuva_map_acquire_inner(owner, context_handle, address,
                                       bytes, token
#if TU_HAS_UNIT_17
                                       , NULL
#endif
                                       );
}

#if TU_HAS_UNIT_17
int tu_gpuva_pool_map_acquire(TuTask *owner, u64 context_handle,
                              u64 address, u64 bytes, TuPool *pool,
                              TuGpuVaRange **token)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_gpuva_map_acquire_inner(owner, context_handle, address,
                                       bytes, token, pool);
}
#endif

void tu_gpuva_map_release(TuGpuVaRange *token)
{
    if (!token || !token->active || !token->mapping_refs)
        panic("tutorial GPUVA mapping reference underflow");
    --token->mapping_refs;
}
#endif

#if TU_HAS_UNIT_29
int tu_gpuva_module_mark(TuTask *owner, u64 context_handle,
                         u64 address, u64 bytes)
{
    TuContext *context;

    if (tu_context_resolve(owner, context_handle, &context) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        TuGpuVaRange *range = &tu_gpuva_ranges[slot];

        if (!range->active || range->context != context ||
            range->address != address || range->bytes != bytes)
            continue;
        if (range->module_private)
            return TU_UAPI_BUSY;
#if TU_HAS_UNIT_17
        if (range->pool)
            return TU_UAPI_BUSY;
#endif
        range->module_private = true;
        return TU_UAPI_OK;
    }
    return TU_UAPI_INVALID;
}

int tu_gpuva_module_release(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes)
{
    return tu_gpuva_release_inner(owner, context_handle, address, bytes,
                                   true
#if TU_HAS_UNIT_17
                                   , NULL
#endif
                                   );
}
#endif
