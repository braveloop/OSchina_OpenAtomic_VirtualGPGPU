#ifndef RVOS_TUTORIAL_POOL_H
#define RVOS_TUTORIAL_POOL_H

#include "context.h"

#define TU_POOL_CAPACITY 8U
#define TU_POOL_BLOCK_CAPACITY 16U
#define TU_POOL_BLOCK_BYTES 65536ULL

typedef struct TuPool TuPool;
#if TU_HAS_UNIT_18
typedef struct TuPoolFreeToken {
    TuPool *pool;
    TuContext *context;
    TuTask *owner;
    u64 pool_handle;
    u64 block_handle;
    u64 resource_epoch;
    u32 device_generation;
    u32 block_index;
    bool active;
} TuPoolFreeToken;
#endif

int tu_pool_create(TuTask *owner, u64 context_handle, u64 capacity_bytes,
                   u64 *pool);
int tu_pool_destroy(TuTask *owner, u64 pool);
int tu_pool_alloc(TuTask *owner, u64 pool, u64 bytes, u64 *block,
                  u64 *bo, u64 *bo_offset, u64 *gpu_va);
int tu_pool_free(TuTask *owner, u64 pool, u64 block);
int tu_pool_span_check(const TuPool *pool, const TuContext *context,
                       u64 offset, u64 bytes);
int tu_pool_scope_preflight(TuContext *context);
int tu_pool_scope_drop(TuContext *context);
int tu_pool_drop_owner(TuTask *owner);
#if TU_HAS_UNIT_18
int tu_pool_free_async_prepare(TuTask *owner, u64 context_handle,
                                u64 pool_handle, u64 block_handle,
                                TuPoolFreeToken *token);
int tu_pool_free_async_poll(TuPoolFreeToken *token);
void tu_pool_free_async_cancel(TuPoolFreeToken *token);
bool tu_pool_context_closing(const TuContext *context);
#endif

#endif
