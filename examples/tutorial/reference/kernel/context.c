#include "context.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_16
#include "gpu_vm.h"
#endif

struct TuContext {
    u32 slot_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 device_generation;
    u32 references;
    bool active;
#if TU_HAS_UNIT_17
    u64 resource_epoch;
#endif
#if TU_HAS_UNIT_28
    bool primary;
    bool resources_active;
    bool poisoned;
#endif
};

static TuContext tu_contexts[TU_CONTEXT_CAPACITY];

static TuContext *tu_context_owned(TuTask *owner, u64 handle)
{
    u32 lower = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuContext *context;

    if (!owner || !lower || lower > TU_CONTEXT_CAPACITY || !generation)
        return NULL;
    context = &tu_contexts[lower - 1U];
    if (!context->active || context->slot_generation != generation ||
        context->owner_slot != owner->slot ||
        context->owner_generation != owner->generation)
        return NULL;
    return context;
}

int tu_context_create(TuTask *owner, u32 device, u64 *handle)
{
    TuContext *context = NULL;
    volatile u32 *regs;

    if (!owner || !handle || device >= tu_device_count)
        return TU_UAPI_INVALID;
    for (u32 slot = 0; slot < TU_CONTEXT_CAPACITY; ++slot) {
        if (!tu_contexts[slot].active &&
            tu_contexts[slot].slot_generation != ~0U) {
            context = &tu_contexts[slot];
            break;
        }
    }
    if (!context)
        return TU_UAPI_NO_MEMORY;
    regs = (volatile u32 *)tu_devices[device].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    ++context->slot_generation;
    context->owner_slot = owner->slot;
    context->owner_generation = owner->generation;
    context->device = device;
    context->device_generation =
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    context->references = 0;
    context->active = true;
#if TU_HAS_UNIT_17
    context->resource_epoch = 1;
#endif
#if TU_HAS_UNIT_28
    context->primary = false;
    context->resources_active = true;
    context->poisoned = false;
#endif
    *handle = ((u64)context->slot_generation << 32) |
              (u32)(context - tu_contexts + 1U);
    return TU_UAPI_OK;
}

int tu_context_destroy(TuTask *owner, u64 handle)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (!context)
        return TU_UAPI_STALE;
#if TU_HAS_UNIT_28
    if (context->primary)
        return TU_UAPI_NOT_SUPPORTED; /* Use Primary release/reset. */
#endif
    if (context->references)
        return TU_UAPI_BUSY;
#if TU_HAS_UNIT_16
    if (tu_gpu_vm_drop_context(context) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
#endif
    context->active = false;
#if TU_HAS_UNIT_27
    if (owner->current_depth &&
        owner->current_contexts[owner->current_depth - 1U] == handle)
        tu_task_current_remove_top(owner, handle);
#endif
    return TU_UAPI_OK;
}

int tu_context_info(TuTask *owner, u64 handle, u32 *device,
                    u64 *device_generation)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (!context)
        return TU_UAPI_STALE;
    if (!device || !device_generation)
        return TU_UAPI_INVALID;
    *device = context->device;
    *device_generation = context->device_generation;
    return TU_UAPI_OK;
}

void tu_context_rollback(TuTask *owner, u64 handle)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (context)
        context->active = false;
}

void tu_context_drop_owner(TuTask *owner)
{
    if (!owner)
        return;
    for (u32 slot = 0; slot < TU_CONTEXT_CAPACITY; ++slot) {
        TuContext *context = &tu_contexts[slot];

        if (context->active && context->owner_slot == owner->slot &&
            context->owner_generation == owner->generation) {
#if TU_HAS_UNIT_14
            if (context->references)
                panic("tutorial Context owner cleanup still referenced");
#endif
#if TU_HAS_UNIT_16
            if (tu_gpu_vm_drop_context(context) != TU_UAPI_OK)
                panic("tutorial Context GPUVM cleanup not quiet");
#endif
            context->active = false;
        }
    }
}

#if TU_HAS_UNIT_14
int tu_context_resolve(TuTask *owner, u64 handle, TuContext **out)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (!out)
        return TU_UAPI_INVALID;
    if (!context)
        return TU_UAPI_STALE;
    *out = context;
    return TU_UAPI_OK;
}

int tu_context_acquire(TuTask *owner, u64 handle, TuContext **out)
{
    TuContext *context;
#if !TU_HAS_UNIT_28
    volatile u32 *regs;
#endif
    int status;

#if TU_HAS_UNIT_28
    status = tu_context_validate_identity(owner, handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context->poisoned)
        return TU_UAPI_EXECUTION;
    if (context->primary && !context->resources_active)
        return TU_UAPI_NOT_READY;
#else
    status = tu_context_resolve(owner, handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    regs = (volatile u32 *)tu_devices[context->device].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    if (regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
        context->device_generation)
        return TU_UAPI_STALE;
#endif
    if (context->references == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++context->references;
    *out = context;
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_17
int tu_context_validate_identity(TuTask *owner, u64 handle,
                                 TuContext **out)
{
    TuContext *context;
    volatile u32 *regs;
    int status = tu_context_resolve(owner, handle, &context);

    if (status != TU_UAPI_OK)
        return status;
    regs = (volatile u32 *)tu_devices[context->device].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    if (regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
        context->device_generation)
        return TU_UAPI_STALE;
    if (out)
        *out = context;
    return TU_UAPI_OK;
}

u64 tu_context_resource_epoch(const TuContext *context)
{
    return context ? context->resource_epoch : 0;
}
#endif

#if TU_HAS_UNIT_28
int tu_context_create_primary(TuTask *owner, u32 device, u64 *handle)
{
    TuContext *context;
    int status = tu_context_create(owner, device, handle);

    if (status != TU_UAPI_OK)
        return status;
    context = tu_context_owned(owner, *handle);
    if (!context)
        panic("tutorial primary creation lost owner");
    context->primary = true;
    return TU_UAPI_OK;
}

bool tu_context_is_primary(const TuContext *context)
{
    return context && context->primary;
}

bool tu_context_resources_active(const TuContext *context)
{
    return context && context->resources_active;
}

bool tu_context_primary_poisoned(const TuContext *context)
{
    return context && context->poisoned;
}

int tu_context_primary_deactivate(TuContext *context)
{
    if (!context || !context->primary)
        return TU_UAPI_INVALID;
    if (context->resource_epoch == ~(u64)0)
        return TU_UAPI_NO_MEMORY;
    ++context->resource_epoch;
    context->resources_active = false;
    return TU_UAPI_OK;
}

int tu_context_primary_activate(TuContext *context)
{
    if (!context || !context->primary)
        return TU_UAPI_INVALID;
    if (context->poisoned)
        return TU_UAPI_EXECUTION;
    context->resources_active = true;
    return TU_UAPI_OK;
}

void tu_context_primary_restore_active(TuContext *context, bool active)
{
    if (!context || !context->primary)
        panic("tutorial primary rollback identity");
    context->resources_active = active;
}

void tu_context_primary_poison(TuContext *context)
{
    if (context && context->primary)
        context->poisoned = true;
}
#endif

void tu_context_put(TuContext *context)
{
    if (!context || !context->references)
        panic("tutorial Context reference underflow");
    --context->references;
}

u32 tu_context_device(const TuContext *context)
{
    return context ? context->device : TU_CARD_COUNT;
}
#if TU_HAS_UNIT_16
u32 tu_context_slot(const TuContext *context)
{
    /* Caller passes an already owner-validated object from this table. */
    return context ? (u32)(context - tu_contexts) : TU_CONTEXT_CAPACITY;
}
#endif
#endif
