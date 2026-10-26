#include "primary.h"
#include "bo.h"
#include "fence.h"
#include "gpu_vm.h"
#include "gpuva.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_29
#include "module.h"
#endif
#if TU_HAS_UNIT_17
#include "pool.h"
#endif
#if TU_HAS_UNIT_28
#include "managed.h"
#endif
#if TU_HAS_UNIT_38
#include "graph.h"
#endif
#if TU_HAS_UNIT_18
#include "stream.h"
#endif
#if TU_HAS_UNIT_31
#include "event.h"
#endif
#include <rvos/mmio.h>

typedef struct TuPrimaryRecord {
    u32 owner_generation;
    u32 retain_count;
    u64 handle;
    bool runtime_owned;
} TuPrimaryRecord;

/* The registry, not TuContext, owns the explicit/runtime retain policy. */
static TuPrimaryRecord tu_primary[TU_TASK_CAPACITY][TU_CARD_COUNT];

static int tu_primary_record(TuTask *owner, u32 device,
                             TuPrimaryRecord **out)
{
    TuPrimaryRecord *record;

    if (!owner || !out || owner->slot >= TU_TASK_CAPACITY ||
        device >= tu_device_count || device >= TU_CARD_COUNT)
        return TU_UAPI_INVALID;
    record = &tu_primary[owner->slot][device];
    if (record->owner_generation &&
        record->owner_generation != owner->generation)
        return TU_UAPI_EXECUTION; /* Owner teardown must clear old records. */
    *out = record;
    return TU_UAPI_OK;
}

static int tu_primary_ensure(TuTask *owner, u32 device,
                              TuPrimaryRecord **out, TuContext **context,
                              bool *created)
{
    TuPrimaryRecord *record;
    u64 handle;
    int status = tu_primary_record(owner, device, &record);

    if (status != TU_UAPI_OK)
        return status;
    *created = false;
    if (record->handle) {
        status = tu_context_validate_identity(owner, record->handle,
                                              context);
        if (status != TU_UAPI_OK)
            return status;
        if (!tu_context_is_primary(*context) ||
            tu_context_device(*context) != device)
            return TU_UAPI_EXECUTION;
    } else {
        status = tu_context_create_primary(owner, device, &handle);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_context_validate_identity(owner, handle, context);
        if (status != TU_UAPI_OK) {
            tu_context_rollback(owner, handle);
            return status;
        }
        record->owner_generation = owner->generation;
        record->handle = handle;
        record->retain_count = 0;
        record->runtime_owned = false;
        *created = true;
    }
    *out = record;
    return TU_UAPI_OK;
}

static void tu_primary_snapshot(TuTask *owner, TuPrimaryUndo *undo,
                                 u32 device, TuPrimaryRecord *record,
                                 TuContext *context, bool created)
{
    *undo = (TuPrimaryUndo){0};
    undo->device = device;
    undo->handle = record->handle;
    undo->created = created;
    undo->previous_retain_count = record->retain_count;
    undo->previous_runtime_owned = record->runtime_owned;
    undo->previous_active = created ? false :
                            tu_context_resources_active(context);
    undo->previous_depth = owner->current_depth;
    undo->previous_top = owner->current_depth ?
        owner->current_contexts[owner->current_depth - 1U] : 0;
    undo->previous_selected = owner->selected_device;
    undo->changed = true;
}

void tu_primary_rollback(TuTask *owner, const TuPrimaryUndo *undo)
{
    TuPrimaryRecord *record;
    TuContext *context;

    if (!owner || !undo || !undo->changed ||
        tu_primary_record(owner, undo->device, &record) != TU_UAPI_OK ||
        record->handle != undo->handle ||
        tu_context_resolve(owner, undo->handle, &context) != TU_UAPI_OK)
        panic("tutorial primary rollback identity");
    owner->current_depth = undo->previous_depth;
    if (undo->previous_depth)
        owner->current_contexts[undo->previous_depth - 1U] =
            undo->previous_top;
    else
        owner->current_contexts[0] = 0;
    owner->selected_device = undo->previous_selected;
    if (undo->created) {
        tu_context_rollback(owner, undo->handle);
        *record = (TuPrimaryRecord){0};
    } else {
        record->retain_count = undo->previous_retain_count;
        record->runtime_owned = undo->previous_runtime_owned;
        tu_context_primary_restore_active(context, undo->previous_active);
    }
}

int tu_primary_retain(TuTask *owner, u32 device, u64 *handle,
                      TuPrimaryUndo *undo)
{
    TuPrimaryRecord *record;
    TuContext *context;
    bool created;
    int status;

    if (!handle || !undo)
        return TU_UAPI_INVALID;
    status = tu_primary_ensure(owner, device, &record, &context, &created);
    if (status != TU_UAPI_OK)
        return status;
    tu_primary_snapshot(owner, undo, device, record, context, created);
    if (record->retain_count == ~0U) {
        tu_primary_rollback(owner, undo);
        return TU_UAPI_NO_MEMORY;
    }
    status = tu_context_primary_activate(context);
    if (status != TU_UAPI_OK) {
        tu_primary_rollback(owner, undo);
        return status;
    }
    ++record->retain_count;
    *handle = record->handle;
    return TU_UAPI_OK;
}

static int tu_primary_card_quiet(TuContext *context)
{
    u32 device = tu_context_device(context);
    volatile u32 *regs = (volatile u32 *)tu_devices[device].bar[0].addr;
    u32 global;

    if (!regs)
        return TU_UAPI_NOT_READY;
    global = regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)];
    if ((global & GPGPU_STATUS_BUSY) ||
        regs[GPGPU_REG_RING_HEAD / sizeof(u32)] !=
            regs[GPGPU_REG_RING_TAIL / sizeof(u32)])
        return TU_UAPI_BUSY;
    if ((global & GPGPU_STATUS_ERROR) ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
        return TU_UAPI_EXECUTION;
    mmio_acquire();
    return TU_UAPI_OK;
}

static int tu_primary_scope_reset(TuTask *owner, u32 device,
                                   TuPrimaryRecord *record)
{
    TuContext *context;
    int status = tu_context_validate_identity(owner, record->handle,
                                               &context);

    if (status != TU_UAPI_OK)
        return status;
    if (tu_context_primary_poisoned(context))
        return TU_UAPI_EXECUTION;
    if (tu_context_resource_epoch(context) == ~(u64)0)
        return TU_UAPI_NO_MEMORY;
    status = TU_UAPI_OK;
#if TU_HAS_UNIT_38
    status = tu_graph_scope_preflight(context);
#endif
#if TU_HAS_UNIT_31
    if (status == TU_UAPI_OK)
        status = tu_event_scope_preflight(context);
#endif
#if TU_HAS_UNIT_18
    if (status == TU_UAPI_OK)
        status = tu_stream_scope_preflight(context);
#endif
#if TU_HAS_UNIT_29
    if (status == TU_UAPI_OK)
        status = tu_module_scope_preflight(context);
#endif
#if TU_HAS_UNIT_17
    if (status == TU_UAPI_OK)
        status = tu_pool_scope_preflight(context);
#endif
#if TU_HAS_UNIT_28
    if (status == TU_UAPI_OK)
        status = tu_managed_scope_preflight(owner, record->handle);
#endif
    if (status == TU_UAPI_OK)
        status = tu_fence_scope_preflight(context);
    if (status == TU_UAPI_OK)
        status = tu_gpu_vm_scope_preflight(context);
    if (status == TU_UAPI_OK)
        status = tu_bo_scope_preflight(context);
#if TU_HAS_UNIT_18
    if (status == TU_UAPI_OK && tu_stream_device_busy(device))
        status = TU_UAPI_BUSY;
#endif
    if (status == TU_UAPI_OK)
        status = tu_primary_card_quiet(context);
    if (status != TU_UAPI_OK)
        return status;
    /* No physical Reset, owner-wide sweep, progress, or recovery path. */
#if TU_HAS_UNIT_38
    status = tu_graph_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
#if TU_HAS_UNIT_31
    status = tu_event_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
#if TU_HAS_UNIT_18
    status = tu_stream_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
#if TU_HAS_UNIT_29
    status = tu_module_scope_drop(context);
    if (status != TU_UAPI_OK)
        return status;
#endif
    status = tu_fence_scope_drop(context);
#if TU_HAS_UNIT_17
    if (status == TU_UAPI_OK)
        status = tu_pool_scope_drop(context);
#endif
    if (status == TU_UAPI_OK)
        status = tu_gpu_vm_scope_drop(context);
    if (status == TU_UAPI_OK)
        status = tu_gpuva_scope_drop(context);
    if (status == TU_UAPI_OK)
        status = tu_bo_scope_drop(context);
    if (status != TU_UAPI_OK) {
        tu_context_primary_poison(context);
        return TU_UAPI_EXECUTION;
    }
    return tu_context_primary_deactivate(context);
}

int tu_primary_release(TuTask *owner, u32 device)
{
    TuPrimaryRecord *record;
    int status = tu_primary_record(owner, device, &record);

    if (status != TU_UAPI_OK)
        return status;
    if (!record->handle || !record->retain_count)
        return TU_UAPI_STALE;
    if (record->retain_count == 1U && !record->runtime_owned) {
        TuContext *context;

        status = tu_context_validate_identity(owner, record->handle,
                                               &context);
        if (status != TU_UAPI_OK)
            return status;
        if (tu_context_primary_poisoned(context))
            return TU_UAPI_EXECUTION;
        if (tu_context_resources_active(context)) {
            status = tu_primary_scope_reset(owner, device, record);
            if (status != TU_UAPI_OK)
                return status;
        }
    }
    --record->retain_count;
    return TU_UAPI_OK;
}

int tu_primary_reset(TuTask *owner, u32 device)
{
    TuPrimaryRecord *record;
    int status = tu_primary_record(owner, device, &record);

    if (status != TU_UAPI_OK)
        return status;
    return record->handle ? tu_primary_scope_reset(owner, device, record) :
                            TU_UAPI_NOT_READY;
}

int tu_primary_state(TuTask *owner, u32 device, u32 *active,
                      u32 *retain_count, u64 *handle, u64 *resource_epoch)
{
    TuPrimaryRecord *record;
    TuContext *context;
    int status;

    if (!active || !retain_count || !handle || !resource_epoch)
        return TU_UAPI_INVALID;
    status = tu_primary_record(owner, device, &record);
    if (status != TU_UAPI_OK)
        return status;
    *active = 0;
    *retain_count = 0;
    *handle = 0;
    *resource_epoch = 0;
    if (!record->handle)
        return TU_UAPI_OK;
    status = tu_context_validate_identity(owner, record->handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    *active = tu_context_resources_active(context) ? 1U : 0U;
    *retain_count = record->retain_count;
    *handle = record->handle;
    *resource_epoch = tu_context_resource_epoch(context);
    return TU_UAPI_OK;
}

static int tu_primary_runtime(TuTask *owner, u32 device, bool select,
                               u32 *actual_device, u64 *handle, u64 *epoch,
                               TuPrimaryUndo *undo)
{
    TuPrimaryRecord *record;
    TuContext *context;
    bool created;
    int status = tu_primary_ensure(owner, device, &record, &context,
                                    &created);

    if (status != TU_UAPI_OK)
        return status;
    tu_primary_snapshot(owner, undo, device, record, context, created);
    status = tu_context_primary_activate(context);
    if (status == TU_UAPI_OK && select)
        status = tu_task_current_set(owner, record->handle);
    if (status != TU_UAPI_OK) {
        tu_primary_rollback(owner, undo);
        return status;
    }
    record->runtime_owned = true;
    if (select)
        owner->selected_device = device;
    if (actual_device)
        *actual_device = device;
    if (handle)
        *handle = record->handle;
    if (epoch)
        *epoch = tu_context_resource_epoch(context);
    return TU_UAPI_OK;
}

int tu_primary_set_device(TuTask *owner, u32 device)
{
    TuPrimaryUndo undo;

    return tu_primary_runtime(owner, device, true, NULL, NULL, NULL, &undo);
}

int tu_primary_runtime_resolve(TuTask *owner, u32 *device, u64 *context,
                                u64 *resource_epoch, TuPrimaryUndo *undo)
{
    TuContext *current;
    TuPrimaryRecord *record;
    u64 top;
    int status;

    if (!owner || !device || !context || !resource_epoch || !undo)
        return TU_UAPI_INVALID;
    *undo = (TuPrimaryUndo){0};
    status = tu_task_current_get(owner, &top);
    if (status != TU_UAPI_OK)
        return status; /* Never fall back from a stale regular Context. */
    if (!top)
        return tu_primary_runtime(owner, owner->selected_device, true,
                                  device, context, resource_epoch, undo);
    status = tu_context_validate_identity(owner, top, &current);
    if (status != TU_UAPI_OK)
        return status;
    *device = tu_context_device(current);
    *context = top;
    *resource_epoch = tu_context_resource_epoch(current);
    if (!tu_context_is_primary(current))
        return TU_UAPI_OK;
    status = tu_primary_record(owner, *device, &record);
    if (status != TU_UAPI_OK)
        return status;
    if (record->handle != top)
        return TU_UAPI_EXECUTION;
    tu_primary_snapshot(owner, undo, *device, record, current, false);
    status = tu_context_primary_activate(current);
    if (status != TU_UAPI_OK) {
        *undo = (TuPrimaryUndo){0};
        return status;
    }
    record->runtime_owned = true;
    return TU_UAPI_OK;
}

void tu_primary_drop_owner(TuTask *owner)
{
    if (!owner || owner->slot >= TU_TASK_CAPACITY)
        return;
    for (u32 device = 0; device < TU_CARD_COUNT; ++device) {
        TuPrimaryRecord *record = &tu_primary[owner->slot][device];

        if (record->owner_generation == owner->generation)
            *record = (TuPrimaryRecord){0};
    }
}
