#ifndef RVOS_TUTORIAL_MANAGED_H
#define RVOS_TUTORIAL_MANAGED_H

#include "gpu_vm.h"

#define TU_MANAGED_BLOCK_BYTES 65536ULL
#define TU_MANAGED_VA_START    0xc0000000ULL
#define TU_MANAGED_VA_END      0xd0000000ULL
#define TU_MANAGED_CAPACITY    8U

typedef enum TuManagedResidency {
    TU_MANAGED_CPU_RESIDENT = 1,
    TU_MANAGED_GPU_RESIDENT = 2,
    TU_MANAGED_MIGRATING_TO_CPU = 3,
    TU_MANAGED_POISONED = 4,
#if TU_HAS_UNIT_23
    TU_MANAGED_GPU_LEASED = 5,
    TU_MANAGED_MIGRATING_TO_GPU = 6,
#endif
} TuManagedResidency;

typedef struct TuManagedInfo {
    u64 handle;
    u64 address;
    u64 bytes;
    u64 ram_physical;
    u64 vram_physical;
    u32 device;
    u32 residency;
} TuManagedInfo;

int tu_managed_alloc(TuTask *owner, u64 context_handle, u64 bytes,
                     u64 *handle, u64 *address);
int tu_managed_query(TuTask *owner, u64 handle, TuManagedInfo *info);
int tu_managed_publish_gpu(TuTask *owner, u64 handle);
int tu_managed_cpu_fault(TuTask *owner, u64 address, bool write);
int tu_managed_free(TuTask *owner, u64 handle);
int tu_managed_drop_owner(TuTask *owner);
#if TU_HAS_UNIT_28
/* Primary scope reset requires explicit Managed free before dropping VM/BO. */
int tu_managed_scope_preflight(TuTask *owner, u64 context_handle);
#endif
#if TU_HAS_UNIT_25
bool tu_managed_owns_va(TuTask *owner, u64 context_handle,
                         u64 address, u64 bytes);
bool tu_managed_owns_bo(TuTask *owner, u64 context_handle,
                         u64 bo_handle);
#endif
#if TU_HAS_UNIT_23
int tu_managed_submit_begin(TuTask *owner, u64 context_handle,
                             u32 *revoked_mask);
void tu_managed_submit_end(TuTask *owner, u64 context_handle,
                            u32 revoked_mask, bool accepted, u64 seqno);
int tu_managed_gpu_fault_service(TuTask *owner, u64 handle,
                                  const TuGpuWaitInfo *wait);
#endif

#endif
