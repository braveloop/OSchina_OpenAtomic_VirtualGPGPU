#include "event.h"
#include "task.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_38
#include "graph.h"
#endif

typedef struct TuEvent {
    TuTask *owner;
    TuContext *context;
    TuEventSnapshot *latest;
    u64 context_handle;
    u64 resource_epoch;
    u32 generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    bool active;
} TuEvent;

struct TuEventSnapshot {
    TuStreamPrefix prefix;
    u32 refs;
    bool active;
};

static TuEvent tu_events[TU_EVENT_CAPACITY];
static TuEventSnapshot tu_snapshots[TU_EVENT_SNAPSHOT_CAPACITY];

static TuEvent *tu_event_owned(TuTask *owner, u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuEvent *event;

    if (!owner || !generation || !slot || slot > TU_EVENT_CAPACITY)
        return NULL;
    event = &tu_events[slot - 1U];
    if (!event->active || event->generation != generation ||
        event->owner_slot != owner->slot ||
        event->owner_generation != owner->generation)
        return NULL;
    return event;
}

static u64 tu_event_handle(TuEvent *event)
{
    return ((u64)event->generation << 32) |
           (u32)(event - tu_events + 1U);
}

static int tu_event_identity(TuEvent *event)
{
    TuContext *current;
    int status = tu_context_acquire(event->owner,
                                     event->context_handle, &current);

    if (status != TU_UAPI_OK)
        return status;
    status = current == event->context &&
             tu_context_resource_epoch(current) == event->resource_epoch ?
             TU_UAPI_OK : TU_UAPI_STALE;
    tu_context_put(current);
    return status;
}

#if TU_HAS_UNIT_38
int tu_event_capture_check(TuTask *owner, u64 handle,
                           TuContext *expected)
{
    TuEvent *event = tu_event_owned(owner, handle);

    if (!event || event->context != expected)
        return TU_UAPI_STALE;
    return tu_event_identity(event);
}
#endif

int tu_event_wait_result(TuEventSnapshot *snapshot)
{
    return snapshot && snapshot->active ?
           tu_stream_prefix_poll(&snapshot->prefix) : TU_UAPI_STALE;
}

void tu_event_progress(void)
{
    for (u32 i = 0; i < TU_EVENT_SNAPSHOT_CAPACITY; ++i)
        if (tu_snapshots[i].active)
            (void)tu_event_wait_result(&tu_snapshots[i]);
}

void tu_event_snapshot_get(TuEventSnapshot *snapshot)
{
    if (!snapshot || !snapshot->active || !snapshot->refs ||
        snapshot->refs == ~0U)
        panic("tutorial Event snapshot reference overflow");
    ++snapshot->refs;
}

void tu_event_snapshot_put(TuEventSnapshot *snapshot)
{
    if (!snapshot || !snapshot->active || !snapshot->refs)
        panic("tutorial Event snapshot reference underflow");
    if (--snapshot->refs)
        return;
    tu_stream_prefix_put(&snapshot->prefix);
    snapshot->active = false;
}

int tu_event_create(TuTask *owner, u64 context_handle, u64 *handle)
{
    TuEvent *event = NULL;
    TuContext *context;
    u32 generation;
    int status;

    if (!owner || !handle)
        return TU_UAPI_INVALID;
    *handle = 0;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_EVENT_CAPACITY; ++i)
        if (!tu_events[i].active && tu_events[i].generation != ~0U) {
            event = &tu_events[i];
            break;
        }
    if (!event) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    generation = event->generation + 1U;
    *event = (TuEvent){0};
    event->generation = generation;
    event->owner = owner;
    event->context = context;
    event->context_handle = context_handle;
    event->resource_epoch = tu_context_resource_epoch(context);
    event->owner_slot = owner->slot;
    event->owner_generation = owner->generation;
    event->device = tu_context_device(context);
    event->active = true;
    *handle = tu_event_handle(event);
    return TU_UAPI_OK;
}

int tu_event_destroy(TuTask *owner, u64 handle)
{
    TuEvent *event = tu_event_owned(owner, handle);

    if (!event)
        return TU_UAPI_STALE;
    if (event->latest) {
        tu_event_snapshot_put(event->latest);
        event->latest = NULL;
    }
    tu_context_put(event->context);
    event->context = NULL;
    event->active = false;
    return TU_UAPI_OK;
}

int tu_event_record(TuTask *owner, u64 handle, u64 stream)
{
#if TU_HAS_UNIT_38
    if (tu_graph_capturing(owner))
        return tu_graph_capture_event_record(owner, handle, stream);
#endif
    TuEvent *event = tu_event_owned(owner, handle);
    TuEventSnapshot *snapshot = NULL;
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_EVENT_SNAPSHOT_CAPACITY; ++i)
        if (!tu_snapshots[i].active) {
            snapshot = &tu_snapshots[i];
            break;
        }
    if (!snapshot)
        return TU_UAPI_NO_MEMORY;
    *snapshot = (TuEventSnapshot){0};
    status = tu_stream_prefix_capture(owner, stream, event->context,
                                       &snapshot->prefix);
    if (status != TU_UAPI_OK)
        return status;
    snapshot->refs = 1;
    snapshot->active = true;
    /* Empty or already retired prefixes do not pin the source Stream. */
    (void)tu_event_wait_result(snapshot);
    TuEventSnapshot *old = event->latest;

    event->latest = snapshot;
    if (old)
        tu_event_snapshot_put(old);
    return TU_UAPI_OK;
}

int tu_event_query(TuTask *owner, u64 handle)
{
    TuEvent *event = tu_event_owned(owner, handle);
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    return event->latest ? tu_event_wait_result(event->latest) : TU_UAPI_OK;
}

int tu_event_sync(TuTask *owner, u64 handle)
{
    TuEvent *event = tu_event_owned(owner, handle);
    TuEventSnapshot *snapshot;
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    snapshot = event->latest;
    if (!snapshot)
        return TU_UAPI_OK;
    tu_event_snapshot_get(snapshot);
    status = tu_task_wait_gpu_event(owner, snapshot);
    tu_event_snapshot_put(snapshot);
    return status;
}

int tu_event_stream_wait(TuTask *owner, u64 handle, u64 stream)
{
#if TU_HAS_UNIT_38
    if (tu_graph_capturing(owner))
        return tu_graph_capture_event_wait(owner, handle, stream);
#endif
    TuEvent *event = tu_event_owned(owner, handle);
    int status;

    if (!event)
        return TU_UAPI_STALE;
    status = tu_event_identity(event);
    if (status != TU_UAPI_OK)
        return status;
    return tu_stream_wait_event(owner, stream, event->context,
                                event->latest);
}

int tu_event_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_EVENT_CAPACITY; ++i) {
        TuEvent *event = &tu_events[i];

        if (event->active && event->owner_slot == owner->slot &&
            event->owner_generation == owner->generation) {
            int status = tu_event_destroy(owner, tu_event_handle(event));

            if (status != TU_UAPI_OK)
                return status;
        }
    }
    return TU_UAPI_OK;
}

int tu_event_scope_preflight(TuContext *context)
{
    for (u32 i = 0; i < TU_EVENT_CAPACITY; ++i) {
        TuEvent *event = &tu_events[i];

        if (event->active && event->context == context &&
            event->latest &&
            tu_event_wait_result(event->latest) == TU_UAPI_NOT_READY)
            return TU_UAPI_BUSY;
    }
    return TU_UAPI_OK;
}

int tu_event_scope_drop(TuContext *context)
{
    int status = tu_event_scope_preflight(context);

    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_EVENT_CAPACITY; ++i) {
        TuEvent *event = &tu_events[i];

        if (event->active && event->context == context) {
            status = tu_event_destroy(event->owner,
                                       tu_event_handle(event));
            if (status != TU_UAPI_OK)
                return status;
        }
    }
    return TU_UAPI_OK;
}
