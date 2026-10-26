#ifndef RVOS_TUTORIAL_GPU_VM_H
#define RVOS_TUTORIAL_GPU_VM_H

#include "gpuva.h"
#include "bo.h"

int tu_gpu_vm_map(TuTask *owner, u64 context_handle, u64 address,
                  u64 bo_handle, u64 bo_offset, u64 bytes, u32 permissions);
int tu_gpu_vm_unmap(TuTask *owner, u64 context_handle,
                    u64 address, u64 bytes);
int tu_gpu_vm_bind(TuTask *owner, u64 context_handle,
                   const TuVmBindOp *operations, u32 count);
int tu_gpu_vm_pool_map(TuTask *owner, u64 context_handle, u64 address,
                       u64 bo_handle, u64 bytes, TuPool *pool);
int tu_gpu_vm_pool_unmap(TuTask *owner, u64 context_handle, u64 address,
                         u64 bytes, TuPool *pool);
bool tu_gpu_vm_pool_retained(const TuPool *pool);
bool tu_gpu_vm_external_busy(TuContext *context);
typedef struct TuGpuFaultInfo {
    u64 seqno;
    u64 completed_seqno;
    u32 address;
    u32 context;
    u32 access;
    u32 reason;
    u32 error;
    u32 reset_generation;
} TuGpuFaultInfo;

int tu_gpu_vm_fault_query(TuTask *owner, u64 context_handle,
                          TuGpuFaultInfo *info);
typedef struct TuGpuWaitInfo {
    u64 seqno;
    u32 reset_generation;
    u32 token;
    u32 context;
    u32 address;
    u32 page;
    u32 access;
} TuGpuWaitInfo;

int tu_gpu_vm_wait_query(TuTask *owner, u64 context_handle,
                         TuGpuWaitInfo *info);
int tu_gpu_vm_wait_resume(TuTask *owner, u64 context_handle,
                          const TuGpuWaitInfo *info);
int tu_gpu_vm_wait_abort(TuTask *owner, u64 context_handle,
                         const TuGpuWaitInfo *info);
int tu_gpu_vm_fault_publish_page(TuTask *owner, u64 context_handle,
                                  u64 address, u64 bytes,
                                  const TuGpuWaitInfo *info);
int tu_gpu_vm_fault_dma_page(TuTask *owner, u64 context_handle,
                              u64 guest_physical, u64 vram_physical,
                              const TuGpuWaitInfo *info);
int tu_gpu_vm_managed_set_gpu(TuTask *owner, u64 context_handle,
                              u64 address, u64 bytes, bool gpu_owned);
int tu_gpu_vm_managed_unmap(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes);
int tu_gpu_vm_managed_state(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes, bool *gpu_valid,
                            bool *managed_invalid, u64 *physical);
int tu_gpu_vm_drop_context(TuContext *context);
int tu_gpu_vm_drop_owner(TuTask *owner);

/* Fixed-kernel test entry: encode only an owned Context into a VM command. */
int tu_gpu_vm_submit(TuTask *owner, u64 context_handle, u64 code_va,
                     u64 args_va, u32 grid, u32 block, u32 shared,
                     u64 *seqno);

#endif


