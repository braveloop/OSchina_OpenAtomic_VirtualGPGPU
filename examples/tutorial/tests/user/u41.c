#include "runtime.h"

int main(int slot)
{
    TuU64 stream = 0;

    (void)slot;
    if (tu_runtime_set_device(0) != TU_UAPI_OK ||
        tu_runtime_stream_create(&stream) != TU_UAPI_OK ||
        tu_runtime_graph_launch(~0ULL, stream) != TU_UAPI_STALE ||
        tu_runtime_stream_destroy(stream) != TU_UAPI_OK)
        return 39;
    return 0;
}
