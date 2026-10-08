#include "event.h"

/* U22 exercise: implement immutable Event records and retained snapshots. */
int tu_event_create(TuTask *owner, u64 context_handle, u64 *event)
{
    (void)owner; (void)context_handle; (void)event;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_event_destroy(TuTask *owner, u64 event)
{
    (void)owner; (void)event;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_event_record(TuTask *owner, u64 event, u64 stream)
{
    (void)owner; (void)event; (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_event_query(TuTask *owner, u64 event)
{
    (void)owner; (void)event;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_event_sync(TuTask *owner, u64 event)
{
    (void)owner; (void)event;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_event_stream_wait(TuTask *owner, u64 event, u64 stream)
{
    (void)owner; (void)event; (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_event_wait_result(TuEventSnapshot *snapshot)
{
    (void)snapshot;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_event_progress(void)
{
    /* TODO: poll all live snapshots without driving Stream progress. */
}

void tu_event_snapshot_get(TuEventSnapshot *snapshot)
{
    (void)snapshot;
}

void tu_event_snapshot_put(TuEventSnapshot *snapshot)
{
    (void)snapshot;
}

int tu_event_drop_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_event_scope_preflight(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_event_scope_drop(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}
