#ifndef RVOS_TUTORIAL_GPU_VM_H
#define RVOS_TUTORIAL_GPU_VM_H

#include "gpuva.h"
#include "bo.h"

int tu_gpu_vm_map(TuTask *owner, u64 context_handle, u64 address,
                  u64 bo_handle, u64 bo_offset, u64 bytes, u32 permissions);
int tu_gpu_vm_unmap(TuTask *owner, u64 context_handle,
                    u64 address, u64 bytes);
#if TU_HAS_UNIT_25
int tu_gpu_vm_bind(TuTask *owner, u64 context_handle,
                   const TuVmBindOp *operations, u32 count);
#endif
int tu_gpu_vm_drop_context(TuContext *context);
int tu_gpu_vm_drop_owner(TuTask *owner);
#if TU_HAS_UNIT_28
int tu_gpu_vm_scope_preflight(TuContext *context);
int tu_gpu_vm_scope_drop(TuContext *context);
#endif

/* Fixed-kernel test only: resolve owner before encoding a private VM slot. */
int tu_gpu_vm_submit(TuTask *owner, u64 context_handle, u64 code_va,
                     u64 args_va, u32 grid, u32 block, u32 shared,
                     u64 *seqno);
#if TU_HAS_UNIT_26
typedef struct TuFence TuFence;
bool tu_gpu_vm_bind_pending_for(TuTask *owner, u64 context_handle);
int tu_gpu_vm_hold_begin(TuContext *context);
#if TU_HAS_UNIT_33
int tu_gpu_vm_copy_hold_begin(TuContext *context);
#endif
void tu_gpu_vm_hold_end(TuContext *context);
int tu_gpu_vm_async_progress(void);
int tu_gpu_vm_async_cancel_owner(TuTask *owner);
int tu_gpu_vm_submit_fenced(TuTask *owner, u64 context_handle,
                            u64 code_va, u64 args_va, u32 grid,
                            u32 block, u32 shared, u64 *handle);
int tu_gpu_vm_async_prepare(TuTask *owner, u64 context_handle,
                            const TuVmBindOp *operations, u32 count,
                            u64 input_handle, TuFence **output,
                            u64 *out_handle);
void tu_gpu_vm_async_arm(TuFence *output);
void tu_gpu_vm_async_rollback(TuFence *output);
#endif
#if TU_HAS_UNIT_17
bool tu_gpu_vm_external_busy(TuContext *context);
#endif
#if TU_HAS_UNIT_29
int tu_gpu_vm_module_map(TuTask *owner, u64 context_handle,
                         u64 address, u64 bo_handle, u64 bytes,
                         u32 permissions);
int tu_gpu_vm_module_unmap(TuTask *owner, u64 context_handle,
                           u64 address, u64 bytes);
#endif
#if TU_HAS_UNIT_35
typedef struct TuVmMapping TuVmMapping;
typedef struct TuVmCopyEndpoint {
    TuVmMapping *mapping;
    TuBoCopyLease lease;
    u64 address;
    u64 bytes;
    u64 physical;
    bool active;
} TuVmCopyEndpoint;

int tu_gpu_vm_copy_endpoint_acquire(TuTask *owner, TuContext *context,
                                     u64 address, u64 bytes, u32 access,
                                     TuVmCopyEndpoint *endpoint);
void tu_gpu_vm_copy_endpoint_release(TuVmCopyEndpoint *endpoint);
void tu_gpu_vm_copy_poison(TuContext *context);
#endif
#if TU_HAS_UNIT_38
int tu_gpu_vm_graph_acquire(TuTask *owner, TuContext *context,
                            u64 address, TuVmMapping **mapping);
void tu_gpu_vm_graph_release(TuVmMapping *mapping);
#endif
#if TU_HAS_UNIT_17
int tu_gpu_vm_pool_map(TuTask *owner, u64 context_handle, u64 address,
                        u64 bo_handle, u64 bytes, TuPool *pool);
int tu_gpu_vm_pool_unmap(TuTask *owner, u64 context_handle, u64 address,
                          u64 bytes, TuPool *pool);
bool tu_gpu_vm_pool_retained(const TuPool *pool);
#endif
#if TU_HAS_UNIT_19
int tu_gpu_vm_managed_set_gpu(TuTask *owner, u64 context_handle,
                              u64 address, u64 bytes, bool gpu_owned);
int tu_gpu_vm_managed_unmap(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes);
int tu_gpu_vm_managed_state(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes, bool *gpu_valid,
                            bool *managed_invalid, u64 *physical);
#endif
#if TU_HAS_UNIT_21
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
#endif
#if TU_HAS_UNIT_22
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
#if TU_HAS_UNIT_23
int tu_gpu_vm_fault_dma_page(TuTask *owner, u64 context_handle,
                              u64 guest_physical, u64 vram_physical,
                              const TuGpuWaitInfo *info);
#endif
#endif

#endif
