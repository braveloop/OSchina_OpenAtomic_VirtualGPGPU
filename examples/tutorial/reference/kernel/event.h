#ifndef RVOS_TUTORIAL_EVENT_H
#define RVOS_TUTORIAL_EVENT_H

#include "stream.h"

#define TU_EVENT_CAPACITY 16U
#define TU_EVENT_SNAPSHOT_CAPACITY 32U

int tu_event_create(TuTask *owner, u64 context_handle, u64 *event);
int tu_event_destroy(TuTask *owner, u64 event);
int tu_event_record(TuTask *owner, u64 event, u64 stream);
int tu_event_query(TuTask *owner, u64 event);
int tu_event_sync(TuTask *owner, u64 event);
int tu_event_stream_wait(TuTask *owner, u64 event, u64 stream);
int tu_event_wait_result(TuEventSnapshot *snapshot);
void tu_event_progress(void);
void tu_event_snapshot_get(TuEventSnapshot *snapshot);
void tu_event_snapshot_put(TuEventSnapshot *snapshot);
int tu_event_drop_owner(TuTask *owner);
int tu_event_scope_preflight(TuContext *context);
int tu_event_scope_drop(TuContext *context);
#if TU_HAS_UNIT_38
int tu_event_capture_check(TuTask *owner, u64 handle,
                           TuContext *expected);
#endif

#endif
