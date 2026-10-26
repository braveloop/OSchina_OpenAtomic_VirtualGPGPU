#include "gpuva.h"

/* U15: reserve ranges per Context without allocating BO backing or PTEs. */
int tu_gpuva_reserve(TuTask *owner, u64 context_handle, u64 requested,
                     u64 bytes, u64 *address)
{
    (void)owner; (void)context_handle; (void)requested;
    (void)bytes; (void)address;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpuva_release(TuTask *owner, u64 context_handle, u64 address,
                     u64 bytes)
{
    (void)owner; (void)context_handle; (void)address; (void)bytes;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpuva_drop_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 16
int tu_gpuva_map_acquire(TuTask *owner, u64 context_handle,
                         u64 address, u64 bytes, TuGpuVaRange **token)
{
    (void)owner; (void)context_handle; (void)address; (void)bytes;
    (void)token;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_gpuva_map_release(TuGpuVaRange *token)
{
    (void)token;
}
#if TU_UNIT >= 29
int tu_gpuva_module_mark(TuTask *owner, u64 context_handle,
                         u64 address, u64 bytes)
{
    (void)owner; (void)context_handle; (void)address; (void)bytes;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif
#endif

#if TU_UNIT >= 17
int tu_gpuva_pool_reserve(TuTask *owner, u64 context_handle, u64 bytes,
                          TuPool *pool, u64 *address)
{
    (void)owner; (void)context_handle; (void)bytes;
    (void)pool; (void)address;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpuva_pool_release(TuTask *owner, u64 context_handle, u64 address,
                          u64 bytes, TuPool *pool)
{
    (void)owner; (void)context_handle; (void)address;
    (void)bytes; (void)pool;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpuva_pool_map_acquire(TuTask *owner, u64 context_handle,
                              u64 address, u64 bytes, TuPool *pool,
                              TuGpuVaRange **token)
{
    (void)owner; (void)context_handle; (void)address;
    (void)bytes; (void)pool; (void)token;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif
