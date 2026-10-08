#include "pool.h"

int tu_pool_create(TuTask *owner, u64 context_handle, u64 capacity_bytes,
                   u64 *pool)
{
    (void)owner; (void)context_handle; (void)capacity_bytes; (void)pool;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pool_destroy(TuTask *owner, u64 pool)
{
    (void)owner; (void)pool;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pool_alloc(TuTask *owner, u64 pool, u64 bytes, u64 *block,
                  u64 *bo, u64 *bo_offset, u64 *gpu_va)
{
    (void)owner; (void)pool; (void)bytes; (void)block;
    (void)bo; (void)bo_offset; (void)gpu_va;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pool_free(TuTask *owner, u64 pool, u64 block)
{
    (void)owner; (void)pool; (void)block;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pool_span_check(const TuPool *pool, const TuContext *context,
                       u64 offset, u64 bytes)
{
    (void)pool; (void)context; (void)offset; (void)bytes;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pool_scope_preflight(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pool_scope_drop(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pool_drop_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 30
int tu_pool_free_async_prepare(TuTask *owner, u64 context_handle,
                                u64 pool_handle, u64 block_handle,
                                TuPoolFreeToken *token)
{
    (void)owner; (void)context_handle; (void)pool_handle;
    (void)block_handle; (void)token;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pool_free_async_poll(TuPoolFreeToken *token)
{
    (void)token;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_pool_free_async_cancel(TuPoolFreeToken *token)
{
    (void)token;
}

bool tu_pool_context_closing(TuContext *context)
{
    (void)context;
    return false;
}
#endif
