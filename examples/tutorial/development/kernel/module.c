#include "module.h"
#include "tu_contract.h"

/* No reference implementation is linked into the development profile. */
int tu_module_load(TuTask *owner, u64 context_handle,
                   const void *image, u32 image_bytes, u32 param_bytes,
                   u32 entry_offset, u64 *module_handle)
{
    (void)owner; (void)context_handle; (void)image; (void)image_bytes;
    (void)param_bytes; (void)entry_offset; (void)module_handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_module_unload(TuTask *owner, u64 module_handle)
{
    (void)owner; (void)module_handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_module_function_get(TuTask *owner, u64 module_handle,
                            const char name[8], u64 *function_handle)
{
    (void)owner; (void)module_handle; (void)name; (void)function_handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_module_launch_sync(TuTask *owner, u64 context_handle,
                           u64 function_handle, const void *params,
                           u32 param_bytes, u32 grid, u32 block,
                           u32 shared_bytes)
{
    (void)owner; (void)context_handle; (void)function_handle;
    (void)params; (void)param_bytes; (void)grid; (void)block;
    (void)shared_bytes;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_module_scope_preflight(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_module_scope_drop(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_module_drop_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}

bool tu_module_upload_authorized(TuTask *owner, u64 context_handle,
                                  u64 bo_handle, u32 bytes)
{
    (void)owner; (void)context_handle; (void)bo_handle; (void)bytes;
    return false;
}

#if TU_UNIT >= 56
int tu_module_job_prepare(TuTask *owner, u64 context_handle,
                          u64 function_handle, const void *params,
                          u32 param_bytes, u32 grid, u32 block,
                          u32 shared_bytes, u64 *job_handle, u32 *device)
{
    (void)owner; (void)context_handle; (void)function_handle;
    (void)params; (void)param_bytes; (void)grid; (void)block;
    (void)shared_bytes; (void)job_handle; (void)device;
    /* TODO: retain Module and Context references for a prepared job. */
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_module_job_cancel(u64 job_handle)
{
    (void)job_handle;
    /* TODO: release only a job that has not entered the device queue. */
    return TU_UAPI_NOT_SUPPORTED;
}
#endif
