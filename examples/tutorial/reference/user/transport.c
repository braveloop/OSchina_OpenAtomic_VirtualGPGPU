#include "transport.h"

#define TU_WINDOW_READY 1U
#define TU_WINDOW_D2H 2U
#define TU_WINDOW_H2D 3U

static void header(TuUapiHeader *value, TuU32 size)
{
    value->version = TU_UAPI_VERSION;
    value->size = size;
    value->reserved[0] = value->reserved[1] = 0;
}

static TuS64 on_card(TuU32 card, const TuTransportEndpoint *endpoint)
{
    TuRuntimeResolve current;
    TuS64 status = tu_runtime_set_device(card);

    if (status != TU_UAPI_OK)
        return status;
    status = tu_runtime_resolve(&current);
    if (status != TU_UAPI_OK)
        return status;
    return current.device == card &&
           current.context == endpoint->buffer.context &&
           current.resource_epoch == endpoint->buffer.resource_epoch ?
           TU_UAPI_OK : TU_UAPI_STALE;
}

TuS64 tu_transport_endpoint(TuTransport *transport, TuU32 index,
                            TuU32 device,
                            const TuRuntimeBuffer *buffer)
{
    return tu_transport_endpoint_span(transport, index, device, buffer,
                                      0U, 0U);
}

TuS64 tu_transport_endpoint_span(TuTransport *transport, TuU32 index,
                                 TuU32 device,
                                 const TuRuntimeBuffer *buffer,
                                 TuU32 source_offset, TuU32 target_offset)
{
    TuTransportEndpoint endpoint;
    TuS64 status;

    if (!transport || !buffer || index >= TU_TRANSPORT_ENDPOINTS ||
        device >= 6U || !buffer->context ||
        !buffer->bo || !buffer->resource_epoch ||
        buffer->bytes < TU_TRANSPORT_PAGE ||
        source_offset >= buffer->bytes || target_offset >= buffer->bytes)
        return TU_UAPI_INVALID;
    endpoint.buffer = *buffer;
    endpoint.device = device;
    endpoint.source_offset = source_offset;
    endpoint.target_offset = target_offset;
    status = on_card(device, &endpoint);
    if (status != TU_UAPI_OK)
        return status;
    transport->endpoints[index] = endpoint;
    if (transport->count <= index)
        transport->count = index + 1U;
    return TU_UAPI_OK;
}

TuS64 tu_transport_window(TuTransport *transport, TuU32 slot,
                          void *aligned_page)
{
    TuHostRegister request = {0};
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS || !aligned_page ||
        ((TuU64)(unsigned long)aligned_page & 4095U))
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state)
        return TU_UAPI_BUSY;
    header(&request.header, sizeof(request));
    request.user_va = (TuU64)(unsigned long)aligned_page;
    request.bytes = TU_TRANSPORT_PAGE;
    request.access = TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE;
    status = tu_gpu_request(TU_UAPI_HOST_REGISTER, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        window->host = aligned_page;
        window->pin = request.pin;
        window->state = TU_WINDOW_READY;
    }
    return status;
}

static TuS64 copy(TuTransport *transport, TuTransportWindow *window,
                  TuU32 endpoint_index, TuU64 stream, TuU32 direction)
{
    const TuTransportEndpoint *endpoint = &transport->endpoints[endpoint_index];
    TuCopyAsync request = {0};
    TuS64 status = on_card(endpoint->device, endpoint);

    if (status != TU_UAPI_OK)
        return status;
    header(&request.header, sizeof(request));
    request.context = endpoint->buffer.context;
    request.stream = stream;
    request.pin = window->pin;
    request.bo = endpoint->buffer.bo;
    request.bo_offset = direction == TU_BO_COPY_D2H ?
                        endpoint->source_offset : endpoint->target_offset;
    request.bytes = window->bytes;
    request.direction = direction;
    return tu_gpu_request(TU_UAPI_COPY_ASYNC, &request, sizeof(request));
}

TuS64 tu_transport_post(TuTransport *transport, TuU32 slot,
                        TuU32 source, TuU32 target, TuU32 bytes)
{
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS ||
        source >= transport->count || target >= transport->count ||
        source == target || !bytes || bytes > TU_TRANSPORT_PAGE ||
        !transport->endpoints[source].buffer.bo ||
        !transport->endpoints[target].buffer.bo ||
        (transport->endpoints[source].buffer.bo ==
         transport->endpoints[target].buffer.bo &&
         transport->endpoints[source].device ==
         transport->endpoints[target].device) ||
        bytes > transport->endpoints[source].buffer.bytes -
                transport->endpoints[source].source_offset ||
        bytes > transport->endpoints[target].buffer.bytes -
                transport->endpoints[target].target_offset)
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state != TU_WINDOW_READY)
        return window->state ? TU_UAPI_BUSY : TU_UAPI_STALE;
    window->source = source;
    window->target = target;
    window->bytes = bytes;
    status = on_card(transport->endpoints[source].device,
                     &transport->endpoints[source]);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_runtime_stream_create(&window->source_stream);
    if (status != TU_UAPI_OK)
        return status;
    status = on_card(transport->endpoints[target].device,
                     &transport->endpoints[target]);
    if (status == TU_UAPI_OK)
        status = tu_runtime_stream_create(&window->target_stream);
    if (status != TU_UAPI_OK) {
        (void)tu_runtime_stream_destroy(window->source_stream);
        window->source_stream = 0;
        return status;
    }
    status = copy(transport, window, source, window->source_stream,
                  TU_BO_COPY_D2H);
    if (status != TU_UAPI_OK) {
        (void)tu_runtime_stream_destroy(window->target_stream);
        (void)tu_runtime_stream_destroy(window->source_stream);
        window->target_stream = window->source_stream = 0;
        return status;
    }
    window->state = TU_WINDOW_D2H;
    return TU_UAPI_OK;
}

TuS64 tu_transport_progress(TuTransport *transport, TuU32 slot)
{
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS)
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state != TU_WINDOW_D2H)
        return TU_UAPI_INVALID;
    status = tu_runtime_stream_sync(window->source_stream);
    if (status != TU_UAPI_OK)
        return status;
    status = copy(transport, window, window->target,
                  window->target_stream, TU_BO_COPY_H2D);
    if (status == TU_UAPI_OK)
        window->state = TU_WINDOW_H2D;
    return status;
}

static TuS64 quiet(TuTransportWindow *window)
{
    TuS64 result = TU_UAPI_OK;
    TuS64 status;

    if (window->source_stream) {
        status = tu_runtime_stream_sync(window->source_stream);
        if (status != TU_UAPI_OK)
            result = status;
    }
    if (window->target_stream) {
        status = tu_runtime_stream_sync(window->target_stream);
        if (status != TU_UAPI_OK)
            result = status;
    }
    if (result != TU_UAPI_OK)
        return result;
    if (window->source_stream &&
        tu_runtime_stream_destroy(window->source_stream) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    if (window->target_stream &&
        tu_runtime_stream_destroy(window->target_stream) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    window->source_stream = window->target_stream = 0;
    window->state = TU_WINDOW_READY;
    return TU_UAPI_OK;
}

TuS64 tu_transport_complete(TuTransport *transport, TuU32 slot)
{
    if (!transport || slot >= TU_TRANSPORT_SLOTS ||
        transport->windows[slot].state != TU_WINDOW_H2D)
        return TU_UAPI_INVALID;
    return quiet(&transport->windows[slot]);
}

TuS64 tu_transport_abort(TuTransport *transport, TuU32 slot)
{
    if (!transport || slot >= TU_TRANSPORT_SLOTS)
        return TU_UAPI_INVALID;
    if (transport->windows[slot].state == TU_WINDOW_READY)
        return TU_UAPI_OK;
    if (transport->windows[slot].state != TU_WINDOW_D2H &&
        transport->windows[slot].state != TU_WINDOW_H2D)
        return TU_UAPI_STALE;
    return quiet(&transport->windows[slot]);
}

TuS64 tu_transport_unregister(TuTransport *transport, TuU32 slot)
{
    TuHostUnregister request = {0};
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS)
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state != TU_WINDOW_READY)
        return window->state ? TU_UAPI_BUSY : TU_UAPI_STALE;
    header(&request.header, sizeof(request));
    request.pin = window->pin;
    status = tu_gpu_request(TU_UAPI_HOST_UNREGISTER, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        window->pin = 0;
        window->host = 0;
        window->state = 0;
    }
    return status;
}
