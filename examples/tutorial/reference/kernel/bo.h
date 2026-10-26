#ifndef RVOS_TUTORIAL_BO_H
#define RVOS_TUTORIAL_BO_H

#include "context.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_17
#include "pool.h"
#endif

#define TU_BO_CAPACITY 64U
#define TU_BO_GRANULARITY 65536ULL
#define TU_BO_RESERVED_BYTES 0x200000ULL
#define TU_BO_ROLE_PUBLIC 0U
#define TU_BO_ROLE_MODULE_CODE 1U
#define TU_BO_ROLE_MODULE_PARAMS 2U
#if TU_HAS_UNIT_39
#define TU_BO_ROLE_GRAPH_PARAMS 4U
#endif
#if TU_HAS_UNIT_17
#define TU_BO_ROLE_POOL 3U
#endif

typedef struct TuBo TuBo;

typedef struct TuBoTransfer {
    TuBo *bo;
    TuRing *ring;
    u64 seqno;
    bool submitted;
    bool quiet;
#if TU_HAS_UNIT_36
    TuEngineTicket engine_ticket;
#endif
} TuBoTransfer;

int tu_bo_init(void);
int tu_bo_create(TuTask *owner, u64 context_handle, u64 bytes, u64 *handle);
int tu_bo_destroy(TuTask *owner, u64 context_handle, u64 handle);
int tu_bo_transfer_begin(TuTask *owner, u64 context_handle, u64 handle,
                         u64 offset, u64 guest_phys, u32 bytes,
                         bool from_vram, TuBoTransfer *transfer);
int tu_bo_transfer_wait(TuBoTransfer *transfer);
void tu_bo_transfer_end(TuBoTransfer *transfer);
int tu_bo_copy_user(TuTask *owner, u64 context_handle, u64 handle,
                    u64 offset, u64 user_va, u64 bytes, u32 direction);
int tu_bo_drop_owner(TuTask *owner);
#if TU_HAS_UNIT_28
int tu_bo_scope_preflight(TuContext *context);
int tu_bo_scope_drop(TuContext *context);
#endif
u64 tu_bo_free_bytes(u32 device);
#if TU_HAS_UNIT_16
int tu_bo_backing_alloc(u32 device, u64 bytes, u64 *vram_offset);
int tu_bo_backing_free(u32 device, u64 vram_offset, u64 bytes);
TuRing *tu_bo_device_ring(u32 device);
int tu_bo_map_acquire(TuTask *owner, u64 context_handle, u64 handle,
                      u64 offset, u64 bytes, TuBo **token,
                      u64 *vram_offset);
void tu_bo_map_release(TuBo *token);
#if TU_HAS_UNIT_17
int tu_bo_pool_create(TuTask *owner, u64 context_handle, u64 bytes,
                       TuPool *pool, u64 *handle);
int tu_bo_pool_destroy(TuTask *owner, u64 context_handle, u64 handle,
                        TuPool *pool);
int tu_bo_pool_quiet(TuTask *owner, TuContext *context, u64 handle,
                      TuPool *pool);
bool tu_bo_pool_retained(const TuPool *pool);
int tu_bo_pool_map_acquire(TuTask *owner, u64 context_handle, u64 handle,
                            u64 offset, u64 bytes, TuPool *pool,
                            TuBo **token, u64 *vram_offset);
#endif
#endif
#if TU_HAS_UNIT_29
int tu_bo_module_create(TuTask *owner, u64 context_handle, u64 bytes,
                        u64 *handle);
int tu_bo_module_mark(TuTask *owner, u64 context_handle, u64 handle,
                      u32 role);
int tu_bo_module_destroy(TuTask *owner, u64 context_handle, u64 handle,
                         u32 role);
int tu_bo_module_code_upload(TuTask *owner, u64 context_handle, u64 handle,
                             const void *bytes, u32 size);
int tu_bo_module_upload(TuTask *owner, u64 context_handle, u64 handle,
                        const void *bytes, u32 size, bool *quiet);
int tu_bo_owner_preflight(TuTask *owner);
#if TU_HAS_UNIT_39
int tu_bo_graph_mark(TuTask *owner, u64 context_handle, u64 handle);
int tu_bo_graph_write(TuTask *owner, u64 context_handle, u64 handle,
                       u64 offset, const void *bytes, u32 size);
int tu_bo_graph_destroy(TuTask *owner, u64 context_handle, u64 handle);
#endif
#endif
#if TU_HAS_UNIT_30
typedef struct TuBoModuleStage {
    TuBoTransfer transfer;
    DmaBuffer page;
    bool allocated;
#if TU_HAS_UNIT_36
    TuTask *owner;
    u64 context_handle;
    u64 bo_handle;
    u32 bytes;
#endif
} TuBoModuleStage;

int tu_bo_module_stage_start(TuTask *owner, u64 context_handle,
                            u64 handle, const void *bytes, u32 size,
                            TuBoModuleStage *stage);
int tu_bo_module_stage_poll(TuBoModuleStage *stage);
#endif

#if TU_HAS_UNIT_33
typedef struct TuBoCopyLease {
    TuBo *bo;
    TuRing *ring;
    u64 offset;
    u64 bytes;
    bool active;
} TuBoCopyLease;

int tu_bo_copy_acquire(TuTask *owner, TuContext *context, u64 handle,
                       u64 offset, u64 bytes, TuBoCopyLease *lease);
#if TU_HAS_UNIT_38
int tu_bo_graph_copy_acquire(TuTask *owner, TuContext *context,
                              u64 handle, u64 offset, u64 bytes,
                              TuBoCopyLease *lease);
u64 tu_bo_graph_copy_physical(const TuBoCopyLease *lease,
                              u64 relative_offset);
#endif
int tu_bo_copy_submit(TuBoCopyLease *lease, u64 relative_offset,
                      u64 guest_phys, u32 bytes, bool from_vram,
                      TuBoTransfer *transfer);
void tu_bo_copy_release(TuBoCopyLease *lease);
#if TU_HAS_UNIT_35
int tu_bo_copy_acquire_mapped(TuTask *owner, TuContext *context, TuBo *bo,
                              u64 physical, u64 bytes, TuBoCopyLease *lease);
int tu_bo_copy_submit_d2d(TuBoCopyLease *source, TuBoCopyLease *destination,
                            u64 source_va, u64 destination_va, u32 bytes,
                            u32 context_slot, TuBoTransfer *transfer);
#endif
#endif

#endif
