#include "context.h"

int tu_context_create(TuTask *owner, u32 device, u64 *handle)
{
    (void)owner;
    (void)device;
    (void)handle;
    return TU_UAPI_NOT_SUPPORTED; /* TODO: owner-bound generation handle. */
}

int tu_context_destroy(TuTask *owner, u64 handle)
{
    (void)owner;
    (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_context_info(TuTask *owner, u64 handle, u32 *device,
                    u64 *device_generation)
{
    (void)owner;
    (void)handle;
    (void)device;
    (void)device_generation;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_context_rollback(TuTask *owner, u64 handle)
{
    (void)owner;
    (void)handle;
}

void tu_context_drop_owner(TuTask *owner)
{
    (void)owner;
}

#if TU_UNIT >= 12
int tu_context_resolve(TuTask *owner, u64 handle, TuContext **out)
{
    (void)owner; (void)handle; (void)out;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_context_acquire(TuTask *owner, u64 handle, TuContext **out)
{
    (void)owner; (void)handle; (void)out;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_context_put(TuContext *context)
{
    (void)context;
}

u32 tu_context_device(const TuContext *context)
{
    (void)context;
    return ~0U;
}
#if TU_UNIT >= 19
int tu_context_validate_identity(TuTask *owner, u64 handle,
                                 TuContext **out)
{
    (void)owner; (void)handle; (void)out;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_context_create_primary(TuTask *owner, u32 device, u64 *handle)
{
    (void)owner; (void)device; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

bool tu_context_is_primary(const TuContext *context)
{
    (void)context;
    return false;
}

bool tu_context_resources_active(const TuContext *context)
{
    (void)context;
    return false;
}

bool tu_context_primary_poisoned(const TuContext *context)
{
    (void)context;
    return false;
}

u64 tu_context_resource_epoch(const TuContext *context)
{
    (void)context;
    return 0;
}

int tu_context_primary_deactivate(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_context_primary_activate(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_context_primary_restore_active(TuContext *context, bool active)
{
    (void)context; (void)active;
}

void tu_context_primary_poison(TuContext *context)
{
    (void)context;
}
#endif
#if TU_UNIT >= 14
u32 tu_context_slot(const TuContext *context)
{
    (void)context;
    return TU_CONTEXT_CAPACITY;
}
#endif
#endif
