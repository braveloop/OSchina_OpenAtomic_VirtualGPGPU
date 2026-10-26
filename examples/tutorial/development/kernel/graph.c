#include "graph.h"

/* Unit08 exercise: provide capture, compilation, replay, and lifetime. */
bool tu_graph_capturing(TuTask *owner)
{
    (void)owner;
    return false;
}

int tu_graph_invalidate(TuTask *owner, int result)
{
    (void)owner; (void)result;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_capture_kernel(TuTask *owner, u64 context, u64 stream,
                            u64 function, const void *params,
                            u32 param_bytes, u32 grid, u32 block,
                            u32 shared_bytes)
{
    (void)owner; (void)context; (void)stream; (void)function;
    (void)params; (void)param_bytes; (void)grid; (void)block;
    (void)shared_bytes;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_capture_copy(TuTask *owner, const TuCopyAsync *copy)
{
    (void)owner; (void)copy;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_capture_event_record(TuTask *owner, u64 event, u64 stream)
{
    (void)owner; (void)event; (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_capture_event_wait(TuTask *owner, u64 event, u64 stream)
{
    (void)owner; (void)event; (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_begin(TuTask *owner, u64 context, u64 stream)
{
    (void)owner; (void)context; (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 39
int tu_graph_test_set_edge(TuTask *owner, u64 graph, u32 node, u32 dep)
{
    (void)owner; (void)graph; (void)node; (void)dep;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

int tu_graph_end(TuTask *owner, u64 stream, u64 *handle)
{
    (void)owner; (void)stream;
    if (handle)
        *handle = 0;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_destroy(TuTask *owner, u64 handle)
{
    (void)owner; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_instantiate(TuTask *owner, u64 graph, u64 *exec)
{
    (void)owner; (void)graph;
    if (exec)
        *exec = 0;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_launch(TuTask *owner, u64 exec, u64 stream)
{
    (void)owner; (void)exec; (void)stream;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_exec_update(TuTask *owner, u64 exec, u64 graph)
{
    (void)owner; (void)exec; (void)graph;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_exec_destroy(TuTask *owner, u64 exec)
{
    (void)owner; (void)exec;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_drop_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_scope_preflight(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_graph_scope_drop(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}
