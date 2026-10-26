#include "runtime.h"

static void tu_runtime_header(TuUapiHeader *header, TuU32 bytes)
{
    header->version = TU_UAPI_VERSION;
    header->size = bytes;
    header->reserved[0] = 0;
    header->reserved[1] = 0;
}

TuS64 tu_runtime_set_device(TuU32 device)
{
    TuPrimaryDevice request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.device = device;
    return tu_gpu_request(TU_UAPI_RUNTIME_SET_DEVICE, &request,
                          sizeof(request));
}

TuS64 tu_runtime_resolve(TuRuntimeResolve *resolved)
{
    TuRuntimeResolve request = {0};
    TuS64 status;

    if (!resolved)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    status = tu_gpu_request(TU_UAPI_RUNTIME_RESOLVE, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        resolved->header.version = request.header.version;
        resolved->header.size = request.header.size;
        resolved->header.reserved[0] = request.header.reserved[0];
        resolved->header.reserved[1] = request.header.reserved[1];
        resolved->device = request.device;
        resolved->reserved = request.reserved;
        resolved->context = request.context;
        resolved->resource_epoch = request.resource_epoch;
    }
    return status;
}

static TuS64 tu_runtime_check(const TuRuntimeBuffer *buffer)
{
    TuRuntimeResolve resolved;
    TuS64 status;

    if (!buffer || !buffer->bo || !buffer->context ||
        !buffer->resource_epoch)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    return resolved.context == buffer->context &&
           resolved.resource_epoch == buffer->resource_epoch ?
           TU_UAPI_OK : TU_UAPI_STALE;
}

TuS64 tu_runtime_malloc(TuU64 bytes, TuRuntimeBuffer *buffer)
{
    TuRuntimeResolve resolved;
    TuBoCreate request = {0};
    TuS64 status;

    if (!buffer || !bytes)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    request.bytes = bytes;
    status = tu_gpu_request(TU_UAPI_BO_CREATE, &request,
                            sizeof(request));
    if (status != TU_UAPI_OK)
        return status;
    buffer->context = resolved.context;
    buffer->bo = request.handle;
    buffer->resource_epoch = resolved.resource_epoch;
    buffer->bytes = bytes;
    return TU_UAPI_OK;
}

TuS64 tu_runtime_copy(const TuRuntimeBuffer *buffer, TuU64 offset,
                      void *user, TuU64 bytes, TuU32 direction)
{
    TuBoCopy request = {0};
    TuS64 status = tu_runtime_check(buffer);

    if (status != TU_UAPI_OK)
        return status;
    if (!user || !bytes || offset > buffer->bytes ||
        bytes > buffer->bytes - offset)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = buffer->context;
    request.handle = buffer->bo;
    request.offset = offset;
    request.user_va = (TuU64)(unsigned long)user;
    request.bytes = bytes;
    request.direction = direction;
    return tu_gpu_request(TU_UAPI_BO_COPY, &request, sizeof(request));
}

TuS64 tu_runtime_free(TuRuntimeBuffer *buffer)
{
    TuBoDestroy request = {0};
    TuS64 status = tu_runtime_check(buffer);

    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = buffer->context;
    request.handle = buffer->bo;
    status = tu_gpu_request(TU_UAPI_BO_DESTROY, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        buffer->context = 0;
        buffer->bo = 0;
        buffer->resource_epoch = 0;
        buffer->bytes = 0;
    }
    return status;
}

#if TU_HAS_UNIT_37
TuS64 tu_runtime_stream_create(TuU64 *stream)
{
    TuRuntimeResolve resolved;
    TuStreamCreate request = {0};
    TuS64 status;

    if (!stream)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    status = tu_gpu_request(TU_UAPI_STREAM_CREATE, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *stream = request.stream;
    return status;
}

static TuS64 tu_runtime_stream_handle(TuU32 operation, TuU64 stream)
{
    TuStreamHandle request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.stream = stream;
    return tu_gpu_request(operation, &request, sizeof(request));
}

TuS64 tu_runtime_stream_destroy(TuU64 stream)
{
    return tu_runtime_stream_handle(TU_UAPI_STREAM_DESTROY, stream);
}

TuS64 tu_runtime_stream_query(TuU64 stream)
{
    return tu_runtime_stream_handle(TU_UAPI_STREAM_QUERY, stream);
}

TuS64 tu_runtime_stream_sync(TuU64 stream)
{
    return tu_runtime_stream_handle(TU_UAPI_STREAM_SYNC, stream);
}

TuS64 tu_runtime_stream_wait_event(TuU64 stream, TuU64 event)
{
    TuEventStreamOp request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.stream = stream;
    request.event = event;
    return tu_gpu_request(TU_UAPI_STREAM_WAIT_EVENT, &request,
                          sizeof(request));
}

TuS64 tu_runtime_event_create(TuU64 *event)
{
    TuRuntimeResolve resolved;
    TuEventCreate request = {0};
    TuS64 status;

    if (!event)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    status = tu_gpu_request(TU_UAPI_EVENT_CREATE, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *event = request.event;
    return status;
}

static TuS64 tu_runtime_event_handle(TuU32 operation, TuU64 event)
{
    TuEventHandle request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.event = event;
    return tu_gpu_request(operation, &request, sizeof(request));
}

TuS64 tu_runtime_event_destroy(TuU64 event)
{
    return tu_runtime_event_handle(TU_UAPI_EVENT_DESTROY, event);
}

TuS64 tu_runtime_event_record(TuU64 event, TuU64 stream)
{
    TuEventStreamOp request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.event = event;
    request.stream = stream;
    return tu_gpu_request(TU_UAPI_EVENT_RECORD, &request, sizeof(request));
}

TuS64 tu_runtime_event_query(TuU64 event)
{
    return tu_runtime_event_handle(TU_UAPI_EVENT_QUERY, event);
}

TuS64 tu_runtime_event_sync(TuU64 event)
{
    return tu_runtime_event_handle(TU_UAPI_EVENT_SYNC, event);
}
#if TU_HAS_UNIT_38
TuS64 tu_runtime_graph_begin(TuU64 stream)
{
    TuRuntimeResolve resolved;
    TuGraphBegin request = {0};
    TuS64 status = tu_runtime_resolve(&resolved);

    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    request.stream = stream;
    return tu_gpu_request(TU_UAPI_GRAPH_BEGIN, &request, sizeof(request));
}

TuS64 tu_runtime_graph_end(TuU64 stream, TuU64 *graph)
{
    TuGraphEnd request = {0};
    TuS64 status;

    if (!graph)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    request.stream = stream;
    status = tu_gpu_request(TU_UAPI_GRAPH_END, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *graph = request.graph;
    return status;
}

TuS64 tu_runtime_graph_destroy(TuU64 graph)
{
    TuGraphHandle request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.graph = graph;
    return tu_gpu_request(TU_UAPI_GRAPH_DESTROY, &request, sizeof(request));
}

TuS64 tu_runtime_graph_instantiate(TuU64 graph, TuU64 *exec)
{
    TuGraphInstantiate request = {0};
    TuS64 status;

    if (!exec)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    request.graph = graph;
    status = tu_gpu_request(TU_UAPI_GRAPH_INSTANTIATE, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK)
        *exec = request.exec;
    return status;
}

TuS64 tu_runtime_graph_launch(TuU64 exec, TuU64 stream)
{
    TuGraphLaunch request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.exec = exec;
    request.stream = stream;
    return tu_gpu_request(TU_UAPI_GRAPH_LAUNCH, &request, sizeof(request));
}

TuS64 tu_runtime_graph_exec_update(TuU64 exec, TuU64 graph)
{
    TuGraphExecUpdate request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.exec = exec;
    request.graph = graph;
    return tu_gpu_request(TU_UAPI_GRAPH_EXEC_UPDATE, &request,
                          sizeof(request));
}

TuS64 tu_runtime_graph_exec_destroy(TuU64 exec)
{
    TuGraphExecDestroy request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.exec = exec;
    return tu_gpu_request(TU_UAPI_GRAPH_EXEC_DESTROY, &request,
                          sizeof(request));
}
#endif
#endif
