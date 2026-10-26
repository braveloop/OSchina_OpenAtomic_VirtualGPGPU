#ifndef RVOS_TUTORIAL_GPUVA_H
#define RVOS_TUTORIAL_GPUVA_H

#include "context.h"
#if TU_HAS_UNIT_17
#include "pool.h"
#endif

#define TU_GPUVA_CAPACITY 64U
#define TU_GPUVA_GRANULARITY 65536ULL
#define TU_GPUVA_FIRST 0x10000ULL
#define TU_GPUVA_LIMIT 0x100000000ULL

typedef struct TuGpuVaRange TuGpuVaRange;

int tu_gpuva_reserve(TuTask *owner, u64 context_handle, u64 requested,
                     u64 bytes, u64 *address);
int tu_gpuva_release(TuTask *owner, u64 context_handle, u64 address,
                     u64 bytes);
int tu_gpuva_drop_owner(TuTask *owner);
#if TU_HAS_UNIT_28
int tu_gpuva_scope_drop(TuContext *context);
#endif
#if TU_HAS_UNIT_16
int tu_gpuva_map_acquire(TuTask *owner, u64 context_handle,
                         u64 address, u64 bytes, TuGpuVaRange **token);
void tu_gpuva_map_release(TuGpuVaRange *token);
#if TU_HAS_UNIT_17
int tu_gpuva_pool_reserve(TuTask *owner, u64 context_handle, u64 bytes,
                          TuPool *pool, u64 *address);
int tu_gpuva_pool_release(TuTask *owner, u64 context_handle, u64 address,
                          u64 bytes, TuPool *pool);
int tu_gpuva_pool_map_acquire(TuTask *owner, u64 context_handle,
                              u64 address, u64 bytes, TuPool *pool,
                              TuGpuVaRange **token);
#endif
#endif
#if TU_HAS_UNIT_29
int tu_gpuva_module_mark(TuTask *owner, u64 context_handle,
                         u64 address, u64 bytes);
int tu_gpuva_module_release(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes);
#endif

#endif
