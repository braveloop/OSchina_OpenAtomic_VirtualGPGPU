#ifndef RVOS_TUTORIAL_RUNTIME_H
#define RVOS_TUTORIAL_RUNTIME_H

#include "tu_userlib.h"

typedef struct TuRuntimeBuffer {
    TuU64 context;
    TuU64 bo;
    TuU64 resource_epoch;
    TuU64 bytes;
} TuRuntimeBuffer;

_Static_assert(sizeof(TuRuntimeBuffer) == 32 &&
               _Alignof(TuRuntimeBuffer) == 8,
               "private runtime buffer layout");

TuS64 tu_runtime_set_device(TuU32 device);
TuS64 tu_runtime_resolve(TuRuntimeResolve *resolved);
TuS64 tu_runtime_malloc(TuU64 bytes, TuRuntimeBuffer *buffer);
TuS64 tu_runtime_copy(const TuRuntimeBuffer *buffer, TuU64 offset,
                      void *user, TuU64 bytes, TuU32 direction);
TuS64 tu_runtime_free(TuRuntimeBuffer *buffer);
#if TU_HAS_UNIT_37
TuS64 tu_runtime_stream_create(TuU64 *stream);
TuS64 tu_runtime_stream_destroy(TuU64 stream);
TuS64 tu_runtime_stream_query(TuU64 stream);
TuS64 tu_runtime_stream_sync(TuU64 stream);
TuS64 tu_runtime_stream_wait_event(TuU64 stream, TuU64 event);
TuS64 tu_runtime_event_create(TuU64 *event);
TuS64 tu_runtime_event_destroy(TuU64 event);
TuS64 tu_runtime_event_record(TuU64 event, TuU64 stream);
TuS64 tu_runtime_event_query(TuU64 event);
TuS64 tu_runtime_event_sync(TuU64 event);
#if TU_HAS_UNIT_38
TuS64 tu_runtime_graph_begin(TuU64 stream);
TuS64 tu_runtime_graph_end(TuU64 stream, TuU64 *graph);
TuS64 tu_runtime_graph_destroy(TuU64 graph);
TuS64 tu_runtime_graph_instantiate(TuU64 graph, TuU64 *exec);
TuS64 tu_runtime_graph_launch(TuU64 exec, TuU64 stream);
TuS64 tu_runtime_graph_exec_update(TuU64 exec, TuU64 graph);
TuS64 tu_runtime_graph_exec_destroy(TuU64 exec);
#endif
#endif

#endif
