#include "runtime.h"

int main(int slot)
{
    TuU64 exec = 0;

    (void)slot;
    if (tu_runtime_graph_instantiate(0, &exec) != TU_UAPI_STALE || exec ||
        tu_runtime_graph_destroy(0) != TU_UAPI_STALE ||
        tu_runtime_graph_instantiate(0, 0) != TU_UAPI_INVALID)
        return 37;
    return 0;
}
