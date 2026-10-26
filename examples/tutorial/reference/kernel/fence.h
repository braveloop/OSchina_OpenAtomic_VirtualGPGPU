#ifndef RVOS_TUTORIAL_FENCE_H
#define RVOS_TUTORIAL_FENCE_H

#include "context.h"
#include "tu_contract.h"

#define TU_FENCE_CAPACITY 8U

typedef struct TuFence TuFence;

int tu_fence_reserve(TuTask *owner, u64 context_handle,
                     TuFence **token, u64 *handle);
/* Takes the caller's already acquired Context reference on success. */
int tu_fence_reserve_adopt(TuTask *owner, TuContext *context,
                           TuFence **token, u64 *handle);
int tu_fence_input_acquire(TuTask *owner, u64 handle,
                           TuContext *target, TuFence **token);
void tu_fence_input_put(TuFence *token);
void tu_fence_abort_reserved(TuFence *token);
void tu_fence_arm_ring(TuFence *token, TuRing *ring, u64 seqno);
#if TU_HAS_UNIT_36
void tu_fence_arm_engine(TuFence *token, TuRing *ring,
                          const TuEngineTicket *ticket);
#endif
void tu_fence_arm_bind(TuFence *token);
void tu_fence_finish(TuFence *token, int result);
u32 tu_fence_state(const TuFence *token);
int tu_fence_result(const TuFence *token);
int tu_fence_query(TuTask *owner, u64 handle, u32 *state, int *result);
int tu_fence_destroy(TuTask *owner, u64 handle);
int tu_fence_observe_ring(TuTask *owner, u64 handle);
/* Fixed KMD consumer: retire only this ring ticket, never advance a bind. */
int tu_fence_drain_ring(TuTask *owner, u64 handle);
int tu_fence_progress(void);
int tu_fence_drop_owner(TuTask *owner);
#if TU_HAS_UNIT_28
int tu_fence_scope_preflight(TuContext *context);
int tu_fence_scope_drop(TuContext *context);
#endif

#endif
