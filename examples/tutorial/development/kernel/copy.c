#include "copy.h"

int tu_copy_job_prepare(TuTask *owner, const TuCopyAsync *request,
                        u64 *job, u32 *device)
{
    (void)owner; (void)request; (void)job; (void)device;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 34
int tu_copy_job_prepare_2d(TuTask *owner, const TuCopy2DAsync *request,
                           u64 *job, u32 *device)
{
    (void)owner; (void)request; (void)job; (void)device;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

#if TU_UNIT >= 35
int tu_copy_job_prepare_d2d(TuTask *owner, const TuCopyD2DAsync *request,
                            u64 *job, u32 *device)
{
    (void)owner; (void)request; (void)job; (void)device;
    return TU_UAPI_NOT_SUPPORTED; /* U35: two endpoints, one held Job. */
}
#endif

int tu_copy_job_start(u64 job)
{
    (void)job;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_copy_job_poll(u64 job)
{
    (void)job;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_copy_job_reap(u64 job, int *result)
{
    (void)job; (void)result;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_copy_job_cancel(u64 job)
{
    (void)job;
    return TU_UAPI_NOT_SUPPORTED;
}
