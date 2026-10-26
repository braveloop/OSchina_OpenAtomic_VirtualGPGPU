#include "runtime.h"

int main(int slot)
{
    (void)slot;
    if (tu_runtime_graph_exec_update(0, 0) != TU_UAPI_STALE ||
        tu_runtime_graph_exec_destroy(0) != TU_UAPI_STALE)
        return 40;
    return 0;
}
