#include "transport.h"

/* TODO U41: validate a Task-owned endpoint against the selected Primary. */
TuS64 tu_transport_endpoint(TuTransport *transport, TuU32 index,
                            TuU32 device,
                            const TuRuntimeBuffer *buffer)
{
    (void)transport; (void)index; (void)device; (void)buffer;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_transport_endpoint_span(TuTransport *transport, TuU32 index,
                                 TuU32 device,
                                 const TuRuntimeBuffer *buffer,
                                 TuU32 source_offset, TuU32 target_offset)
{
    (void)transport; (void)index; (void)device; (void)buffer;
    (void)source_offset; (void)target_offset;
    /* TODO U53: bind distinct hidden source and destination spans. */
    return TU_UAPI_NOT_SUPPORTED;
}

/* TODO U42: pin four 64 KiB READ|WRITE windows and implement D2H -> H2D. */
TuS64 tu_transport_window(TuTransport *transport, TuU32 slot,
                          void *aligned_page)
{
    (void)transport; (void)slot; (void)aligned_page;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_transport_post(TuTransport *transport, TuU32 slot,
                        TuU32 source, TuU32 target, TuU32 bytes)
{
    (void)transport; (void)slot; (void)source; (void)target; (void)bytes;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_transport_progress(TuTransport *transport, TuU32 slot)
{
    (void)transport; (void)slot;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_transport_complete(TuTransport *transport, TuU32 slot)
{
    (void)transport; (void)slot;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_transport_abort(TuTransport *transport, TuU32 slot)
{
    (void)transport; (void)slot;
    return TU_UAPI_NOT_SUPPORTED;
}

TuS64 tu_transport_unregister(TuTransport *transport, TuU32 slot)
{
    (void)transport; (void)slot;
    return TU_UAPI_NOT_SUPPORTED;
}
