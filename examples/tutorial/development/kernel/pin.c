#include "pin.h"

struct TuHostPin { u32 unused; };

int tu_pin_register(TuTask *owner, u64 user_va, u64 bytes,
                    u32 access, u64 *handle)
{
    (void)owner; (void)user_va; (void)bytes; (void)access; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pin_unregister(TuTask *owner, u64 handle)
{
    (void)owner; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pin_acquire(TuTask *owner, u64 handle, u64 offset, u64 bytes,
                   u32 required_access, TuHostPin **out)
{
    (void)owner; (void)handle; (void)offset; (void)bytes;
    (void)required_access; (void)out;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_pin_put(TuHostPin *pin)
{
    (void)pin;
}

int tu_pin_segment(TuHostPin *pin, u64 offset, u64 remaining,
                   u64 *gpa, u32 *chunk)
{
    (void)pin; (void)offset; (void)remaining; (void)gpa; (void)chunk;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_pin_drop_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}
