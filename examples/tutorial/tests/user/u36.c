#include "runtime.h"

int main(int slot)
{
    static const TuU32 rejected[] = {
        TU_UAPI_COPY_2D_ASYNC, TU_UAPI_COPY_D2D_ASYNC,
        TU_UAPI_POOL_CREATE, TU_UAPI_POOL_FREE_ASYNC,
        TU_UAPI_STREAM_SYNC, TU_UAPI_RUNTIME_SET_DEVICE,
    };
    TuDeviceQuery query = {0};

    (void)slot;
    query.header.version = TU_UAPI_VERSION;
    query.header.size = sizeof(query);
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK)
        return 1;
    for (TuU32 card = 0; card < query.count; ++card) {
        TuU64 stream = 0, graph = 0;

        if (tu_runtime_set_device(card) != TU_UAPI_OK ||
            tu_runtime_stream_create(&stream) != TU_UAPI_OK ||
            tu_runtime_graph_begin(stream) != TU_UAPI_OK ||
            tu_runtime_graph_end(stream, &graph) != TU_UAPI_INVALID ||
            graph ||
            tu_runtime_graph_begin(stream) != TU_UAPI_OK ||
            tu_runtime_graph_begin(stream) != TU_UAPI_INVALID ||
            tu_runtime_graph_end(stream, &graph) != TU_UAPI_INVALID ||
            graph)
            return 10 + (int)card;
        for (TuU32 i = 0; i < sizeof(rejected) / sizeof(rejected[0]); ++i)
            if (tu_runtime_graph_begin(stream) != TU_UAPI_OK ||
                tu_gpu_request(rejected[i], 0, 0) !=
                    TU_UAPI_NOT_SUPPORTED ||
                tu_runtime_graph_end(stream, &graph) !=
                    TU_UAPI_NOT_SUPPORTED || graph)
                return 20 + (int)card;
        if (tu_runtime_stream_destroy(stream) != TU_UAPI_OK)
            return 30 + (int)card;
    }
    return 0;
}
