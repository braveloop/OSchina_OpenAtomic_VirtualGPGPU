#include "fence.h"
#include "gpu_vm.h"

typedef enum TuFenceKind {
    TU_FENCE_RESERVED,
    TU_FENCE_RING,
    TU_FENCE_BIND,
} TuFenceKind;

struct TuFence {
    TuContext *context;
    TuRing *ring;
    u64 seqno;
#if TU_HAS_UNIT_36
    TuEngineTicket engine_ticket;
    bool engine_armed;
#endif
    u32 slot_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device_generation;
    u32 internal_refs;
    u32 state;
    int result;
    TuFenceKind kind;
    bool active;
};

static TuFence tu_fences[TU_FENCE_CAPACITY];

static TuFence *tu_fence_owned(TuTask *owner, u64 handle)
{
    u32 lower = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuFence *fence;

    if (!owner || !lower || lower > TU_FENCE_CAPACITY || !generation)
        return NULL;
    fence = &tu_fences[lower - 1U];
    if (!fence->active || fence->slot_generation != generation ||
        fence->owner_slot != owner->slot ||
        fence->owner_generation != owner->generation)
        return NULL;
    return fence;
}

int tu_fence_reserve_adopt(TuTask *owner, TuContext *context,
                           TuFence **token, u64 *handle)
{
    TuFence *fence = NULL;
    TuRing *ring;
    u32 device;

    if (!owner || !context || !token || !handle)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_FENCE_CAPACITY; ++i) {
        if (!tu_fences[i].active &&
            tu_fences[i].slot_generation != ~0U) {
            fence = &tu_fences[i];
            break;
        }
    }
    if (!fence) {
        return TU_UAPI_NO_MEMORY;
    }
    device = tu_context_device(context);
    ring = tu_bo_device_ring(device);
    if (!ring) {
        return TU_UAPI_NOT_READY;
    }
    *fence = (TuFence){.context = context,
                       .slot_generation = fence->slot_generation + 1U,
                       .owner_slot = owner->slot,
                       .owner_generation = owner->generation,
                       .device_generation = ring->generation,
                       .state = TU_FENCE_PENDING,
                       .result = TU_UAPI_NOT_READY,
                       .kind = TU_FENCE_RESERVED,
                       .active = true};
    *token = fence;
    *handle = ((u64)fence->slot_generation << 32) |
              (u32)(fence - tu_fences + 1U);
    return TU_UAPI_OK;
}

int tu_fence_reserve(TuTask *owner, u64 context_handle,
                     TuFence **token, u64 *handle)
{
    TuContext *context;
    int status = tu_context_acquire(owner, context_handle, &context);

    if (status != TU_UAPI_OK)
        return status;
    status = tu_fence_reserve_adopt(owner, context, token, handle);
    if (status != TU_UAPI_OK)
        tu_context_put(context);
    return status;
}

int tu_fence_input_acquire(TuTask *owner, u64 handle,
                           TuContext *target, TuFence **token)
{
    TuFence *fence = tu_fence_owned(owner, handle);

    if (!target || !token || !fence || fence->context != target ||
        fence->kind == TU_FENCE_RESERVED)
        return TU_UAPI_STALE;
    if (fence->device_generation !=
        tu_bo_device_ring(tu_context_device(target))->generation)
        return TU_UAPI_STALE;
    if (fence->internal_refs == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++fence->internal_refs;
    *token = fence;
    return TU_UAPI_OK;
}

void tu_fence_input_put(TuFence *token)
{
    if (!token || !token->internal_refs)
        panic("tutorial fence input ref underflow");
    --token->internal_refs;
}

void tu_fence_abort_reserved(TuFence *token)
{
    if (!token || !token->active || token->kind != TU_FENCE_RESERVED ||
        token->internal_refs)
        panic("tutorial fence reserve rollback");
    tu_context_put(token->context);
    token->context = NULL;
    token->active = false;
}

void tu_fence_arm_ring(TuFence *token, TuRing *ring, u64 seqno)
{
    if (!token || !token->active || token->kind != TU_FENCE_RESERVED ||
        !ring)
        panic("tutorial fence ring arm");
    token->ring = ring;
    token->seqno = seqno;
    token->kind = TU_FENCE_RING;
}

#if TU_HAS_UNIT_36
void tu_fence_arm_engine(TuFence *token, TuRing *ring,
                          const TuEngineTicket *ticket)
{
    if (!ticket || ticket->engine != TU_ENGINE_COMPUTE)
        panic("tutorial invalid Compute fence ticket");
    tu_fence_arm_ring(token, ring, ticket->global_seq);
    token->engine_ticket = *ticket;
    token->engine_armed = true;
}
#endif

static int tu_fence_poll_ring(TuFence *fence)
{
#if TU_HAS_UNIT_36
    if (fence->engine_armed)
        return tu_ring_poll_engine(fence->ring, &fence->engine_ticket);
#endif
    return tu_ring_poll(fence->ring, fence->seqno);
}

void tu_fence_arm_bind(TuFence *token)
{
    if (!token || !token->active || token->kind != TU_FENCE_RESERVED)
        panic("tutorial fence bind arm");
    token->kind = TU_FENCE_BIND;
}

void tu_fence_finish(TuFence *token, int result)
{
    if (!token || !token->active || token->state != TU_FENCE_PENDING ||
        token->kind == TU_FENCE_RESERVED)
        panic("tutorial fence finish state");
    token->state = result == TU_UAPI_OK ? TU_FENCE_SUCCEEDED :
                                         TU_FENCE_FAILED;
    token->result = result;
    if (token->kind == TU_FENCE_RING)
        tu_gpu_vm_hold_end(token->context);
    /* Keep the Context strong ref until this public ticket is destroyed. */
}

u32 tu_fence_state(const TuFence *token)
{
    return token ? token->state : 0U;
}

int tu_fence_result(const TuFence *token)
{
    return token ? token->result : TU_UAPI_INVALID;
}

int tu_fence_query(TuTask *owner, u64 handle, u32 *state, int *result)
{
    TuFence *fence = tu_fence_owned(owner, handle);

    if (!fence)
        return TU_UAPI_STALE;
    if (!state || !result)
        return TU_UAPI_INVALID;
    *state = fence->state;
    *result = fence->result;
    return TU_UAPI_OK;
}

int tu_fence_destroy(TuTask *owner, u64 handle)
{
    TuFence *fence = tu_fence_owned(owner, handle);

    if (!fence)
        return TU_UAPI_STALE;
    if (fence->state == TU_FENCE_PENDING || fence->internal_refs)
        return TU_UAPI_BUSY;
    tu_context_put(fence->context);
    fence->context = NULL;
    fence->active = false;
    return TU_UAPI_OK;
}

int tu_fence_drain_ring(TuTask *owner, u64 handle)
{
    TuFence *fence = tu_fence_owned(owner, handle);

    if (!fence || fence->kind != TU_FENCE_RING)
        return TU_UAPI_STALE;
    if (fence->state != TU_FENCE_PENDING)
        return fence->result;
    for (u32 spin = 0; spin < 20000000U; ++spin) {
        int status = tu_fence_observe_ring(owner, handle);

        if (status == TU_UAPI_NOT_READY)
            continue;
        return status;
    }
    return TU_UAPI_TIMEOUT; /* Hold and Context remain owned by the ticket. */
}

int tu_fence_observe_ring(TuTask *owner, u64 handle)
{
    TuFence *fence = tu_fence_owned(owner, handle);
    int status;

    if (!fence || fence->kind != TU_FENCE_RING)
        return TU_UAPI_STALE;
    if (fence->state != TU_FENCE_PENDING)
        return fence->result;
    status = tu_fence_poll_ring(fence);
    if (status != TU_UAPI_NOT_READY)
        tu_fence_finish(fence, status);
    return status;
}

int tu_fence_progress(void)
{
    for (u32 i = 0; i < TU_FENCE_CAPACITY; ++i) {
        TuFence *fence = &tu_fences[i];
        int status;

        if (!fence->active || fence->state != TU_FENCE_PENDING ||
            fence->kind != TU_FENCE_RING)
            continue;
        status = tu_fence_poll_ring(fence);
        if (status != TU_UAPI_NOT_READY)
            tu_fence_finish(fence, status);
    }
    return tu_gpu_vm_async_progress();
}

int tu_fence_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_FENCE_CAPACITY; ++i) {
        TuFence *fence = &tu_fences[i];

        if (!fence->active || fence->owner_slot != owner->slot ||
            fence->owner_generation != owner->generation)
            continue;
        if (fence->internal_refs ||
            (fence->kind == TU_FENCE_BIND &&
             fence->state == TU_FENCE_PENDING))
            return TU_UAPI_BUSY;
        if (fence->kind == TU_FENCE_RING &&
            fence->state == TU_FENCE_PENDING) {
            int status = tu_fence_poll_ring(fence);

            if (status == TU_UAPI_NOT_READY) {
#if TU_HAS_UNIT_36
                if (fence->engine_armed) {
                    for (u32 spin = 0; spin < 20000000U &&
                         status == TU_UAPI_NOT_READY; ++spin)
                        status = tu_fence_poll_ring(fence);
                    if (status == TU_UAPI_NOT_READY)
                        return TU_UAPI_TIMEOUT;
                } else
#endif
                if (tu_ring_wait(fence->ring, fence->seqno) == 0)
                    status = TU_UAPI_OK;
#if TU_HAS_UNIT_35
                else if (tu_ring_recover(fence->ring) == 0)
#else
                else if (tu_ring_init(fence->ring, fence->ring->card,
                                      fence->ring->offset,
                                      fence->ring->entries) == 0)
#endif
                    status = TU_UAPI_STALE;
                else
                    return TU_UAPI_EXECUTION;
            }
            tu_fence_finish(fence, status);
        }
        tu_context_put(fence->context);
        fence->context = NULL;
        fence->active = false;
    }
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_28
int tu_fence_scope_preflight(TuContext *context)
{
    if (!context)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_FENCE_CAPACITY; ++i) {
        const TuFence *fence = &tu_fences[i];

        if (!fence->active || fence->context != context)
            continue;
        if (fence->state == TU_FENCE_PENDING || fence->internal_refs)
            return TU_UAPI_BUSY;
    }
    return TU_UAPI_OK;
}

int tu_fence_scope_drop(TuContext *context)
{
    int status = tu_fence_scope_preflight(context);

    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_FENCE_CAPACITY; ++i) {
        TuFence *fence = &tu_fences[i];

        if (!fence->active || fence->context != context)
            continue;
        tu_context_put(fence->context);
        fence->context = NULL;
        fence->active = false;
    }
    return TU_UAPI_OK;
}
#endif
