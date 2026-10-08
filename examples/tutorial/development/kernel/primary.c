#include "primary.h"

/* The source chapter replaces these conservative placeholders. */
int tu_primary_retain(TuTask *owner, u32 device, u64 *handle,
                      TuPrimaryUndo *undo)
{
    (void)owner; (void)device; (void)handle; (void)undo;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_primary_release(TuTask *owner, u32 device)
{
    (void)owner; (void)device;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_primary_reset(TuTask *owner, u32 device)
{
    (void)owner; (void)device;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_primary_state(TuTask *owner, u32 device, u32 *active,
                      u32 *retain_count, u64 *handle, u64 *resource_epoch)
{
    (void)owner; (void)device; (void)active; (void)retain_count;
    (void)handle; (void)resource_epoch;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_primary_set_device(TuTask *owner, u32 device)
{
    (void)owner; (void)device;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_primary_runtime_resolve(TuTask *owner, u32 *device, u64 *context,
                                u64 *resource_epoch, TuPrimaryUndo *undo)
{
    (void)owner; (void)device; (void)context;
    (void)resource_epoch; (void)undo;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_primary_rollback(TuTask *owner, const TuPrimaryUndo *undo)
{
    (void)owner; (void)undo;
}

void tu_primary_drop_owner(TuTask *owner)
{
    (void)owner;
}
