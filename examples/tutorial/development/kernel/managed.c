#include "managed.h"

int tu_managed_alloc(TuTask *owner, u64 context_handle, u64 bytes,
                     u64 *handle, u64 *address)
{
    (void)owner; (void)context_handle; (void)bytes;
    (void)handle; (void)address;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_managed_query(TuTask *owner, u64 handle, TuManagedInfo *info)
{
    (void)owner; (void)handle; (void)info;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_managed_publish_gpu(TuTask *owner, u64 handle)
{
    (void)owner; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_managed_cpu_fault(TuTask *owner, u64 address, bool write)
{
    (void)owner; (void)address; (void)write;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_managed_free(TuTask *owner, u64 handle)
{
    (void)owner; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_managed_drop_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_OK;
}
#if TU_UNIT >= 23
/* TODO U23: revoke CPU PTE + sfence before Ring acceptance, rollback on BUSY. */
int tu_managed_submit_begin(TuTask *owner, u64 context_handle,
                             u32 *revoked_mask)
{
    (void)owner; (void)context_handle; (void)revoked_mask;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_managed_submit_end(TuTask *owner, u64 context_handle,
                            u32 revoked_mask, bool accepted, u64 seqno)
{
    (void)owner; (void)context_handle; (void)revoked_mask;
    (void)accepted; (void)seqno;
}

/* TODO U23: validate lease/token, fault-DMA, publish leaf, then RESUME. */
int tu_managed_gpu_fault_service(TuTask *owner, u64 handle,
                                  const TuGpuWaitInfo *wait)
{
    (void)owner; (void)handle; (void)wait;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif
