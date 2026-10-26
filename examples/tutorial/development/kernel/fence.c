#include "fence.h"

/* U26 work remains visible as TODO; no reference implementation is linked. */
int tu_fence_reserve(TuTask *owner, u64 context_handle,
                     TuFence **token, u64 *handle)
{
    (void)owner; (void)context_handle; (void)token; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_fence_reserve_adopt(TuTask *owner, TuContext *context,
                           TuFence **token, u64 *handle)
{
    (void)owner; (void)context; (void)token; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_fence_input_acquire(TuTask *owner, u64 handle,
                           TuContext *target, TuFence **token)
{
    (void)owner; (void)handle; (void)target; (void)token;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_fence_input_put(TuFence *token) { (void)token; }
void tu_fence_abort_reserved(TuFence *token) { (void)token; }
void tu_fence_arm_ring(TuFence *token, TuRing *ring, u64 seqno)
{ (void)token; (void)ring; (void)seqno; }
#if TU_UNIT >= 36
void tu_fence_arm_engine(TuFence *token, TuRing *ring,
                          const TuEngineTicket *ticket)
{ (void)token; (void)ring; (void)ticket; }
#endif
void tu_fence_arm_bind(TuFence *token) { (void)token; }
void tu_fence_finish(TuFence *token, int result)
{ (void)token; (void)result; }
u32 tu_fence_state(const TuFence *token) { (void)token; return 0U; }
int tu_fence_result(const TuFence *token)
{ (void)token; return TU_UAPI_NOT_SUPPORTED; }
int tu_fence_query(TuTask *owner, u64 handle, u32 *state, int *result)
{
    (void)owner; (void)handle; (void)state; (void)result;
    return TU_UAPI_NOT_SUPPORTED;
}
int tu_fence_destroy(TuTask *owner, u64 handle)
{ (void)owner; (void)handle; return TU_UAPI_NOT_SUPPORTED; }
int tu_fence_observe_ring(TuTask *owner, u64 handle)
{ (void)owner; (void)handle; return TU_UAPI_NOT_SUPPORTED; }
int tu_fence_drain_ring(TuTask *owner, u64 handle)
{ (void)owner; (void)handle; return TU_UAPI_NOT_SUPPORTED; }
int tu_fence_progress(void) { return TU_UAPI_NOT_SUPPORTED; }
int tu_fence_drop_owner(TuTask *owner)
{
    (void)owner;
    /* TODO U35: route any old recovery through tu_ring_recover. */
    return TU_UAPI_NOT_SUPPORTED;
}
