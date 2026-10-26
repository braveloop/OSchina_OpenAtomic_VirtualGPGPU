#include "runtime.h"

/* Implement the Runtime facade in this development tree; reference is not a fallback. */
TuS64 tu_runtime_set_device(TuU32 device)
{
    (void)device;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_resolve(TuRuntimeResolve *resolved)
{
    (void)resolved;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_malloc(TuU64 bytes, TuRuntimeBuffer *buffer)
{
    (void)bytes;
    (void)buffer;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_copy(const TuRuntimeBuffer *buffer, TuU64 offset,
                      void *user, TuU64 bytes, TuU32 direction)
{
    (void)buffer;
    (void)offset;
    (void)user;
    (void)bytes;
    (void)direction;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_free(TuRuntimeBuffer *buffer)
{
    (void)buffer;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 37
TuS64 tu_runtime_stream_create(TuU64 *stream)
{
    (void)stream;
    return TU_UAPI_NOT_SUPPORTED; /* TODO U37: resolve current Context for full U18 integration. */
}

TuS64 tu_runtime_stream_destroy(TuU64 stream)
{
    (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_stream_query(TuU64 stream)
{
    (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_stream_sync(TuU64 stream)
{
    (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_stream_wait_event(TuU64 stream, TuU64 event)
{
    (void)stream;
    (void)event;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_event_create(TuU64 *event)
{
    (void)event;
    return TU_UAPI_NOT_SUPPORTED; /* TODO U37: resolve current Context for full U18 integration. */
}

TuS64 tu_runtime_event_destroy(TuU64 event)
{
    (void)event;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_event_record(TuU64 event, TuU64 stream)
{
    (void)event;
    (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_event_query(TuU64 event)
{
    (void)event;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_event_sync(TuU64 event)
{
    (void)event;
    return TU_UAPI_NOT_SUPPORTED;
}
#if TU_UNIT >= 38
TuS64 tu_runtime_graph_begin(TuU64 stream)
{
    (void)stream;
    return TU_UAPI_NOT_SUPPORTED; /* TODO U38: Task-owned capture. */
}

TuS64 tu_runtime_graph_end(TuU64 stream, TuU64 *graph)
{
    (void)stream;
    if (graph)
        *graph = 0;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_graph_destroy(TuU64 graph)
{
    (void)graph;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_runtime_graph_instantiate(TuU64 graph, TuU64 *exec)
{
    (void)graph;
    if (exec)
        *exec = 0;
    return TU_UAPI_NOT_SUPPORTED; /* TODO U39: compile and hold resources. */
}

TuS64 tu_runtime_graph_launch(TuU64 exec, TuU64 stream)
{
    (void)exec; (void)stream;
    return TU_UAPI_NOT_SUPPORTED; /* TODO U40/U41: one FIFO Graph job. */
}

TuS64 tu_runtime_graph_exec_update(TuU64 exec, TuU64 graph)
{
    (void)exec; (void)graph;
    return TU_UAPI_NOT_SUPPORTED; /* TODO U42: immutable version swap. */
}

TuS64 tu_runtime_graph_exec_destroy(TuU64 exec)
{
    (void)exec;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif
#endif
