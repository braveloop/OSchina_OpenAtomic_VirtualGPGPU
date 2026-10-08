#ifndef RVOS_TUTORIAL_TRANSPORT_H
#define RVOS_TUTORIAL_TRANSPORT_H

#include "runtime.h"

#define TU_TRANSPORT_PAGE 65536U
#define TU_TRANSPORT_SLOTS 4U
#define TU_TRANSPORT_ENDPOINTS 12U

typedef struct TuTransportEndpoint {
    TuRuntimeBuffer buffer;
    TuU32 device;
    TuU32 source_offset;
    TuU32 target_offset;
} TuTransportEndpoint;

typedef struct TuTransportWindow {
    unsigned char *host;
    TuU64 pin;
    TuU64 source_stream;
    TuU64 target_stream;
    TuU32 source;
    TuU32 target;
    TuU32 bytes;
    TuU32 state;
} TuTransportWindow;

typedef struct TuTransport {
    TuTransportEndpoint endpoints[TU_TRANSPORT_ENDPOINTS];
    TuTransportWindow windows[TU_TRANSPORT_SLOTS];
    TuU32 count;
} TuTransport;

/* Seven operations: endpoint, window, post, progress, complete, abort,
 * unregister.  A window is owned by the calling RVOS Task. */
TuS64 tu_transport_endpoint(TuTransport *transport, TuU32 index,
                            TuU32 device,
                            const TuRuntimeBuffer *buffer);
TuS64 tu_transport_endpoint_span(TuTransport *transport, TuU32 index,
                                 TuU32 device,
                                 const TuRuntimeBuffer *buffer,
                                 TuU32 source_offset, TuU32 target_offset);
TuS64 tu_transport_window(TuTransport *transport, TuU32 slot,
                          void *aligned_page);
TuS64 tu_transport_post(TuTransport *transport, TuU32 slot,
                        TuU32 source, TuU32 target, TuU32 bytes);
TuS64 tu_transport_progress(TuTransport *transport, TuU32 slot);
TuS64 tu_transport_complete(TuTransport *transport, TuU32 slot);
TuS64 tu_transport_abort(TuTransport *transport, TuU32 slot);
TuS64 tu_transport_unregister(TuTransport *transport, TuU32 slot);

#endif
