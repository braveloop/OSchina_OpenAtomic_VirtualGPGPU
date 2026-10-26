#include "gpu_vm.h"

#if TU_UNIT >= 21
int tu_gpu_vm_fault_query(TuTask *owner, u64 context_handle,
                          TuGpuFaultInfo *info)
{
    (void)owner;
    (void)context_handle;
    (void)info;
    return TU_UAPI_NOT_SUPPORTED; /* U21: snapshot and validate fault MMIO. */
}
#endif

#if TU_UNIT >= 22
/* TODO U22: token-scoped WAIT query, leaf/range invalidate and replay. */
int tu_gpu_vm_wait_query(TuTask *owner, u64 context_handle,
                         TuGpuWaitInfo *info)
{
    (void)owner; (void)context_handle; (void)info;
    return TU_UAPI_NOT_SUPPORTED;
}
int tu_gpu_vm_wait_resume(TuTask *owner, u64 context_handle,
                          const TuGpuWaitInfo *info)
{
    (void)owner; (void)context_handle; (void)info;
    return TU_UAPI_NOT_SUPPORTED;
}
int tu_gpu_vm_wait_abort(TuTask *owner, u64 context_handle,
                         const TuGpuWaitInfo *info)
{
    (void)owner; (void)context_handle; (void)info;
    return TU_UAPI_NOT_SUPPORTED;
}
int tu_gpu_vm_fault_publish_page(TuTask *owner, u64 context_handle,
                                  u64 address, u64 bytes,
                                  const TuGpuWaitInfo *info)
{
    (void)owner; (void)context_handle; (void)address;
    (void)bytes; (void)info;
    return TU_UAPI_NOT_SUPPORTED;
}
#if TU_UNIT >= 23
/* TODO U23: bounded 4 KiB fault-owned PCI DMA outside the command Ring.
 * U04: map the 64 KiB host backing once and unmap after synchronous EXEC. */
int tu_gpu_vm_fault_dma_page(TuTask *owner, u64 context_handle,
                              u64 guest_physical, u64 vram_physical,
                              const TuGpuWaitInfo *info)
{
    (void)owner; (void)context_handle; (void)guest_physical;
    (void)vram_physical; (void)info;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif
#endif

#if TU_UNIT >= 19
int tu_gpu_vm_managed_set_gpu(TuTask *owner, u64 context_handle,
                              u64 address, u64 bytes, bool gpu_owned)
{
    (void)owner; (void)context_handle; (void)address; (void)bytes;
    (void)gpu_owned;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpu_vm_managed_unmap(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes)
{
    (void)owner;
    (void)context_handle;
    (void)address;
    (void)bytes;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpu_vm_managed_state(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes, bool *gpu_valid,
                            bool *managed_invalid, u64 *physical)
{
    (void)owner; (void)context_handle; (void)address; (void)bytes;
    (void)gpu_valid; (void)managed_invalid; (void)physical;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

/* U16: implement owner-validated PT publication and quiet cleanup. */
int tu_gpu_vm_map(TuTask *owner, u64 context_handle, u64 address,
                  u64 bo_handle, u64 bo_offset, u64 bytes, u32 permissions)
{
    (void)owner; (void)context_handle; (void)address; (void)bo_handle;
    (void)bo_offset; (void)bytes; (void)permissions;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpu_vm_unmap(TuTask *owner, u64 context_handle,
                    u64 address, u64 bytes)
{
    (void)owner; (void)context_handle; (void)address; (void)bytes;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 25
int tu_gpu_vm_bind(TuTask *owner, u64 context_handle,
                   const TuVmBindOp *operations, u32 count)
{
    (void)owner; (void)context_handle; (void)operations; (void)count;
    return TU_UAPI_NOT_SUPPORTED; /* U25: implement shadow PT publication. */
}
#endif

int tu_gpu_vm_drop_context(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpu_vm_drop_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpu_vm_submit(TuTask *owner, u64 context_handle, u64 code_va,
                     u64 args_va, u32 grid, u32 block, u32 shared,
                     u64 *seqno)
{
    (void)owner; (void)context_handle; (void)code_va; (void)args_va;
    (void)grid; (void)block; (void)shared; (void)seqno;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 26
int tu_gpu_vm_hold_begin(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 33
int tu_gpu_vm_copy_hold_begin(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

void tu_gpu_vm_hold_end(TuContext *context)
{
    (void)context;
}

bool tu_gpu_vm_external_busy(TuContext *context)
{
    (void)context;
    return false;
}

int tu_gpu_vm_async_progress(void)
{
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpu_vm_async_cancel_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpu_vm_submit_fenced(TuTask *owner, u64 context_handle,
                            u64 code_va, u64 args_va, u32 grid,
                            u32 block, u32 shared, u64 *handle)
{
    (void)owner; (void)context_handle; (void)code_va; (void)args_va;
    (void)grid; (void)block; (void)shared; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpu_vm_async_prepare(TuTask *owner, u64 context_handle,
                            const TuVmBindOp *operations, u32 count,
                            u64 input_handle, TuFence **output,
                            u64 *out_handle)
{
    (void)owner; (void)context_handle; (void)operations; (void)count;
    (void)input_handle; (void)output; (void)out_handle;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_gpu_vm_async_arm(TuFence *output) { (void)output; }
void tu_gpu_vm_async_rollback(TuFence *output) { (void)output; }
#endif
#if TU_UNIT >= 35
int tu_gpu_vm_copy_endpoint_acquire(TuTask *owner, TuContext *context,
                                     u64 address, u64 bytes, u32 access,
                                     TuVmCopyEndpoint *endpoint)
{
    (void)owner; (void)context; (void)address;
    (void)bytes; (void)access; (void)endpoint;
    return TU_UAPI_NOT_SUPPORTED; /* U35: pin exactly one published mapping. */
}
void tu_gpu_vm_copy_endpoint_release(TuVmCopyEndpoint *endpoint)
{
    (void)endpoint;
}
void tu_gpu_vm_copy_poison(TuContext *context) { (void)context; }
#endif

#if TU_UNIT >= 17
int tu_gpu_vm_pool_map(TuTask *owner, u64 context_handle, u64 address,
                        u64 bo_handle, u64 bytes, TuPool *pool)
{
    (void)owner; (void)context_handle; (void)address;
    (void)bo_handle; (void)bytes; (void)pool;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_gpu_vm_pool_unmap(TuTask *owner, u64 context_handle, u64 address,
                          u64 bytes, TuPool *pool)
{
    (void)owner; (void)context_handle; (void)address;
    (void)bytes; (void)pool;
    return TU_UAPI_NOT_SUPPORTED;
}

bool tu_gpu_vm_pool_retained(const TuPool *pool)
{
    (void)pool;
    return false;
}
#endif
