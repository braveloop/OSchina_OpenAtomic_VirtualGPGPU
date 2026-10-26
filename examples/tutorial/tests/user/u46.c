#include "runtime.h"

int main(int slot)
{
    TuRuntimeBuffer buffer = {0};
    TuU32 card = 0;

    (void)slot;
    if (tu_user_yield() != TU_UAPI_OK ||
        tu_runtime_set_device(card) != TU_UAPI_OK ||
        tu_runtime_malloc(65536U, &buffer) != TU_UAPI_OK ||
        tu_runtime_free(&buffer) != TU_UAPI_OK)
        return 44;
    return 0;
}
