#include "uapi.h"

TuS64 tu_uapi_dispatch(TuTask *task, u64 operation, u64 request,
                       u64 bytes)
{
    (void)task;
    (void)operation;
    (void)request;
    (void)bytes;
    /* TODO U37: validate and accept the R-only Pool FREE request. */
    return TU_UAPI_NOT_SUPPORTED;
}
